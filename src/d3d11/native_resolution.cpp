// The flat game's native resolution under Windows scaling: the Windows calls. The decision and its words are
// src\common\native_resolution.h's.
//
// The calls are looked up in user32 at run time and their context values are written out here, so the file needs
// no particular _WIN32_WINNT: SetProcessDpiAwarenessContext is Windows 10 1703, GetWindowDpiAwarenessContext and
// GetAwarenessFromDpiAwarenessContext are 1607. Where one is missing the line says so.
//
// The awareness asked for is per-monitor (version 1), the same one the Compatibility tab's "Override high DPI
// scaling behavior: Application" gives the game: that is the state flown on 2026-12-04.
//
// WHEN. Setting it at Elite's first d3d11 call came too late (2026-12-04 01:04, log edvr_gfx_20261204_010445): the
// window was made per-monitor aware, but Elite had already measured the monitor while unaware, read 2560x1440, and
// made a 2560x1440 borderless window in the top left corner of the 3840x2160 screen. Elite measures with user32
// imports of its executable (GetSystemMetrics, GetMonitorInfoA, EnumDisplayMonitors, EnumDisplaySettingsA,
// EnumDisplayDevicesA; dumpbin /imports, build 337337). So DllMain swaps those import slots, and CreateWindowExW's,
// for hooks: the first to run evaluates only the launch profile (runtime_profile.h: edup_profile.ini, Settings.xml,
// command line) and calls SetProcessDpiAwarenessContext in the flat profile, stashing the result for
// nativeResolutionStartup() to log once ED-UP's log opens. Full ED-UP start-up (proxy chaining, plugins, signature
// threads, LoadLibrary/cursor hooks) stays at its normal entry point, leaving VR and chained-proxy start-up order
// unchanged. An unload puts the slots back (nativeResolutionUninstallEarly, DllMain's detach).
#include "native_resolution.h"

#include <windows.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "../common/config.h"            // executableDirectory
#include "../common/game_build_core.h"   // gamesig::isGameExecutable
#include "../common/iat_hook.h"
#include "../common/iniedit.h"           // readFileBytes, writeFileAtomic
#include "../common/log.h"
#include "../common/native_resolution.h"
#include "../common/runtime_profile.h"
#include "flat_elite_settings.h"         // flatCustomFxcfgVersion

namespace edvr {
namespace {

// ---- the early DPI check: the executable's screen queries (see WHEN above) ----
IatPatch g_patchMetrics, g_patchMonitorInfo, g_patchEnumMonitors, g_patchEnumSettings, g_patchEnumDevices,
    g_patchCreateWindow;
const wchar_t* g_moduleDir = nullptr;             // persistent pointer from loaderPhase() in DllMain
unsigned g_patchesApplied = 0;                    // written in DllMain, read after the log opens

using DpiContext = HANDLE;   // DPI_AWARENESS_CONTEXT
// DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE, as winuser.h defines it.
const DpiContext kPerMonitorAware = reinterpret_cast<DpiContext>(static_cast<intptr_t>(-3));

using SetProcessContextFn = BOOL(WINAPI*)(DpiContext);
using GetThreadContextFn = DpiContext(WINAPI*)();
using GetWindowContextFn = DpiContext(WINAPI*)(HWND);
using AwarenessFromContextFn = int(WINAPI*)(DpiContext);
using DpiForWindowFn = UINT(WINAPI*)(HWND);

struct User32Dpi {
    SetProcessContextFn setProcess = nullptr;
    GetThreadContextFn threadContext = nullptr;
    GetWindowContextFn windowContext = nullptr;
    AwarenessFromContextFn awarenessOf = nullptr;
    DpiForWindowFn dpiForWindow = nullptr;
};

User32Dpi resolveUser32() {
    User32Dpi u;
    const HMODULE user = GetModuleHandleW(L"user32.dll");   // Elite imports it, so it is mapped before this DLL
    if (!user) return u;
    u.setProcess = reinterpret_cast<SetProcessContextFn>(GetProcAddress(user, "SetProcessDpiAwarenessContext"));
    u.threadContext = reinterpret_cast<GetThreadContextFn>(GetProcAddress(user, "GetThreadDpiAwarenessContext"));
    u.windowContext = reinterpret_cast<GetWindowContextFn>(GetProcAddress(user, "GetWindowDpiAwarenessContext"));
    u.awarenessOf = reinterpret_cast<AwarenessFromContextFn>(GetProcAddress(user, "GetAwarenessFromDpiAwarenessContext"));
    u.dpiForWindow = reinterpret_cast<DpiForWindowFn>(GetProcAddress(user, "GetDpiForWindow"));
    return u;
}

// The calling thread's awareness, which is the process's unless the thread set its own: this runs on the thread of
// Elite's first hooked screen query or ED-UP start-up, which sets none.
nativeres::Awareness processAwareness(const User32Dpi& u) {
    if (!u.threadContext || !u.awarenessOf) return nativeres::Awareness::Unknown;
    return nativeres::awarenessFrom(u.awarenessOf(u.threadContext()));
}

struct WindowCount {
    DWORD pid = 0;
    unsigned all = 0;
    unsigned visible = 0;
};

BOOL CALLBACK countWindow(HWND hwnd, LPARAM param) {
    WindowCount* c = reinterpret_cast<WindowCount*>(param);
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == c->pid) {
        ++c->all;
        if (IsWindowVisible(hwnd)) ++c->visible;
    }
    return TRUE;
}

WindowCount gameWindows() {
    WindowCount c;
    c.pid = GetCurrentProcessId();
    EnumWindows(&countWindow, reinterpret_cast<LPARAM>(&c));
    return c;
}

// Read an early flat INI string before Config opens (the game measures the display before ED-UP starts).
std::string earlyFlatIniString(const std::wstring& dir, const wchar_t* section, const wchar_t* key,
                               const wchar_t* def) {
    if (dir.empty()) {
        std::string d;
        for (const wchar_t* p = def; *p; ++p) d.push_back(*p < 128 ? static_cast<char>(*p) : '?');
        return d;
    }
    for (const wchar_t* name : {L"edup-flat.ini", L"edvr-flat.ini"}) {
        const std::wstring path = dir + L"\\" + name;
        if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) continue;
        wchar_t wide[64] = {};
        GetPrivateProfileStringW(section, key, def, wide, 64, path.c_str());
        std::string text;
        for (int i = 0; i < 63 && wide[i]; ++i) text.push_back(wide[i] < 128 ? static_cast<char>(wide[i]) : '?');
        return text;
    }
    std::string d;
    for (const wchar_t* p = def; *p; ++p) d.push_back(*p < 128 ? static_cast<char>(*p) : '?');
    return d;
}

bool earlySettingOn(const std::wstring& dir) {
    return nativeres::settingOn(earlyFlatIniString(dir, L"advanced", L"native_resolution", L"on").c_str());
}

std::wstring eliteGraphicsFolderEarly() {
    wchar_t appdata[MAX_PATH] = {};
    const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", appdata, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return std::wstring();
    return std::wstring(appdata) + L"\\Frontier Developments\\Elite Dangerous\\Options\\Graphics";
}

bool replaceXmlTagValue(std::string* xml, const char* tag, const std::string& newVal, bool* changed,
                        std::string* oldVal) {
    const std::string open = std::string("<") + tag + ">";
    const std::string close = std::string("</") + tag + ">";
    const size_t a = xml->find(open);
    if (a == std::string::npos) return false;
    const size_t vStart = a + open.size();
    const size_t b = xml->find(close, vStart);
    if (b == std::string::npos) return false;
    const std::string cur = xml->substr(vStart, b - vStart);
    if (oldVal) *oldVal = cur;
    if (cur == newVal) return true;
    xml->replace(vStart, b - vStart, newVal);
    if (changed) *changed = true;
    return true;
}

float renderScaleValueOf(const std::string& mode) {
    if (_stricmp(mode.c_str(), "33") == 0) return 0.333333f;
    if (_stricmp(mode.c_str(), "40") == 0) return 0.400000f;
    if (_stricmp(mode.c_str(), "50") == 0) return 0.500000f;
    if (_stricmp(mode.c_str(), "67") == 0) return 0.666667f;
    if (_stricmp(mode.c_str(), "75") == 0) return 0.750000f;
    if (_stricmp(mode.c_str(), "85") == 0) return 0.850000f;
    if (_stricmp(mode.c_str(), "100") == 0) return 1.000000f;
    return 0.0f;
}

struct EarlyDpiResult {
    const char* firstQuery = nullptr;   // null: nativeResolutionStartup ran before any hooked screen query
    bool settingOn = false;             // effective native_resolution awareness choice
    std::string targetResMode;          // performance.target_resolution as read early
    std::string renderScaleMode;        // performance.render_scale as read early
    char targetResNote[192] = {};
    char renderScaleNote[192] = {};
    RuntimeProfile profile = RuntimeProfile::Passthrough;
    nativeres::Awareness before = nativeres::Awareness::Unknown;
    nativeres::Awareness after = nativeres::Awareness::Unknown;
    nativeres::Action action = nativeres::Action::NotFlat;
    WindowCount windows{};
    bool hasSetProcess = false;
    bool setOk = false;
    DWORD setError = 0;
};

INIT_ONCE g_dpiOnce = INIT_ONCE_STATIC_INIT;
std::atomic<bool> g_dpiDone{false};
EarlyDpiResult g_dpiResult{};

void applyEarlyTargetResolution(EarlyDpiResult* r) {
    if (!r || _stricmp(r->targetResMode.c_str(), "game") == 0 || r->targetResMode.empty()) return;
    int targetW = 0, targetH = 0;
    if (_stricmp(r->targetResMode.c_str(), "native") == 0 || _stricmp(r->targetResMode.c_str(), "logical") == 0) {
        auto origMetrics = g_patchMetrics.original
            ? reinterpret_cast<int(WINAPI*)(int)>(g_patchMetrics.original)
            : &GetSystemMetrics;
        targetW = origMetrics(SM_CXSCREEN);
        targetH = origMetrics(SM_CYSCREEN);
    } else if (_stricmp(r->targetResMode.c_str(), "1440p") == 0) {
        targetW = 2560; targetH = 1440;
    } else if (_stricmp(r->targetResMode.c_str(), "1080p") == 0) {
        targetW = 1920; targetH = 1080;
    } else {
        std::snprintf(r->targetResNote, sizeof(r->targetResNote),
                      "target_resolution='%s' unknown; left DisplaySettings.xml untouched", r->targetResMode.c_str());
        return;
    }
    if (targetW <= 0 || targetH <= 0) {
        std::snprintf(r->targetResNote, sizeof(r->targetResNote),
                      "target_resolution=%s: display size query returned %dx%d", r->targetResMode.c_str(), targetW, targetH);
        return;
    }
    const std::wstring folder = eliteGraphicsFolderEarly();
    if (folder.empty()) return;
    const std::wstring xmlPath = folder + L"\\DisplaySettings.xml";
    std::string xml;
    if (!readFileBytes(xmlPath, &xml) || xml.empty()) {
        std::snprintf(r->targetResNote, sizeof(r->targetResNote),
                      "target_resolution=%s (%dx%d): DisplaySettings.xml not found", r->targetResMode.c_str(), targetW, targetH);
        return;
    }
    bool changed = false;
    std::string oldW, oldH;
    const bool okW = replaceXmlTagValue(&xml, "ScreenWidth", std::to_string(targetW), &changed, &oldW);
    const bool okH = replaceXmlTagValue(&xml, "ScreenHeight", std::to_string(targetH), &changed, &oldH);
    if (!okW || !okH) {
        std::snprintf(r->targetResNote, sizeof(r->targetResNote),
                      "target_resolution=%s: DisplaySettings.xml missing ScreenWidth/ScreenHeight tags", r->targetResMode.c_str());
        return;
    }
    if (!changed) {
        std::snprintf(r->targetResNote, sizeof(r->targetResNote),
                      "target_resolution=%s: DisplaySettings.xml already %dx%d", r->targetResMode.c_str(), targetW, targetH);
        return;
    }
    std::wstring err;
    if (writeFileAtomic(xmlPath, xml, &err)) {
        std::snprintf(r->targetResNote, sizeof(r->targetResNote),
                      "target_resolution=%s: updated DisplaySettings.xml %sx%s -> %dx%d",
                      r->targetResMode.c_str(), oldW.c_str(), oldH.c_str(), targetW, targetH);
    } else {
        std::snprintf(r->targetResNote, sizeof(r->targetResNote),
                      "target_resolution=%s: failed to write DisplaySettings.xml", r->targetResMode.c_str());
    }
}

void applyEarlyRenderScale(EarlyDpiResult* r) {
    if (!r || _stricmp(r->renderScaleMode.c_str(), "game") == 0 || r->renderScaleMode.empty()) return;
    const float targetScale = renderScaleValueOf(r->renderScaleMode);
    if (!(targetScale > 0.0f)) {
        std::snprintf(r->renderScaleNote, sizeof(r->renderScaleNote),
                      "render_scale='%s' unknown; left Custom.*.fxcfg untouched", r->renderScaleMode.c_str());
        return;
    }
    const std::wstring folder = eliteGraphicsFolderEarly();
    if (folder.empty()) return;
    // Find the newest Custom.<major>.<minor>.fxcfg.
    WIN32_FIND_DATAW fd{};
    HANDLE hFind = FindFirstFileW((folder + L"\\Custom*.fxcfg").c_str(), &fd);
    if (hFind == INVALID_HANDLE_VALUE) {
        std::snprintf(r->renderScaleNote, sizeof(r->renderScaleNote),
                      "render_scale=%s%%: no Custom.*.fxcfg found", r->renderScaleMode.c_str());
        return;
    }
    std::wstring bestName;
    bool found = false;
    unsigned bestMaj = 0, bestMin = 0;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        char ascii[MAX_PATH] = {};
        for (int i = 0; i < MAX_PATH - 1 && fd.cFileName[i]; ++i)
            ascii[i] = fd.cFileName[i] < 128 ? static_cast<char>(fd.cFileName[i]) : '?';
        unsigned maj = 0, min = 0;
        if (!flatCustomFxcfgVersion(ascii, &maj, &min)) continue;
        if (!found || maj > bestMaj || (maj == bestMaj && min > bestMin)) {
            found = true; bestMaj = maj; bestMin = min; bestName = fd.cFileName;
        }
    } while (FindNextFileW(hFind, &fd));
    FindClose(hFind);
    if (bestName.empty()) {
        std::snprintf(r->renderScaleNote, sizeof(r->renderScaleNote),
                      "render_scale=%s%%: no matching Custom.<maj>.<min>.fxcfg", r->renderScaleMode.c_str());
        return;
    }
    const std::wstring cfgPath = folder + L"\\" + bestName;
    std::string xml;
    if (!readFileBytes(cfgPath, &xml) || xml.empty()) return;

    char formatted[32] = {};
    std::snprintf(formatted, sizeof(formatted), "%.6f", targetScale);
    char bestAscii[64] = {};
    for (size_t i = 0; i + 1 < sizeof(bestAscii) && i < bestName.size(); ++i)
        bestAscii[i] = bestName[i] < 128 ? static_cast<char>(bestName[i]) : '?';

    bool changed = false;
    std::string oldVal;
    if (replaceXmlTagValue(&xml, "SSAAMultiplier", formatted, &changed, &oldVal)) {
        const float oldF = static_cast<float>(std::atof(oldVal.c_str()));
        if (std::fabs(oldF - targetScale) < 0.0005f) {
            std::snprintf(r->renderScaleNote, sizeof(r->renderScaleNote),
                          "render_scale=%s%%: %s already %.6f", r->renderScaleMode.c_str(), bestAscii, oldF);
            return;
        }
    } else {
        const size_t endTag = xml.find("</GraphicsOptions>");
        if (endTag == std::string::npos) {
            std::snprintf(r->renderScaleNote, sizeof(r->renderScaleNote),
                          "render_scale=%s%%: %s missing </GraphicsOptions>", r->renderScaleMode.c_str(), bestAscii);
            return;
        }
        xml.insert(endTag, std::string("\t<SSAAMultiplier>") + formatted + "</SSAAMultiplier>\r\n");
        oldVal = "(unset)";
        changed = true;
    }
    if (!changed) return;
    std::wstring err;
    if (writeFileAtomic(cfgPath, xml, &err)) {
        std::snprintf(r->renderScaleNote, sizeof(r->renderScaleNote),
                      "render_scale=%s%%: updated %s SSAAMultiplier %s -> %s",
                      r->renderScaleMode.c_str(), bestAscii, oldVal.c_str(), formatted);
    } else {
        std::snprintf(r->renderScaleNote, sizeof(r->renderScaleNote),
                      "render_scale=%s%%: failed to write %s", r->renderScaleMode.c_str(), bestAscii);
    }
}

// Runs once, on whichever arrives first: Elite's first hooked user32 screen query, or nativeResolutionStartup() in
// initOnceCallback(). InitOnceExecuteOnce blocks any concurrent thread until the awareness call completes and passes
// the winning caller's API name via `param`, avoiding any race on firstQuery.
BOOL CALLBACK dpiOnceCallback(PINIT_ONCE, PVOID param, PVOID*) {
    const char* api = static_cast<const char*>(param);
    EarlyDpiResult r{};
    r.firstQuery = api;
    const std::wstring modDir = g_moduleDir ? std::wstring(g_moduleDir) : std::wstring();
    if (api) {
        r.profile = runtimeProfileEvaluate(modDir, executableDirectory()).active;
    } else {
        r.profile = runtimeProfileValue();
    }
    r.targetResMode = earlyFlatIniString(modDir, L"performance", L"target_resolution", L"game");
    r.renderScaleMode = earlyFlatIniString(modDir, L"performance", L"render_scale", L"game");
    if (_stricmp(r.targetResMode.c_str(), "logical") == 0) {
        r.settingOn = false;
    } else if (_stricmp(r.targetResMode.c_str(), "native") == 0 ||
               _stricmp(r.targetResMode.c_str(), "1440p") == 0 ||
               _stricmp(r.targetResMode.c_str(), "1080p") == 0) {
        r.settingOn = true;
    } else {
        r.settingOn = earlySettingOn(modDir);
    }
    const User32Dpi u = resolveUser32();
    r.before = processAwareness(u);
    r.action = nativeres::decide(r.profile == RuntimeProfile::Flat, r.settingOn, r.before);
    if (r.action == nativeres::Action::Set) {
        r.windows = gameWindows();
        r.hasSetProcess = u.setProcess != nullptr;
        if (u.setProcess) {
            r.setOk = u.setProcess(kPerMonitorAware) != FALSE;
            if (r.setOk) r.after = processAwareness(u);
            else r.setError = GetLastError();
        }
    }
    if (r.profile == RuntimeProfile::Flat) {
        applyEarlyTargetResolution(&r);
        applyEarlyRenderScale(&r);
    }
    g_dpiResult = r;
    g_dpiDone.store(true, std::memory_order_release);
    return TRUE;
}

void ensureEarlyDpi(const char* api) {
    if (g_dpiDone.load(std::memory_order_acquire)) return;
    InitOnceExecuteOnce(&g_dpiOnce, dpiOnceCallback, const_cast<char*>(api), nullptr);
}

int WINAPI hookGetSystemMetrics(int index) {
    ensureEarlyDpi("GetSystemMetrics");
    return reinterpret_cast<int(WINAPI*)(int)>(g_patchMetrics.original)(index);
}
BOOL WINAPI hookGetMonitorInfoA(HMONITOR monitor, LPMONITORINFO info) {
    ensureEarlyDpi("GetMonitorInfoA");
    return reinterpret_cast<BOOL(WINAPI*)(HMONITOR, LPMONITORINFO)>(g_patchMonitorInfo.original)(monitor, info);
}
BOOL WINAPI hookEnumDisplayMonitors(HDC dc, LPCRECT clip, MONITORENUMPROC proc, LPARAM data) {
    ensureEarlyDpi("EnumDisplayMonitors");
    return reinterpret_cast<BOOL(WINAPI*)(HDC, LPCRECT, MONITORENUMPROC, LPARAM)>(g_patchEnumMonitors.original)(
        dc, clip, proc, data);
}
BOOL WINAPI hookEnumDisplaySettingsA(LPCSTR device, DWORD mode, DEVMODEA* devMode) {
    ensureEarlyDpi("EnumDisplaySettingsA");
    return reinterpret_cast<BOOL(WINAPI*)(LPCSTR, DWORD, DEVMODEA*)>(g_patchEnumSettings.original)(device, mode, devMode);
}
BOOL WINAPI hookEnumDisplayDevicesA(LPCSTR device, DWORD index, PDISPLAY_DEVICEA out, DWORD flags) {
    ensureEarlyDpi("EnumDisplayDevicesA");
    return reinterpret_cast<BOOL(WINAPI*)(LPCSTR, DWORD, PDISPLAY_DEVICEA, DWORD)>(g_patchEnumDevices.original)(
        device, index, out, flags);
}
HWND WINAPI hookCreateWindowExW(DWORD exStyle, LPCWSTR className, LPCWSTR windowName, DWORD style, int x, int y,
                                int width, int height, HWND parent, HMENU menu, HINSTANCE instance, LPVOID param) {
    ensureEarlyDpi("CreateWindowExW");
    using Fn = HWND(WINAPI*)(DWORD, LPCWSTR, LPCWSTR, DWORD, int, int, int, int, HWND, HMENU, HINSTANCE, LPVOID);
    return reinterpret_cast<Fn>(g_patchCreateWindow.original)(exStyle, className, windowName, style, x, y, width,
                                                              height, parent, menu, instance, param);
}

// The process is the game: its main module is EliteDangerous64.exe, by the build resolver's own rule. A rig or the
// installer that loads this DLL keeps its own imports.
bool processIsGame() {
    wchar_t path[MAX_PATH] = {};
    const DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH);
    return n > 0 && n < MAX_PATH && edvr::gamesig::isGameExecutable(path);
}

std::atomic<bool> g_windowNoted{false};

}  // namespace

void nativeResolutionInstallEarly(const wchar_t* moduleDir) {
    // DllMain, under the loader lock: only the executable's own import slots, one pointer each. No config, no log, no
    // load. The count is said by nativeResolutionStartup once the log is open.
    g_moduleDir = moduleDir;
    if (!processIsGame()) return;
    struct Slot { const char* name; void* hook; IatPatch* patch; };
    const Slot slots[] = {
        {"GetSystemMetrics", reinterpret_cast<void*>(&hookGetSystemMetrics), &g_patchMetrics},
        {"GetMonitorInfoA", reinterpret_cast<void*>(&hookGetMonitorInfoA), &g_patchMonitorInfo},
        {"EnumDisplayMonitors", reinterpret_cast<void*>(&hookEnumDisplayMonitors), &g_patchEnumMonitors},
        {"EnumDisplaySettingsA", reinterpret_cast<void*>(&hookEnumDisplaySettingsA), &g_patchEnumSettings},
        {"EnumDisplayDevicesA", reinterpret_cast<void*>(&hookEnumDisplayDevicesA), &g_patchEnumDevices},
        {"CreateWindowExW", reinterpret_cast<void*>(&hookCreateWindowExW), &g_patchCreateWindow},
    };
    for (const Slot& s : slots) {
        if (iatHookInstall("user32.dll", s.name, s.hook, s.patch)) ++g_patchesApplied;
    }
}

void nativeResolutionUninstallEarly() {
    // DllMain's detach: the module is pinned only once ED-UP starts, so an unload before that would leave the slots
    // pointing at unmapped code. Each slot gets its original back only where it still holds our hook.
    IatPatch* const patches[] = {&g_patchMetrics,    &g_patchMonitorInfo, &g_patchEnumMonitors,
                                 &g_patchEnumSettings, &g_patchEnumDevices, &g_patchCreateWindow};
    for (IatPatch* p : patches) iatHookUninstall(p);
}

void nativeResolutionStartup() {
    ensureEarlyDpi(nullptr);
    const EarlyDpiResult& r = g_dpiResult;
    if (r.firstQuery) {
        Log::get().note("native resolution: checked at the game's first %s (%u of 6 screen-query imports hooked "
                        "from DllMain); full ED-UP start-up stayed deferred to its normal entry point.",
                        r.firstQuery, g_patchesApplied);
    } else {
        Log::get().note("native resolution: checked at ED-UP start-up, before any hooked screen query (%u of 6 "
                        "screen-query imports hooked from DllMain).",
                        g_patchesApplied);
    }
    // The same keys through Config, now that it is open: a change after the early read applies at the next start.
    const std::string cfgTargetRes = Config::get().getString("performance.target_resolution", "game");
    const std::string cfgRenderScale = Config::get().getString("performance.render_scale", "game");
    if (r.targetResNote[0]) Log::get().note("native resolution: %s", r.targetResNote);
    if (r.renderScaleNote[0]) Log::get().note("native resolution: %s", r.renderScaleNote);
    if (_stricmp(cfgTargetRes.c_str(), r.targetResMode.c_str()) != 0)
        Log::get().note("native resolution: performance.target_resolution now reads %s (was %s at early check); applies at next start.",
                        cfgTargetRes.c_str(), r.targetResMode.c_str());
    if (_stricmp(cfgRenderScale.c_str(), r.renderScaleMode.c_str()) != 0)
        Log::get().note("native resolution: performance.render_scale now reads %s (was %s at early check); applies at next start.",
                        cfgRenderScale.c_str(), r.renderScaleMode.c_str());
    const bool configOn = nativeres::settingOn(Config::get().getString("advanced.native_resolution", "on").c_str());
    if (_stricmp(cfgTargetRes.c_str(), "game") == 0 && configOn != r.settingOn)
        Log::get().note("native resolution: advanced.native_resolution now reads %s, but it was %s when the game first "
                        "measured the display; the change applies at the next start.", configOn ? "on" : "off",
                        r.settingOn ? "on" : "off");
    switch (r.action) {
    case nativeres::Action::Off:
        Log::get().note("native resolution: off (advanced.native_resolution = off); the game stays %s, as Wine starts it.",
                        nativeres::awarenessName(r.before));
        return;
    case nativeres::Action::NotFlat:
        Log::get().note("native resolution: not the flat profile (%s); the game stays %s, as Windows starts it.",
                        runtimeProfileNameOf(r.profile), nativeres::awarenessName(r.before));
        return;
    case nativeres::Action::AlreadyAware:
        Log::get().note("native resolution: the game is already %s (the Compatibility tab's high DPI setting, or the "
                        "game's own manifest); nothing to change.", nativeres::awarenessName(r.before));
        return;
    case nativeres::Action::Set:
        break;
    }
    if (!r.hasSetProcess) {
        Log::get().note("native resolution: on, but this Windows has no SetProcessDpiAwarenessContext (Windows 10 1703 or "
                        "later); the game stays %s.", nativeres::awarenessName(r.before));
        return;
    }
    if (!r.setOk) {
        Log::get().note("native resolution: on, but SetProcessDpiAwarenessContext failed (Win32 %lu); the game stays %s.",
                        static_cast<unsigned long>(r.setError), nativeres::awarenessName(r.before));
        return;
    }
    Log::get().note("native resolution: on: the game is now %s (was %s), so its window and back buffer take the "
                    "display's own size. The game had %u top-level window(s) (%u visible) already; a window made before "
                    "this keeps Windows' scaling (the first-frame line below says which the game window is).",
                    nativeres::awarenessName(r.after), nativeres::awarenessName(r.before), r.windows.all,
                    r.windows.visible);
}

void nativeResolutionNoteWindow(void* hwnd) {
    if (!hwnd || g_windowNoted.exchange(true, std::memory_order_acq_rel)) return;
    const User32Dpi u = resolveUser32();
    const HWND window = static_cast<HWND>(hwnd);
    const nativeres::Awareness own = (u.windowContext && u.awarenessOf)
        ? nativeres::awarenessFrom(u.awarenessOf(u.windowContext(window))) : nativeres::Awareness::Unknown;
    const UINT dpi = u.dpiForWindow ? u.dpiForWindow(window) : 0;
    Log::get().note("native resolution: the game window at the first frame is %s, %u DPI (%u%% scaling; 0 = unreadable); "
                    "the process is %s.", nativeres::awarenessName(own), dpi, dpi * 100u / 96u,
                    nativeres::awarenessName(processAwareness(u)));
}

}  // namespace edvr
