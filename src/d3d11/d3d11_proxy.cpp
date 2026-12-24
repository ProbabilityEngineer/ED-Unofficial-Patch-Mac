// edvr d3d11.dll proxy.
//
// Deployment: drop next to EliteDangerous64.exe. Every export is forwarded
// through generated thunks to the real d3d11.dll; only the two device-creation
// entry points are wrapped, so we can attach the renderer inventory to the
// device the game gets back.
//
// Chaining: if another d3d11 proxy is already installed (EDHM, ReShade), rename
// theirs and point advanced.real_dll at it in the shared settings file (real_dll_choice.h:
// one value for both profiles). Ours will load and forward through it, and both mods
// keep working.
#include <windows.h>

#include <d3d11.h>
#include <dxgi.h>

#include <atomic>
#include <cstring>  // _stricmp, for the hook-mode override's spellings
#include <string>

#include "../common/code_hook.h"
#include "../common/config.h"
#include "../common/runtime_profile.h"
#include "../common/d3d11_device_identity.h"
#include "../common/game_build.h"
#include "../common/guard.h"
#include "../common/iniedit.h"
#include "../common/log.h"
#include "../common/log_retention.h"
#include "../common/real_dll_choice.h"
#include "../common/module_pin.h"
#include "../common/proxy.h"
#include "../common/system_d3d11.h"   // chooseSystemD3D11: the DllMain handle, checked by path
#include "native_resolution.h"   // advanced.native_resolution: the flat game's DPI awareness, set before its device
#include "device_hook.h"
#include "flat_wrapper_note.h"
#include "format_support_log.h"
#include "input_gate.h"
#include "loaded_module_match.h"
#include "ui_panel_scale.h"  // uiPanelScaleInstallEarly: the Supersampling setter and getter hooks at DLL load
#include "net_keepalive.h"  // netKeepaliveInstall: one libcurl handle per HTTP pump, so loading reuses the TLS connection
#include "mode_watch.h"    // modeWatchStart: the 3D mode watch, started after the profile lines
#include "flat_isolation_mode.h"   // flatModuleNamesDxmt: the d3d11 exports note under DXMT

#include "../plugins/plugin_manager.h"
#include "../common/iat_hook.h"

extern "C" {
extern void* edvr_realProcs_d3d11[];
void edvr_unresolved_d3d11();
}

namespace edvr {
static HMODULE probeSystemModule(bool requireVerified = false);
}  // namespace edvr

namespace {

const char* const kExportNames[] = {
#include "edvr_exports_d3d11.inc"
};
constexpr size_t kExportCount = sizeof(kExportNames) / sizeof(kExportNames[0]);

HMODULE g_realModule = nullptr;    // what exports currently forward to
// What LoadLibraryW of <System32>\d3d11.dll returned inside DllMain, as it came: usually Windows' own, and not
// checked there (nothing can be under the loader lock). A hook on LoadLibraryExW can answer that load with another
// module, so the context probe and slot reclaim do not read this; they read probeSystemModule(), which checks it by path.
HMODULE g_systemModule = nullptr;
HMODULE g_selfModule = nullptr;
std::wstring* g_moduleDir = nullptr;
// The file name of the graphics wrapper that handles the immediate context, written once before the flag (see
// contextHookModeFor and flat_wrapper_note.h).
char g_wrapperFile[64] = {};
std::atomic<bool> g_wrapperFileSet{false};

typedef HRESULT(WINAPI* PFN_D3D11CreateDevice)(IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE,
                                               UINT, const D3D_FEATURE_LEVEL*, UINT, UINT,
                                               ID3D11Device**, D3D_FEATURE_LEVEL*,
                                               ID3D11DeviceContext**);
typedef HRESULT(WINAPI* PFN_D3D11CreateDeviceAndSwapChain)(
    IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL*, UINT, UINT,
    const DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**, ID3D11Device**, D3D_FEATURE_LEVEL*,
    ID3D11DeviceContext**);

PFN_D3D11CreateDevice             g_realCreateDevice = nullptr;
PFN_D3D11CreateDeviceAndSwapChain g_realCreateDeviceAndSwapChain = nullptr;
// Windows' own, kept separately: when a chained proxy calls back into us these
// are the only way out of the loop. Published only after verifying the module
// outside DllMain.
std::atomic<PFN_D3D11CreateDevice>             g_systemCreateDevice{nullptr};
std::atomic<PFN_D3D11CreateDeviceAndSwapChain> g_systemCreateDeviceAndSwapChain{nullptr};

edvr::IatPatch g_patchChainedLoadLibraryA;
edvr::IatPatch g_patchChainedLoadLibraryW;
edvr::IatPatch g_patchChainedLoadLibraryExA;
edvr::IatPatch g_patchChainedLoadLibraryExW;

edvr::IatPatch g_patchExeLoadLibraryA;
edvr::IatPatch g_patchExeLoadLibraryW;
edvr::IatPatch g_patchExeLoadLibraryExA;
edvr::IatPatch g_patchExeLoadLibraryExW;

// The matching decision lives in loaded_module_match.h (tested in input_gate_test): a qualified path that
// misses goes to the real loader instead of matching another module by basename.
HMODULE findLoadedModuleW(LPCWSTR name) {
    return edvr::matchLoadedModule(name, [](LPCWSTR n) -> HMODULE {
        HMODULE mod = nullptr;
        return (GetModuleHandleExW(0, n, &mod) && mod) ? mod : nullptr;
    });
}

HMODULE findLoadedModuleA(LPCSTR name) {
    return edvr::matchLoadedModule(name, [](LPCSTR n) -> HMODULE {
        HMODULE mod = nullptr;
        return (GetModuleHandleExA(0, n, &mod) && mod) ? mod : nullptr;
    });
}

HMODULE WINAPI hookedLoadLibraryW(LPCWSTR lpLibFileName) {
    if (HMODULE mod = findLoadedModuleW(lpLibFileName)) {
        return mod;
    }
    return LoadLibraryW(lpLibFileName);
}

HMODULE WINAPI hookedExeLoadLibraryW(LPCWSTR lpLibFileName) { return hookedLoadLibraryW(lpLibFileName); }

HMODULE WINAPI hookedLoadLibraryA(LPCSTR lpLibFileName) {
    if (HMODULE mod = findLoadedModuleA(lpLibFileName)) {
        return mod;
    }
    return LoadLibraryA(lpLibFileName);
}

HMODULE WINAPI hookedLoadLibraryExW(LPCWSTR lpLibFileName, HANDLE hFile, DWORD dwFlags) {
    if ((dwFlags & (LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_DATAFILE_EXCLUSIVE | LOAD_LIBRARY_AS_IMAGE_RESOURCE)) == 0) {
        if (HMODULE mod = findLoadedModuleW(lpLibFileName)) {
            return mod;
        }
    }
    return LoadLibraryExW(lpLibFileName, hFile, dwFlags);
}

HMODULE WINAPI hookedLoadLibraryExA(LPCSTR lpLibFileName, HANDLE hFile, DWORD dwFlags) {
    if ((dwFlags & (LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_DATAFILE_EXCLUSIVE | LOAD_LIBRARY_AS_IMAGE_RESOURCE)) == 0) {
        if (HMODULE mod = findLoadedModuleA(lpLibFileName)) {
            return mod;
        }
    }
    return LoadLibraryExA(lpLibFileName, hFile, dwFlags);
}

void preloadSystemLibraries() {
    const wchar_t* const kPreloadModules[] = {
        L"d3dcompiler_47.dll",
        L"advapi32.dll",
        L"user32.dll",
        L"gdi32.dll",
        L"hid.dll",
        L"setupapi.dll",
        L"dinput.dll",
        L"dinput8.dll",
        L"xinput9_1_0.dll",
        L"xinput1_4.dll",
        L"xinput1_3.dll",
        L"cryptnet.dll",
        L"msasn1.dll",
        L"wldp.dll",
        L"cryptbase.dll",
        L"devobj.dll",
        L"shlwapi.dll",
        L"version.dll"
    };

    for (const wchar_t* modName : kPreloadModules) {
        if (!GetModuleHandleW(modName)) {
            if (_wcsicmp(modName, L"d3dcompiler_47.dll") == 0 && g_moduleDir) {
                std::wstring compilerPath = *g_moduleDir + L"\\d3dcompiler_47.dll";
                if (GetFileAttributesW(compilerPath.c_str()) != INVALID_FILE_ATTRIBUTES) {
                    LoadLibraryW(compilerPath.c_str());
                    continue;
                }
            }
            LoadLibraryW(modName);
        }
    }
}

edvr::FaultBudget g_createBudget("D3D11CreateDevice", 3);

void logDeviceCreation(ID3D11Device* device, D3D_DRIVER_TYPE driverType, UINT flags,
                       HRESULT hr) {
    const uint32_t level = device ? static_cast<uint32_t>(device->GetFeatureLevel()) : 0;
    const uint32_t created = device ? device->GetCreationFlags() : flags;
    edvr::Log::get().note(
        "D3D11 device %p created: featureLevel=0x%04X flags=0x%08X driverType=%d hr=0x%08lX",
        static_cast<void*>(device), level, created, static_cast<int>(driverType), hr);
}

void attachToDevice(ID3D11Device* device, IDXGISwapChain* swapChain,
                    D3D_DRIVER_TYPE driverType, UINT flags, HRESULT hr) {
    edvr::guardedBudget(g_createBudget, [&] {
        logDeviceCreation(device, driverType, flags, hr);
        if (!device) return;
        if (!edvr::runtimeFeaturesAllowed()) return;
        // Which adapter this device is on, and what it says about the formats the
        // world target is chosen from: read-only questions, asked before any hook goes
        // on, on both profiles, every session (format_support_log.h). The "created"
        // line above has no vendor in it; under CrossOver this is what says DXMT. It
        // contains its own faults, so nothing it does can stop the install below.
        edvr::formatSupportLogDevice(device);
        // Published before anything is hooked, and deliberately before the
        // config is consulted: the openvr half reads this as its test for a
        // d3d11 half being present, and it cannot ask for
        // it later -- by the time the game requests an interface the moment
        // has passed. Publishing an unwanted pointer costs one store into a
        // mapping we already own. It was first published for the early VR
        // handover, removed 2026-09-13; the field and this publication stay
        // for the presence test.
        //
        // The FIRST device wins. attachToDevice runs again for a second
        // device (device_hook.cpp says so in as many words), and the one the
        // game actually renders with is, on every rig measured, the first.
        // AddRef, and never release.
        edvr::hookDevice(device);
        if (swapChain) {
            edvr::hookSwapChain(swapChain);
        } else {
            // Most engines create the swapchain separately through DXGI, so
            // hook the factory to catch it when they do.
            edvr::hookFactoryForDevice(device);
        }
    });
}

size_t g_missingExports = 0;

// Runs under loader lock. Only what must happen before any export can be
// called: the generated thunks jump through a table that has to be populated.
// Config parsing and opening the log wait for ensureInitialised().
void loaderPhase() {
    edvr::breadcrumb("gfx: DllMain attach");

    g_moduleDir = new std::wstring(edvr::moduleDirectory(g_selfModule));

    // ALWAYS the system copy here, never a configured chain target.
    //
    // This runs inside DllMain. LoadLibrary of a DLL that is not already mapped
    // runs that DLL's own DllMain while the loader lock is held -- from inside
    // ours -- which Windows does not support and which crashed the game for a
    // user running ReShade 6.8.0 with EDHM v22.01. The system d3d11.dll is safe
    // only because it is already mapped, so the call bumps a refcount and runs
    // no entry point.
    //
    // Chaining happens later, in chainThroughOtherProxy(), once DllMain has
    // returned. Loading the system copy first is not wasted: it guarantees every
    // export has somewhere to go for the window between DllMain and the first
    // export call, which is the window a deferred-only design would leave empty.
    g_realModule = edvr::loadRealModule(*g_moduleDir, "", L"d3d11.dll", L"d3d11.dll");
    g_systemModule = g_realModule;   // verified outside DllMain before it can be used as the system fallback
    if (!g_realModule) {
        edvr::breadcrumb("gfx: FAILED to load real d3d11.dll");
        return;
    }
    edvr::breadcrumb("gfx: real d3d11 loaded");

    g_missingExports = edvr::resolveProcs(
        g_realModule, kExportNames, kExportCount, edvr_realProcs_d3d11,
        reinterpret_cast<void*>(&edvr_unresolved_d3d11));

    g_realCreateDevice = reinterpret_cast<PFN_D3D11CreateDevice>(
        GetProcAddress(g_realModule, "D3D11CreateDevice"));
    g_realCreateDeviceAndSwapChain = reinterpret_cast<PFN_D3D11CreateDeviceAndSwapChain>(
        GetProcAddress(g_realModule, "D3D11CreateDeviceAndSwapChain"));

    edvr::breadcrumb(g_realCreateDevice ? "gfx: exports resolved, loader phase done"
                                        : "gfx: FAILED no D3D11CreateDevice");
}

// Reads the bytes of a resolved settings path (up to 16 MiB); empty when absent.
std::string iniTextAt(const std::wstring& path) {
    if (path.empty()) return std::string();
    std::string bytes;
    return edvr::readFileBytes(path, &bytes, 16u << 20) ? bytes : std::string();
}

// Loads another d3d11 proxy -- EDHM, ReShade -- and re-points every export at
// it, so both mods end up in the chain.
//
// Runs from the first export call, NOT from DllMain. That distinction is the
// whole fix: by now the loader lock is released and the other mod's startup
// code can run normally, which is exactly what it could not do before.
//
// Nothing here is required for edvr to work. Every failure leaves the system
// d3d11.dll in place, which is what was already resolved during the loader
// phase, and says why in the log.
void chainThroughOtherProxy(edvr::Config& cfg) {
    // advanced.real_dll is one decision for the install, not one per profile (real_dll_choice.h).
    // Config reads the launch profile's settings file whole, so it cannot say what the OTHER file
    // holds, and its choice of file is left as it was. What Config read is the profile's own value;
    // when that file is the flat one, the shared file is read through Config::vrSettingsPath()
    // (edup.ini beside the module or the exe, then the legacy edvr.ini). When Config fell back
    // to the shared file (no flat file yet), its value already is the shared one.
    const bool flatProfile = edvr::runtimeFlatProfile();
    const std::string own = cfg.getString("advanced.real_dll", "");
    const bool ownIsFlatFile = flatProfile && edvr::isFlatIniName(cfg.iniName());
    const std::wstring vrPath = ownIsFlatFile ? cfg.vrSettingsPath() : cfg.path();
    const std::string sharedValue =
        ownIsFlatFile ? edvr::iniValue(iniTextAt(vrPath), "advanced.real_dll") : own;
    const std::string flatValue = ownIsFlatFile ? own : std::string();
    const edvr::RealDllChoice choice = edvr::chooseRealDll(flatProfile, flatValue, sharedValue);
    const char* sharedName = edvr::iniNameOfPath(vrPath);
    const char* flatName = ownIsFlatFile ? cfg.iniName() : edvr::kIniNameFlat;
    const std::string said = edvr::realDllLogLine(choice, flatProfile, sharedName, flatName);
    if (!said.empty()) edvr::Log::get().note("%s", said.c_str());
    const std::string configured = choice.value;
    if (configured.empty()) return;

    std::wstring path = edvr::widenUtf8(configured);
    if (path.empty()) return;
    if (path.find(L':') == std::wstring::npos && path.find(L'\\') == std::wstring::npos) {
        path = *g_moduleDir + L"\\" + path;
    }

    // Refuse to load ourselves. Pointing this at a copy of edvr, or at the very
    // file this code is running from, would recurse until the stack ran out.
    wchar_t self[MAX_PATH]{};
    GetModuleFileNameW(g_selfModule, self, MAX_PATH);
    wchar_t want[MAX_PATH]{};
    if (GetFullPathNameW(path.c_str(), MAX_PATH, want, nullptr) &&
        _wcsicmp(self, want) == 0) {
        edvr::Log::get().note(
            "advanced.real_dll points at ed-up itself (%S). Ignored -- chaining to "
            "ourselves would recurse forever. Point it at the OTHER mod's renamed dll.",
            want);
        return;
    }

    // Preload system libraries before loading the chained proxy (EDHM / 3Dmigoto / ReShade)
    // so that subsequent runtime dynamic loads (e.g. Advapi32 for registry/theme parsing,
    // Gdi32, User32, Setupapi, Hid, DInput) do not trigger ReShade's LoadLibrary deadlock guard.
    preloadSystemLibraries();

    const HMODULE chained = LoadLibraryW(path.c_str());
    if (!chained) {
        edvr::Log::get().note(
            "advanced.real_dll = %s could not be loaded from %S (error %lu). Still "
            "forwarding to the system d3d11.dll, so ed-up works and the other mod does "
            "not. Check the name and that the file is really there.",
            configured.c_str(), path.c_str(), GetLastError());
        return;
    }

    // Only swap once the new module actually provides the entry points. A DLL
    // that loads but exports nothing useful would otherwise leave every call
    // jumping into a stub.
    auto create = reinterpret_cast<PFN_D3D11CreateDevice>(
        GetProcAddress(chained, "D3D11CreateDevice"));
    if (!create) {
        edvr::Log::get().note(
            "advanced.real_dll = %s loaded but exports no D3D11CreateDevice, so it is "
            "not a d3d11 proxy. Ignored; still forwarding to the system d3d11.dll.",
            configured.c_str());
        FreeLibrary(chained);
        return;
    }

    // Prefer the chained module, fall back to verified System32 for anything it
    // does not export. EDHM and ReShade wrap the entry points they care about
    // and no more; without the fallback the rest would become no-op stubs and
    // the game would lose functions that work fine in the system dll.
    const HMODULE systemFallback = edvr::probeSystemModule(true);
    size_t fromSystem = 0;
    const size_t missing = edvr::resolveProcsChained(
        chained, systemFallback, kExportNames, kExportCount, edvr_realProcs_d3d11,
        reinterpret_cast<void*>(&edvr_unresolved_d3d11), &fromSystem);

    g_realModule = chained;
    g_realCreateDevice = create;
    const auto swap = reinterpret_cast<PFN_D3D11CreateDeviceAndSwapChain>(
        GetProcAddress(chained, "D3D11CreateDeviceAndSwapChain"));
    g_realCreateDeviceAndSwapChain = swap ? swap : g_systemCreateDeviceAndSwapChain.load(std::memory_order_acquire);

    // Install IAT hooks on the chained proxy for LoadLibrary to bypass ReShade's deadlock guard
    edvr::iatHookInstallIn(chained, "kernel32.dll", "LoadLibraryA",
                          reinterpret_cast<void*>(&hookedLoadLibraryA), &g_patchChainedLoadLibraryA);
    edvr::iatHookInstallIn(chained, "kernel32.dll", "LoadLibraryW",
                          reinterpret_cast<void*>(&hookedLoadLibraryW), &g_patchChainedLoadLibraryW);
    edvr::iatHookInstallIn(chained, "kernel32.dll", "LoadLibraryExA",
                          reinterpret_cast<void*>(&hookedLoadLibraryExA), &g_patchChainedLoadLibraryExA);
    edvr::iatHookInstallIn(chained, "kernel32.dll", "LoadLibraryExW",
                          reinterpret_cast<void*>(&hookedLoadLibraryExW), &g_patchChainedLoadLibraryExW);

    edvr::Log::get().note(
        "LoadLibrary deadlock bypass installed in chained proxy: (A=%d, W=%d, ExA=%d, ExW=%d)",
        g_patchChainedLoadLibraryA.applied ? 1 : 0,
        g_patchChainedLoadLibraryW.applied ? 1 : 0,
        g_patchChainedLoadLibraryExA.applied ? 1 : 0,
        g_patchChainedLoadLibraryExW.applied ? 1 : 0);

    edvr::Log::get().note(
        "chaining through %S -- %zu export(s) from it, %zu from the system d3d11.dll, "
        "%zu unresolved",
        path.c_str(), kExportCount - fromSystem - missing, fromSystem, missing);
}

INIT_ONCE g_initOnce = INIT_ONCE_STATIC_INIT;

// Old logs, the runtime's included (log_retention.h). Run whether or not log.enabled writes one now: the runtime writes its
// log either way, into <game>\edup_logs, which log.dir does not move.
void pruneOldLogs(edvr::Config& cfg) {
    const int keep = cfg.getIntInRange("log.keep_sessions", 3, 0, 10000);
    edvr::LogPruneResult total = edvr::pruneLogFolder(cfg.logDir(), keep);
    const std::wstring gameLogs = *g_moduleDir + L"\\edup_logs";
    if (_wcsicmp(gameLogs.c_str(), cfg.logDir().c_str()) != 0) {
        const edvr::LogPruneResult game = edvr::pruneLogFolder(gameLogs, keep);
        total.removed += game.removed;
        total.failed += game.failed;
    }
    if (total.removed || total.failed) {
        edvr::Log::get().note("log housekeeping: removed %u old log file(s), keeping the newest %d session(s) of each kind "
                              "(log.keep_sessions); %u could not be removed",
                              total.removed, keep, total.failed);
    }
}

// Log the active x86-64 emulator or host machine once at startup so logs
// distinguish CrossArch, FEX, Rosetta, and native x86-64 runs.
void logEmulatorInfo() {
    constexpr USHORT kMachineAmd64 = 0x8664;
    constexpr USHORT kMachineArm64 = 0xAA64;
    using IsWow64Process2Fn = BOOL(WINAPI*)(HANDLE, USHORT*, USHORT*);

    USHORT processMachine = 0;
    USHORT nativeMachine = 0;
    bool haveMachines = false;
    if (HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll")) {
        auto fn = reinterpret_cast<IsWow64Process2Fn>(GetProcAddress(kernel32, "IsWow64Process2"));
        if (fn && fn(GetCurrentProcess(), &processMachine, &nativeMachine)) {
            haveMachines = true;
        }
    }

    char envEmulator[64] = {};
    wchar_t envEmulatorW[64] = {};
    const DWORD envLen = GetEnvironmentVariableW(
        L"CX_X86_EMULATOR", envEmulatorW, static_cast<DWORD>(sizeof(envEmulatorW) / sizeof(envEmulatorW[0])));
    if (envLen > 0 && envLen < sizeof(envEmulatorW) / sizeof(envEmulatorW[0])) {
        WideCharToMultiByte(CP_UTF8, 0, envEmulatorW, -1, envEmulator, static_cast<int>(sizeof(envEmulator)), nullptr, nullptr);
    }

    const bool hasCrossArch = GetModuleHandleW(L"libcrossarchitecture.dll") != nullptr;
    const bool hasFex = GetModuleHandleW(L"libarm64ecfex.dll") != nullptr;

    const char* label = "unknown";
    if (envEmulator[0] != '\0') {
        label = envEmulator;
    } else if (hasCrossArch) {
        label = "crossarch";
    } else if (hasFex) {
        label = "fex";
    } else if (haveMachines && nativeMachine == kMachineArm64) {
        label = "arm64-unknown";
    } else if (haveMachines && nativeMachine == kMachineAmd64) {
        label = "native-or-rosetta";
    }

    if (haveMachines) {
        edvr::Log::get().note(
            "emulator: %s (CX_X86_EMULATOR=%s, native=0x%04X, process=0x%04X, "
            "libcrossarchitecture.dll=%s, libarm64ecfex.dll=%s)",
            label,
            envEmulator[0] != '\0' ? envEmulator : "(unset)",
            static_cast<unsigned>(nativeMachine),
            static_cast<unsigned>(processMachine),
            hasCrossArch ? "loaded" : "no",
            hasFex ? "loaded" : "no");
    } else {
        edvr::Log::get().note(
            "emulator: %s (CX_X86_EMULATOR=%s, native=unknown, process=unknown, "
            "libcrossarchitecture.dll=%s, libarm64ecfex.dll=%s)",
            label,
            envEmulator[0] != '\0' ? envEmulator : "(unset)",
            hasCrossArch ? "loaded" : "no",
            hasFex ? "loaded" : "no");
    }
}

BOOL CALLBACK initOnceCallback(PINIT_ONCE, PVOID, PVOID*) {
    edvr::breadcrumb("gfx: first export call, opening log");
    edvr::Config& cfg = edvr::Config::get();
    cfg.init(*g_moduleDir);
    DWORD seedErr = 0;
    const edvr::SeedIniResult seeded = cfg.ensureDefaultIni(&seedErr);
    edvr::Log::get().open(cfg.logDir(), L"gfx");
    edvr::reportDeprecatedEnvironment();
    edvr::Log::get().note("ed-up d3d11 proxy attached; module dir %S",
                          g_moduleDir->c_str());
    if (seeded == edvr::SeedIniResult::Created) {
        edvr::Log::get().note("%s: no settings file found; created default %s at %S",
                              cfg.iniName(), cfg.iniName(), cfg.path().c_str());
    } else if (seeded == edvr::SeedIniResult::AlreadyExists) {
        cfg.normalizeFlatIniIfNeeded();
    } else if (seeded == edvr::SeedIniResult::Failed) {
        edvr::Log::get().note("WARNING: no settings file found and creating default %s at %S failed (err=%lu)",
                              cfg.iniName(), cfg.path().c_str(), static_cast<unsigned long>(seedErr));
    }
    pruneOldLogs(cfg);
    // THIS DLL IS PINNED HERE, once, before anything can start that outlives a
    // call: the journal worker starts at the first Present tick and fix.ui_quality's
    // HMD Quality refresh (a thread-pool callback) at the first frame boundary,
    // and both run this DLL's code on a thread nobody waits for. A FreeLibrary
    // unload would unmap the image under a pool callback (RC4 review F1; the
    // worker is held by the CRT's own thread start, but the pin does not lean on
    // that). Not in DllMain, and after the log opens so the line it writes can be
    // read: see src/common/module_pin.h. Every path to a device, so to a Present
    // tick and a frame boundary, comes through the two creation exports that call
    // this.
    edvr::pinGraphicsModuleOnce(reinterpret_cast<const void*>(&initOnceCallback));
    edvr::Log::get().note("%s", edvr::runtimeProfileLogLine().c_str());
    edvr::Log::get().note("game command line: %s", edvr::runtimeGameCommandLine().c_str());
    logEmulatorInfo();
    if (edvr::runtimeFeaturesAllowed()) {
        // As early as the profile and the settings allow: Windows fixes a window's DPI awareness when the window is made.
        edvr::nativeResolutionStartup();
        edvr::modeWatchStart();  // after the profile lines: the watch's first line follows them (mode_watch.h)

        const std::string build = edvr::gameBuildVersion();
        // The builds named here come from the list itself, never a literal. A
        // hard-coded number in this line survived one game update reading as
        // current when it no longer was, which is exactly the confusion the line
        // exists to prevent.
        const std::string verified = edvr::verifiedBuildList();
        if (edvr::gameBuildIsVerified()) {
            edvr::Log::get().note("game build %s -- one of the builds this was checked "
                                  "against (%s)",
                                  build.c_str(), verified.c_str());
        } else {
            // Not a warning, but not a promise either. The fixes that hook the
            // game's code bind addresses of one build; on another, the signature
            // resolver (src\common\game_build.h, issue 124) finds each by matching
            // the known build's whole function, and a fix comes up only where it
            // found every address it needs. Explorer Cam
            // stays off on any build but the known one. Until 2026-10-25 this
            // line said every fix found its target by shape, which was never true
            // of the hooks.
            edvr::Log::get().note(
                "game build %s -- not one of the builds this was checked against (%s). The "
                "fixes that hook the game look for the code they edit by matching the known "
                "build's functions (the \"game build:\" line says how many addresses were "
                "found), and each comes up only where it found everything it needs; the "
                "Explorer Cam stays off. The lines below say what each "
                "found, and nothing it did not find is touched.",
                build.empty() ? "(unreadable)" : build.c_str(), verified.c_str());
        }
        // An unknown build: the signature resolver starts here on a thread of its own (issue 124), so no hook pays it on the render thread
        // or in DllMain, and the Supersampling setter and getter hooks, which waited for it, install on that thread when it is done.
        // The TEMPORARY instrument (advanced.game_update_check): off, nothing; on, on the known build, the resolver runs once on a background
        // thread and logs whether it finds every address where the hooks' constants put it.
        edvr::gameBuildStartup(&edvr::uiPanelScaleInstallAfterResolve);
        // Before the menu's Continue: the HTTP pumps pay a TLS handshake per file unless each one keeps its
        // first libcurl multi handle. Build 334925 by its constants; another build by the calls' own bytes, found on a thread of its own;
        // anything not found exactly once and it leaves the game's calls alone.
        edvr::netKeepaliveInstall();
    } else {
        edvr::Log::get().note("passthrough: VR or invalid launch -- installing no hooks; forwarding D3D11 calls only.");
    }

    if (g_missingExports) {
        // Under DXMT this is expected: its d3d11.dll exports the device-creation entry points Elite calls and little else, so most of
        // the proxy's forwarded list (tools\d3d11_exports.txt) has nothing to forward to. Said as a note there, so a log read for a bug
        // report does not point at it; a missing D3D11CreateDevice(AndSwapChain), or any other d3d11.dll, keeps the warning. The two Elite
        // calls are wrapped, not forwarded, so they are not among the kExportCount this counts.
        if (edvr::flatModuleNamesDxmt(g_systemModule) && GetProcAddress(g_systemModule, "D3D11CreateDevice") &&
            GetProcAddress(g_systemModule, "D3D11CreateDeviceAndSwapChain")) {
            edvr::Log::get().note(
                "d3d11 exports: DXMT's d3d11.dll has D3D11CreateDevice and D3D11CreateDeviceAndSwapChain, the two Elite calls (ED-UP "
                "wraps them), and %zu of the %zu other exports ED-UP forwards; a call to one of the rest returns 0 (expected, harmless)",
                kExportCount - g_missingExports, kExportCount);
        } else {
            edvr::Log::get().note(
                "WARNING: %zu of %zu d3d11 exports did not resolve against the d3d11.dll in use "
                "(the proxy's list is pinned in tools\\d3d11_exports.txt)",
                g_missingExports, kExportCount);
        }
    }
    // Install IAT hooks on the game executable for LoadLibrary deadlock bypass
    edvr::iatHookInstall("kernel32.dll", "LoadLibraryA",
                         reinterpret_cast<void*>(&hookedLoadLibraryA), &g_patchExeLoadLibraryA);
    edvr::iatHookInstall("kernel32.dll", "LoadLibraryW",
                         reinterpret_cast<void*>(&hookedExeLoadLibraryW), &g_patchExeLoadLibraryW);
    edvr::iatHookInstall("kernel32.dll", "LoadLibraryExA",
                         reinterpret_cast<void*>(&hookedLoadLibraryExA), &g_patchExeLoadLibraryExA);
    edvr::iatHookInstall("kernel32.dll", "LoadLibraryExW",
                         reinterpret_cast<void*>(&hookedLoadLibraryExW), &g_patchExeLoadLibraryExW);

    edvr::Log::get().note(
        "LoadLibrary deadlock bypass installed in executable: (A=%d, W=%d, ExA=%d, ExW=%d)",
        g_patchExeLoadLibraryA.applied ? 1 : 0,
        g_patchExeLoadLibraryW.applied ? 1 : 0,
        g_patchExeLoadLibraryExA.applied ? 1 : 0,
        g_patchExeLoadLibraryExW.applied ? 1 : 0);

    // Now, out from under the loader lock, is when another proxy can safely be
    // brought in. Publish the verified recursion targets first (#255).
    edvr::probeSystemModule(true);

    chainThroughOtherProxy(cfg);

    // Which DLL is really being forwarded to, asked of the module itself rather
    // than assumed -- intent and outcome can differ. If someone reports that
    // another mod stopped working, this line is the first thing worth seeing.
    wchar_t realPath[MAX_PATH]{};
    const DWORD n = g_realModule ? GetModuleFileNameW(g_realModule, realPath, MAX_PATH) : 0;
    if (n == 0 || n >= MAX_PATH) wcscpy_s(realPath, L"(unknown)");
    edvr::Log::get().note("forwarding to %S", realPath);
    edvr::breadcrumb("gfx: log open");
    // From here on an unhandled exception names the module it came from
    // instead of leaving the trail blank. Faults on our own frame path do not
    // arrive here -- guard.h absorbs those deliberately -- so what this catches
    // is the ones nobody claimed. See breadcrumbInstallCrashHandler.
    edvr::breadcrumbInstallCrashHandler();
    edvr::plugins::PluginManager::instance().initialize(*g_moduleDir);
    return TRUE;
}

void ensureInitialised() {
    InitOnceExecuteOnce(&g_initOnce, initOnceCallback, nullptr, nullptr);
}

void shutdown() {
    edvr::plugins::PluginManager::instance().shutdown();
    // Per-site fault totals, so "logged once" does not mean "counted once".
    edvr::reportFaultSites();
    edvr::shutdownDeviceHooks();

    edvr::iatHookUninstall(&g_patchChainedLoadLibraryA);
    edvr::iatHookUninstall(&g_patchChainedLoadLibraryW);
    edvr::iatHookUninstall(&g_patchChainedLoadLibraryExA);
    edvr::iatHookUninstall(&g_patchChainedLoadLibraryExW);
    edvr::iatHookUninstall(&g_patchExeLoadLibraryA);
    edvr::iatHookUninstall(&g_patchExeLoadLibraryW);
    edvr::iatHookUninstall(&g_patchExeLoadLibraryExA);
    edvr::iatHookUninstall(&g_patchExeLoadLibraryExW);

    // Before the module goes: a filter pointing into an unmapped image would
    // take the game's own crash reporting down with it.
    edvr::breadcrumbRemoveCrashHandler();
    edvr::Log::get().note("ed-up d3d11 proxy detaching");
    edvr::Log::get().close();
}

// Depth of this thread's journey through our own device-creation exports.
//
// Breaks the loop when a chained proxy asks for "the original d3d11.dll" BY
// NAME. The module already loaded under that name is us, so it gets our export
// back, calls it, and we call the chain again -- forever. Verified: it ends in
// STATUS_STACK_OVERFLOW, 0xC00000FD, with nothing logged, which is exactly what
// EDHM users reported.
//
// 3Dmigoto resolves the original that way, so this is not a hypothetical.
//
// Depth 1 is the game calling us, and goes to the chain. Depth 2 or more is the
// chain calling back, and must go to the system copy or nothing ever reaches
// Direct3D.
thread_local int g_createDepth = 0;

struct CreateDepth {
    CreateDepth() { ++g_createDepth; }
    ~CreateDepth() { --g_createDepth; }
    bool reentrant() const { return g_createDepth > 1; }
};

bool g_loopReported = false;

void reportLoopOnce() {
    if (g_loopReported) return;
    g_loopReported = true;
    // A breadcrumb as well as the log: breadcrumbs are written immediately with
    // no buffering, so they survive whatever happens next.
    edvr::breadcrumb("gfx: chained proxy called us back, routing it to the system dll");
    edvr::Log::get().note(
        "the chained proxy asked for d3d11.dll and got ed-up, because that is the name "
        "ed-up is loaded under. Sending it to the system d3d11.dll instead, which is what "
        "it actually wanted. Both mods still work; without this the two would call each "
        "other until the stack ran out.");
}

}  // namespace

// The graphics DLL's one-time setup (config, log, module pin) for vr_ssaa_hold.cpp's loader thunk: the game can run its settings
// loader before the first device creation, which is the other way in. The same work, once.
void edvrGraphicsEnsureInitialised() { ensureInitialised(); }

namespace edvr {

// The mechanism decision, made from the fact that actually settles safety:
// whose CODE implements this context's methods?
//
// Not where the vtable ARRAY lives -- the first cut of this asked that, and a
// Pimax + OpenComposite rig refuted it in a day (2026-08-18): D3D11 handed out
// a context whose vtable array is on the heap while every entry points into
// system32\d3d11.dll. The array-location probe called that a wrapper, chose
// InPlace, and lost the 64-round war to the runtime re-pointing its own table
// -- the exact failure CopyVptr exists to dodge, not taken because the probe
// mislabelled the object.
//
// Entries pointing into the system module (Windows' own d3d11.dll, probeSystemModule below) mean the
// runtime owns this object: a vptr swap is safe -- there is no wrapper to
// break -- and `auto` gives it the LIVE private table, which stays in step
// with the runtime re-pointing its own entries (the #20/#21 hang) because
// every slot forwards to the runtime's current one at the moment of the call.
// A ReShade wrapper's entries point into ReShade's module, so they do NOT
// count here and the object stays InPlace -- issue #6 avoided. A threshold,
// not all-or-nothing, because a thin wrapper may forward some slots straight
// to d3d11.dll; a clear majority in d3d11.dll is the runtime's own table.
//
// WHICH MODULE THAT IS is checked, not assumed. g_systemModule is the return of a LoadLibraryW inside DllMain, and a
// hook on LoadLibraryExW can answer that load with a different d3d11.dll (src\common\system_d3d11.h). A Windows rig
// running EDHM ahead of EDVR logged "0 of 96" entries inside Windows' d3d11.dll beside a second line naming d3d11.dll
// as the module backing 96 of the same 96: both can print only if the handle was not System32's module
// (docs\windows-d3d11-system-module-2026-11-07.md). What the wrong handle does is in the code: the probe counts against
// the wrong image and picks the shared table, and reclaim, which adopts a re-point only from the module it was told
// implements the context, adopts none of Windows' own. That the rig's draws=0 copies=0 is that, and which module the
// handle was, is not shown yet; the line this writes names it. This is the one place the module is chosen. It is not
// decided in DllMain, where nothing can be looked up safely. Startup and the context probe share the verified answer.
// Only the context probe and slot reclaim accept the original unverified handle when System32 is still unmapped.
//
// A verified answer is kept. An unverified one (System32's module not found mapped) is asked again at each call, so a
// module that was not yet mapped at startup can still be found when the device exists.
static HMODULE probeSystemModule(bool requireVerified) {
    static std::atomic<HMODULE> verified{nullptr};
    if (HMODULE known = verified.load(std::memory_order_acquire)) return known;

    static SRWLOCK lock = SRWLOCK_INIT;
    AcquireSRWLockExclusive(&lock);
    struct Unlock {
        SRWLOCK& lock;
        ~Unlock() { ReleaseSRWLockExclusive(&lock); }
    } unlock{lock};
    if (HMODULE known = verified.load(std::memory_order_acquire)) return known;

    SystemD3D11Choice choice = chooseSystemD3D11(g_systemModule);
    pinVerifiedSystemD3D11(choice, g_systemModule);
    const SystemD3D11Exports exports = resolveSystemD3D11ExportsFrom(choice, g_selfModule, nullptr, nullptr);
    if (requireVerified && !exports.fallbackModule) return nullptr;
    const wchar_t* held = choice.heldPath.empty() ? L"(no module)" : choice.heldPath.c_str();
    const wchar_t* wanted = choice.wantedPath.empty() ? L"<System32>\\d3d11.dll" : choice.wantedPath.c_str();
    if (!exports.fallbackModule) {
        Log::get().note(
            "system d3d11.dll: LoadLibrary returned %S for %S at startup, and System32's own module could "
            "not be found mapped, so the context probe and slot reclaim use that handle as it is, UNVERIFIED. "
            "If the probe below says 0 of 96 sampled entries are inside Windows' d3d11.dll, this is the "
            "first place to look.",
            held, wanted);
        return choice.module;
    }
    if (std::strcmp(choice.route, "held") == 0) {
        Log::get().note(
            "system d3d11.dll: the module LoadLibrary returned at startup is Windows' own (%S); the context "
            "probe and slot reclaim name it.",
            held);
    } else {
        Log::get().note(
            "system d3d11.dll: LoadLibrary returned %S for %S at startup -- NOT Windows' own. Something "
            "answered that load with a different module; a hook on LoadLibraryExW returning its own d3d11.dll "
            "is the known way (3Dmigoto and EDHM with load_library_redirect = 2). The context probe and slot "
            "reclaim use the System32 module found mapped instead (%p, by %s). Counted against the handle "
            "at startup, a context whose methods are all Windows' own reads as a wrapper's, and reclaim "
            "adopts none of Windows' own re-points of ED-UP's hooks.",
            held, wanted, static_cast<void*>(choice.module), choice.route);
    }
    g_systemCreateDevice.store(reinterpret_cast<PFN_D3D11CreateDevice>(exports.createDevice), std::memory_order_release);
    g_systemCreateDeviceAndSwapChain.store(
        reinterpret_cast<PFN_D3D11CreateDeviceAndSwapChain>(exports.createDeviceAndSwapChain), std::memory_order_release);
    verified.store(exports.fallbackModule, std::memory_order_release);
    return exports.fallbackModule;
}

void* systemD3D11Module() { return probeSystemModule(); }

// The mode's name for a log line. One function because three call sites in
// here print it and a fourth reads it back out of a field report -- and a
// ternary that says "CopyVptr : InPlace" silently renames the third mode to
// InPlace the moment it exists, which is the kind of wrong log line that costs
// a session to notice.
static const char* hookModeName(HookMode m) {
    switch (m) {
        case HookMode::CopyVptr: return "CopyVptr";
        case HookMode::LiveCopy: return "LiveCopy";
        default:                 return "InPlace";
    }
}

HookMode contextHookModeFor(ID3D11DeviceContext* ctx) {
    // The checked module, before anything else: its identity line is the first thing this probe writes.
    HMODULE const systemModule = probeSystemModule();
    if (!ctx || !systemModule) return HookMode::InPlace;
    void** vt = nullptr;
    if (!guarded("contextHookModeFor/read-vptr",
                 [&] { vt = *reinterpret_cast<void***>(ctx); })) {
        return HookMode::InPlace;
    }
    // Sample a generous prefix -- ID3D11DeviceContext has ~140 methods, and a
    // wrapper that forwards a handful while intercepting the rest must not be
    // read as the runtime's own.
    constexpr size_t kSample = 96;
    const size_t inSystem = edvr::vtableEntriesInModule(vt, kSample, systemModule);
    const bool arrayInside = edvr::vtableInsideModule(vt, systemModule);

    // A HIGH bar, not a bare majority, and the field data is why. A genuine
    // runtime context samples 93-96 of 96 inside d3d11.dll -- essentially all
    // of it (measured 2026-08-18 on the Pimax/OpenComposite/OpenXR-Toolkit
    // rig). A real wrapper (ReShade) points ~every entry at its OWN module, so
    // it samples near zero. The two populations sit at the opposite ends of
    // the range with nothing legitimate in between, so the threshold belongs
    // up near the runtime's own number, not at 50%: a hypothetical thin
    // wrapper that forwarded MOST slots as raw d3d11.dll addresses while
    // intercepting a few would clear a bare majority and get its vptr swapped
    // -- issue #6 by another door. 75% keeps a 20-point margin below the
    // runtime and a 65-point gap above any wrapper, and InPlace (the safe
    // default) catches everything that does not clearly clear it.
    const HookMode probed =
        (inSystem * 4 >= kSample * 3) ? HookMode::LiveCopy : HookMode::InPlace;

    // THE OVERRIDE, and why the probe needs one.
    //
    // The probe answers "whose code backs this object", which is the right
    // question for issue #6 and settles nothing else. It cannot answer the one
    // issue #21 asked: what if the runtime's own table is being re-pointed
    // CONTINUOUSLY, so a private copy is not a snapshot of a settled table but
    // a freeze-frame of a moving one? On that rig every CopyVptr release since
    // 0.7.5 dies about a second and a half after the hooks arm, and 0.7.4 --
    // the last in-place-only release -- does not. Nothing in edvr.ini could
    // ask that question, so the reporter had to answer it by installing five
    // years of releases one at a time.
    //
    // This key is that experiment, kept. It also stands in for the mechanism
    // the field keeps needing and this file keeps not having: a rig where one
    // mode is fatal can pick the other for itself, in a text file, without a
    // build.
    const std::string want;  // unset: removed by the strip; its stand-in "off" until 2026-12-02 was parsed as a malformed value and refused, logged
    HookMode mode = probed;
    const char* forced = nullptr;
    if (_stricmp(want.c_str(), "shared") == 0 ||
        _stricmp(want.c_str(), "inplace") == 0 ||
        _stricmp(want.c_str(), "in-place") == 0) {
        mode = HookMode::InPlace;
        forced = "shared";
    } else if (_stricmp(want.c_str(), "private") == 0 ||
               _stricmp(want.c_str(), "copy") == 0 ||
               _stricmp(want.c_str(), "copyvptr") == 0) {
        mode = HookMode::CopyVptr;
        forced = "private";
    } else if (_stricmp(want.c_str(), "live") == 0 ||
               _stricmp(want.c_str(), "livecopy") == 0) {
        // The third mechanism (issue #21), and since the launch-crash fix what
        // `auto` ALREADY picks when the runtime's own code backs the object --
        // see the probe above. Naming it here only changes the outcome on a rig
        // the probe reads as a wrapper (where auto lands on InPlace) and
        // otherwise just pins the choice explicitly for a log. The frozen
        // private copy is now the one reached only by asking, as `private`.
        mode = HookMode::LiveCopy;
        forced = "live";
    } else if (!want.empty() && _stricmp(want.c_str(), "auto") != 0) {
        // A misspelling must not read as an unset key. This is the setting a
        // crashing user is asked to set and then report two logs from, and
        // "privat" or "in_place" falling silently through to the probe would
        // make the two runs identical and the whole experiment a waste of
        // their evening. Config's own numeric and boolean readers say this for
        // their own bad values; a string one has to say it itself.
        Log::get().note(
            "%s: context_hook_mode = \"%s\" is not one of auto, "
            "shared, private or live, so it was IGNORED and the probe decided as "
            "usual. Check the spelling.",
            Config::get().iniName(), want.c_str());
    }

    Log::get().note(
        "context hook mode: %s -- %zu of %zu sampled vtable entries are inside "
        "Windows' d3d11.dll, and the vtable array itself is %s it. The live "
        "private table is chosen when the runtime's own code backs the methods: "
        "the object then dispatches through a table of ED-UP's own in which every "
        "entry forwards to the runtime's current method for that slot, read at "
        "the call, so the runtime re-laying its own table every frame -- the "
        "#20/#21 hang -- cannot desync it. InPlace when a wrapper owns them "
        "(issue #6 safety). CopyVptr is the older frozen copy, kept as an opt-in "
        "escape hatch and reached only by asking for it.",
        hookModeName(mode), inSystem, kSample,
        arrayInside ? "inside" : "outside");
    if (forced) {
        // Said separately and always, never folded into the line above: a
        // forced mode is the single most important fact about a log that is
        // being compared with another log, and it must not be something a
        // reader has to notice the ABSENCE of a word to spot.
        Log::get().note(
            "context hook mode: FORCED to %s by context_hook_mode = "
            "%s. The probe on its own would have chosen %s. Remove the setting "
            "to go back to the probe.",
            forced, want.c_str(), hookModeName(probed));
    }
    // WHOSE CODE IT IS, when it is not Windows' -- for the flat F8 panel's note (flat_wrapper_note.h). The probe above says
    // THAT a wrapper owns the methods; this names the file, because "ReShade is why it costs frame time" is the sentence a
    // person can act on and "0 of 96" is not. The decision (only an in-place session on a probe that found no runtime
    // code; never a live copy, never a forced mode) is the header's, so the rig can drive it.
    {
        char owner[sizeof(g_wrapperFile)] = {};
        const size_t owned = edvr::vtableDominantOtherModule(vt, kSample, systemModule, owner, sizeof(owner));
        if (const char* file = flatWrapperFile(mode, probed, owner)) {
            if (!g_wrapperFileSet.load(std::memory_order_acquire)) {
                std::memcpy(g_wrapperFile, file, std::strlen(file) + 1);
                g_wrapperFileSet.store(true, std::memory_order_release);
            }
            Log::get().note(
                "context hook mode: %s backs %zu of the %zu sampled methods of the immediate context in place of "
                "Windows' d3d11.dll. That is a graphics wrapper (ReShade and its kind): every call ED-UP makes on the "
                "context goes through it first, and a temporal mode makes thousands of calls a frame. The F8 panel says "
                "so while a temporal mode is selected.",
                file, owned, kSample);
        }
    }
    return mode;
}

const char* contextWrapperFile() {
    return g_wrapperFileSet.load(std::memory_order_acquire) ? g_wrapperFile : nullptr;
}

}  // namespace edvr

// Exported as D3D11CreateDevice / D3D11CreateDeviceAndSwapChain by the
// generated .def. The edvr_impl_ prefix keeps our definitions from colliding
// with the declarations in d3d11.h.
extern "C" HRESULT WINAPI edvr_impl_D3D11CreateDevice(
    IDXGIAdapter* adapter, D3D_DRIVER_TYPE driverType, HMODULE software, UINT flags,
    const D3D_FEATURE_LEVEL* featureLevels, UINT numFeatureLevels, UINT sdkVersion,
    ID3D11Device** ppDevice, D3D_FEATURE_LEVEL* pFeatureLevel,
    ID3D11DeviceContext** ppContext) {
    // Re-entry uses the published system target without any initialization or
    // module lookup. The caller may still be under the loader lock.
    // Preserve the loader-phase refusal: a redirected dependency may call back
    // before loaderPhase has published the real export. Do not initialize then.
    if (!g_realCreateDevice) return E_FAIL;
    CreateDepth depth;
    const bool reentrant = depth.reentrant();
    if (!reentrant) ensureInitialised();
    const auto target = reentrant ? g_systemCreateDevice.load(std::memory_order_acquire) : g_realCreateDevice;
    if (!target) return E_FAIL;
    if (reentrant) {
        reportLoopOnce();
    }

    const HRESULT hr =
        target(adapter, driverType, software, flags, featureLevels,
               numFeatureLevels, sdkVersion, ppDevice, pFeatureLevel, ppContext);
    // Only hook on the way out of the OUTERMOST call. Hooking the device a
    // second time on the way back up would install our vtable copy twice.
    if (SUCCEEDED(hr) && ppDevice && *ppDevice && !reentrant) {
        attachToDevice(*ppDevice, nullptr, driverType, flags, hr);
    }
    return hr;
}

extern "C" HRESULT WINAPI edvr_impl_D3D11CreateDeviceAndSwapChain(
    IDXGIAdapter* adapter, D3D_DRIVER_TYPE driverType, HMODULE software, UINT flags,
    const D3D_FEATURE_LEVEL* featureLevels, UINT numFeatureLevels, UINT sdkVersion,
    const DXGI_SWAP_CHAIN_DESC* swapChainDesc, IDXGISwapChain** ppSwapChain,
    ID3D11Device** ppDevice, D3D_FEATURE_LEVEL* pFeatureLevel,
    ID3D11DeviceContext** ppContext) {
    if (!g_realCreateDeviceAndSwapChain) return E_FAIL;
    CreateDepth depth;
    const bool reentrant = depth.reentrant();
    if (!reentrant) ensureInitialised();
    const auto target = reentrant
        ? g_systemCreateDeviceAndSwapChain.load(std::memory_order_acquire) : g_realCreateDeviceAndSwapChain;
    if (!target) return E_FAIL;
    if (reentrant) {
        reportLoopOnce();
    }

    const HRESULT hr = target(
        adapter, driverType, software, flags, featureLevels, numFeatureLevels, sdkVersion,
        swapChainDesc, ppSwapChain, ppDevice, pFeatureLevel, ppContext);
    if (SUCCEEDED(hr) && ppDevice && *ppDevice && !reentrant) {
        attachToDevice(*ppDevice, ppSwapChain ? *ppSwapChain : nullptr, driverType, flags, hr);
    }
    return hr;
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID reserved) {
    switch (reason) {
        case DLL_PROCESS_ATTACH:
            g_selfModule = module;
            DisableThreadLibraryCalls(module);
            // CodeHook's near-trampoline pool (code_hook.h): two regions within reach of the game's image, reserved before
            // anything else has a chance to map memory there. Reserve only -- nothing committed, logged or configured.
            edvr::codeHookReserveNear(GetModuleHandleW(nullptr));
            edvr::codeHookReserveNear(GetModuleHandleW(nullptr));
            loaderPhase();
            edvr::inputGateInstallEarly();
            // The flat game's native resolution (advanced.native_resolution, on by default): the executable's screen-query
            // imports, so flat DPI awareness is set before Elite measures the monitor without pulling full ED-UP start-up
            // earlier. Pointer swaps only, game process only.
            edvr::nativeResolutionInstallEarly(g_moduleDir ? g_moduleDir->c_str() : nullptr);
            // The Supersampling setter and getter hooks fix.ui_quality sizes panels from (ui_panel_scale.h): pure memory reads
            // and writes, the build gate first. In a process whose main module is not EliteDangerous64.exe (the installer, say)
            // they refuse silently; on an unknown build of the game they wait for the signature resolve, which never runs here
            // under the loader lock (gameBuildStartup's thread installs them). No config, file or log here.
            edvr::uiPanelScaleInstallEarly();
            break;

        case DLL_PROCESS_DETACH:
            edvr::nativeResolutionUninstallEarly();
            // reserved != NULL means process termination: other threads are
            // already dead and may have been holding our spinlock or the heap
            // lock. Do the minimum and leak the rest.
            if (reserved != nullptr) {
                // First: nothing may be written behind the closing crumb (the heartbeat's writer thread is dead
                // by now, but a post it never wrote is dropped, not left pending).
                edvr::breadcrumbHeartbeatClose();
                edvr::breadcrumb("gfx: process exit");
                // Getting here at all means the game exited rather than
                // died, so the sentinel comes down. One DeleteFileW, which
                // is no more than the breadcrumb above already does.
                edvr::deviceHookNoteCleanExit();
                edvr::Log::get().detachDuringProcessExit();
            } else {
                // A FreeLibrary unload. In the game this branch cannot be
                // reached: Elite's exe imports d3d11.dll statically, so the
                // load count never gets to zero, and the first device creation
                // pins this module besides (initOnceCallback, module_pin.h). It
                // stays for a host that loads the DLL and lets go of it before
                // that -- a tool, a rig -- where nothing detached is running yet
                // and this is the right teardown.
                edvr::breadcrumbHeartbeatClose();
                edvr::breadcrumb("gfx: FreeLibrary unload");
                shutdown();
            }
            break;

        default:
            break;
    }
    return TRUE;
}
