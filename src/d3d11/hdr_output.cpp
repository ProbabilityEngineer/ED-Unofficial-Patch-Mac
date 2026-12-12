// fix.hdr's implementation. hdr_output.h says what this replaces and why; what
// follows is how, in the order the frame meets it: configuration, the
// swapchain, the widened targets and their views, the two substituted pixel
// shaders, and the output transform at Present.
#include "hdr_output.h"
#include "metal_fx_engine.h"  // dxmtMapsHdrWithReferenceWhite, kDxmtHdrReferenceWhite
#include "exposure_fix.h"     // lookupShaderHash: the output copy's shader, named in the log

#include <windows.h>
#include <dxgi1_4.h>
#include <dxgi1_6.h>   // IDXGIOutput6::GetDesc1, the display's peak luminance

#include <algorithm>   // the probe's percentiles
#include <atomic>
#include <cmath>
#include <mutex>
#include <new>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <string.h>   // _stricmp
#include <utility>   // std::pair: the launch window search
#include <vector>

#include "menu.h"   // menuIsOpen: the calibration patterns show only while F8 is open
#include "../common/config.h"
#include "device_hook.h"   // deviceHookPanelSettings: the window size and Supersampling the game saved, for the predicted tone shape
#include "../common/iniedit.h"   // writeFileAtomic, for the learned tone-target shapes
#include "../common/log.h"
#include "hdr_output_rules.h"
#include "binding_shadow.h"
#include "ui_layer.h"   // uiLayerHudToneStep: the cockpit HUD's tone re-issue reads its own nits (advanced.hdr_hud_peak)
#include "hdr_shader_identity.h"
#include "hdr_output_shaders.h"
#include "flat_runtime.h"   // the census span around the transform
#include "../common/runtime_profile.h"
#include "flat_compute_readback.h"   // FlatComputeInternalScope: the scene-light buffer bound as ED-UP's own
#include "haze_toggle.h"            // haze::placeOf: where the commander is, for the scene-light line
#include "journal_watch.h"

namespace edvr {
namespace {

// hdr_output_rules.h writes the two predicates in plain integers so a test can
// run them without d3d11.h. These hold those integers to the real enumerators,
// so a rule and the API it decides for can never drift apart.
namespace rules = hdrrules;
static_assert(rules::kRgba16Typeless == DXGI_FORMAT_R16G16B16A16_TYPELESS &&
                  rules::kRgba16Float == DXGI_FORMAT_R16G16B16A16_FLOAT &&
                  rules::kRgba8Typeless == DXGI_FORMAT_R8G8B8A8_TYPELESS &&
                  rules::kRgba8Unorm == DXGI_FORMAT_R8G8B8A8_UNORM &&
                  rules::kRgba8UnormSrgb == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB &&
                  rules::kRgba8Uint == DXGI_FORMAT_R8G8B8A8_UINT &&
                  rules::kRgba8Snorm == DXGI_FORMAT_R8G8B8A8_SNORM &&
                  rules::kRgba8Sint == DXGI_FORMAT_R8G8B8A8_SINT &&
                  rules::kBgra8Unorm == DXGI_FORMAT_B8G8R8A8_UNORM &&
                  rules::kBgrx8Unorm == DXGI_FORMAT_B8G8R8X8_UNORM &&
                  rules::kBgra8Typeless == DXGI_FORMAT_B8G8R8A8_TYPELESS &&
                  rules::kBgra8UnormSrgb == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB,
              "the rules header's format codes must be the DXGI ones");
static_assert(rules::kBindShaderResource == D3D11_BIND_SHADER_RESOURCE &&
                  rules::kBindRenderTarget == D3D11_BIND_RENDER_TARGET &&
                  rules::kBindUnorderedAccess == D3D11_BIND_UNORDERED_ACCESS &&
                  rules::kMiscShared == D3D11_RESOURCE_MISC_SHARED &&
                  rules::kMiscSharedKeyedMutex == D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX &&
                  rules::kMiscSharedNtHandle == D3D11_RESOURCE_MISC_SHARED_NTHANDLE &&
                  rules::kUsageStaging == D3D11_USAGE_STAGING,
              "the rules header's bind, misc and usage bits must be the D3D11 ones");

rules::TextureAsk askOf(const D3D11_TEXTURE2D_DESC& desc) {
    rules::TextureAsk ask;
    ask.format = desc.Format;
    ask.bindFlags = desc.BindFlags;
    ask.miscFlags = desc.MiscFlags;
    ask.usage = desc.Usage;
    ask.cpuAccessFlags = desc.CPUAccessFlags;
    ask.sampleCount = desc.SampleDesc.Count;
    ask.arraySize = desc.ArraySize;
    return ask;
}

// The presented format. Display-referred HDR has to be able to carry values
// above 1.0 all the way to the transform at Present -- the tone shader's
// ceiling is about 2.27 in encoded units -- and FP16 is the only swapchain
// format DXMT offers that can (d3d11_swapchain.cpp ConvertSwapChainFormat:
// BGRA8, BGRA8_sRGB, RGB10A2 and RGBA16F, and the first three are all UNORM).
constexpr DXGI_FORMAT kHdrFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;

// The widened form of the game's post-tone targets. TYPELESS, like the format
// it replaces, so the game's own views keep choosing the interpretation; the
// view hook maps the 8-bit ones to R16G16B16A16_FLOAT.
constexpr DXGI_FORMAT kWideTypeless = DXGI_FORMAT_R16G16B16A16_TYPELESS;
constexpr DXGI_FORMAT kWideFloat = DXGI_FORMAT_R16G16B16A16_FLOAT;

// ---- state ---------------------------------------------------------------

struct State {
    bool on = false;
    bool wantPq = true;          // advanced.hdr_encode
    // advanced.hdr_scene_nits / hdr_map_nits / hdr_ui_nits / hdr_peak_nits / hdr_map_peak_nits as read (0 = unset),
    // and what hdrrules::resolveNits made of them once the display was asked.
    float cfgScene = 0.0f, cfgMap = 0.0f, cfgUi = 0.0f, cfgPeak = 0.0f, cfgMapPeak = 0.0f;
    bool srgbDecode = true;      // advanced.hdr_gamma: srgb (default) | 2.2
    int systemMapGamma = 1;      // advanced.hdr_system_map_gamma: 0=2.2, 1=srgb (default), 2=2.0, 3=1.8
    int galaxyMapGamma = 0;      // advanced.hdr_galaxy_map_gamma: 0=2.2 (default), 1=srgb
    int systemMapMode = 0;       // advanced.hdr_system_map_mode: 0=hdr (default), 1=sdr, 2=expand
    bool huePreserve = true;     // advanced.hdr_highlights: hue (default since 2026-11-16) | channel
    bool knee = true;            // advanced.hdr_rolloff: knee (default since 2026-11-29) | renodx | display
    bool displayMap = false;
    int release = 3;             // advanced.hdr_release: 0 midgrey (RenoDX's), 1 late (60% of SDR white), 2 scene (no curve), 3 auto (the default)
    hdrrules::AutoRelease autoRel;   // release = 3: fitted to the display's headroom (applyAutoRelease); not fitted, 60% white is used
    bool uiFollowsScene = true;  // advanced.hdr_ui_nits unset or auto (2026-12-01): UI white is scene white; no F8 row    // advanced.hdr_release: midgrey (RenoDX's, default) | late (60% of SDR white)     // advanced.hdr_rolloff = display: DXMT maps the content to the display (hdrrules::displayMapPeakNits)
    int metaSent = -1;           // the HDR10 metadata's peak last given to the swapchain: -1 not yet, 0 none
    float refWhiteSent = -1.0f;
    bool calibPeakMappedNoted = false;  // the reference white last given to DXMT (swapchain private data)
    bool displayMapRefused = false;  // display asked for, but this D3D11 does not map HDR10 content (stock DXMT): knee instead
    bool grading = true;         // advanced.hdr_grading: game (default) | off
    hdrrules::WidenMode widenMode = hdrrules::WidenMode::Auto;  // advanced.hdr_widen
    unsigned long long widenMask = 0;
    hdrrules::HdrNits nits = hdrrules::resolveNits(0.0f, 0.0f, 0.0f, 0.0f);
    bool effectivePq = false;    // what the colour space actually accepted
    bool domainDirty = true;     // re-tag on the next Present (a resize clears the tag)
    bool shadersFailed = false;
    bool encodeFailed = false;

    ID3D11Device* device = nullptr;

    ID3D11PixelShader* tonePs = nullptr;
    ID3D11PixelShader* toneNoBloomPs = nullptr;
    ID3D11PixelShader* toneMapPs = nullptr;   // the System and Galaxy maps' tone (kHdrMapToneReplacementPs)
    ID3D11PixelShader* toneShopPs = nullptr;  // the shop preview's tone (HDR_TONE_FIXED_EXPOSURE)
    ID3D11PixelShader* copyPs = nullptr;

    // The transform, in place.
    ID3D11ComputeShader* encodeCs = nullptr;
    ID3D11UnorderedAccessView* backUav = nullptr;
    // advanced.hdr_calibration (2026-11-29): 0 off, 1 peak, 2 whites, 3 near black; drawn after the encode (drawCalibration).
    int calibMode = 0;
    ID3D11ComputeShader* calibCs = nullptr;
    ID3D11Buffer* calibCb = nullptr;
    bool calibFailed = false;
    bool calibNoUavNoted = false;
    // advanced.hdr_calibration = probe (2026-12-01): the centre box's samples (u1), a CPU copy read a frame or more later, and
    // what was in effect when it was taken.
    struct Probe {
        unsigned side = 0;
        ID3D11Buffer* buf = nullptr;
        ID3D11UnorderedAccessView* uav = nullptr;
        ID3D11Buffer* stage = nullptr;
        bool pending = false;
        bool failed = false;
        uint64_t lastMs = 0;
        float scene = 0.0f, sdrWhite = 0.0f, displayPeak = 0.0f, contentPeak = 0.0f;
        bool mapped = false;
        int release = 3;   // as g.release
    } probe;
    // advanced.hdr_scene_log (2026-12-02): the tone shader's brightest scene light and how many pixels pass 10, 30, 100, 300, 1000
    // and 3000 x mid grey (hdr_output_shaders.h edvrSceneMax), read once a second, logged every 30 s with the place.
    struct SceneLight {
        bool on = false, failed = false, pending = false;
        ID3D11Buffer* buf = nullptr;
        ID3D11UnorderedAccessView* uav = nullptr;
        ID3D11Buffer* stage = nullptr;
        uint64_t lastMs = 0, logMs = 0;
        uint32_t frames = 0, framesPending = 0;   // tone draws measured in the second being gathered, and in the one copied
        uint64_t pixels = 0;                      // the tone target's pixels
        float maxHot = 0.0f;                      // over the 30 s window
        double sumFrac[6] = {};                   // per second: the share of the screen above each level, summed
        float maxFrac[6] = {};
        uint32_t seconds = 0;
    } scene;

    // The transform, out of place: the fallback for a backbuffer that will not
    // take a UAV.
    ID3D11VertexShader* drawVs = nullptr;
    ID3D11PixelShader* drawPs = nullptr;
    ID3D11Texture2D* scratch = nullptr;
    ID3D11ShaderResourceView* scratchSrv = nullptr;
    ID3D11RenderTargetView* backRtv = nullptr;
    ID3D11BlendState* drawBlend = nullptr;
    ID3D11DepthStencilState* drawDepth = nullptr;
    ID3D11RasterizerState* drawRaster = nullptr;

    ID3D11Texture2D* backBuffer = nullptr;
    UINT backWidth = 0, backHeight = 0;
    // The size the in-place shader's bounds were baked for. A resize makes
    // these disagree with backWidth/backHeight and forces a recompile.
    unsigned csWidth = 0, csHeight = 0;

    unsigned widened = 0;        // textures widened in place
    unsigned inexactViews = 0;   // view formats mapped without an exact match
    unsigned passes = 0;

    // advanced.hdr_scene_nits / hdr_ui_nits = auto (2026-11-16): the white follows macOS's SDR white; hdr_peak_nits = auto
    // (2026-11-29): the peak follows the panel's potential headroom (hdrrules::applyAutoNits), of the display the window is on.
    bool autoScene = false, autoMap = true, autoUi = false, autoPeak = false, autoMapPeak = true;
    bool inMap = false;   // Status.json GuiFocus 6/7/8 (Galaxy/System/Orrery): maps use advanced.hdr_map_nits (auto = macOS SDR white)
    uint32_t mapFocus = 0;   // 6 = Galaxy Map, 7 = System Map, 8 = Orrery, 0 = none (selects per-map gamma override)
    int edrScreenNoted = 0;
    // A new EDR reading takes effect once it has held for kEdrSettleMs (2026-11-29): while macOS ramps the brightness it reports passing
    // values (the F8 peak row flashed "1400 (... in use)" as the auto white jumped and the 1.25 x floor with it).
    hdrrules::EdrReading edrPending;
    ULONGLONG edrPendingSinceMs = 0;
    uint64_t edrSettleHeld = 0;
    hdrrules::HdrNits baseNits = hdrrules::resolveNits(0.0f, 0.0f, 0.0f, 0.0f);   // resolveNits' result, before auto
    // The nits the shaders read live, at PS/CS b13 for EDVR's own draws (hdrOutputNitsBind); nits is what was last uploaded.
    ID3D11Buffer* nitsCb = nullptr;
    // The same nits with edvrRelease.w = hudPeak, bound instead of nitsCb for the cockpit HUD's own tone re-issue (advanced.hdr_hud_peak,
    // 2026-12-02; uiLayerHudToneStep). Null, or hudPeak 0: the HUD's re-issue reads nitsCb, as the scene's tone does.
    ID3D11Buffer* nitsHudCb = nullptr;
    // The same nits with edvrRelease.w = -1, bound instead of nitsCb when ps 9270C355389DA302 (MapTone) runs outside a map (e.g. the
    // spinning-ship loading screen, census 2026-12-11): runs Elite's vanilla SDR curve so the loading hologram stays orange.
    ID3D11Buffer* nitsMapSdrCb = nullptr;
    float hudPeak = 1.0f;        // advanced.hdr_hud_peak in scene whites; 0 = off (the HUD takes the scene's curve)
    hdrrules::EdrReading edr;
    bool edrEverUsable = false;
    ULONGLONG nextNitsNote = 0;
    float displayPeak = 0.0f;    // DXGI MaxLuminance at attach, for resolveNits on a live change
    uint32_t cfgGeneration = 0;  // the config generation the live settings were last read at
    float notedScene = 0.0f, notedUi = 0.0f;
    bool edrAbsentNoted = false, edrUnusableNoted = false;
};

State g;
// The live nits at b13 (hdrOutputNitsBind): the game draws that had them, by shader, since the last report. A replacement shader drawn
// without them reads the values compiled in at attach. 30 s windows, so a route that never binds (copy 0 with AA on) shows in a log.
// copyByContext: output copies the binding shadow missed but the context's own PS showed to be ours (the AA route's copy, item 28);
// copyOther: output copies whose bound PS is not EDVR's copy replacement at all, so no scene-to-UI scale can reach them.
// copyIdentity (2026-11-29): draws of EDVR's copy replacement that are not the frame's output copy. The game uses the copied shader for
// other passes too (a bloom step among them), and scaling those by scene/UI made UI white change the scene and the bloom (owner's
// flight of a1007a09: about three copy draws a frame in the concourse, one tone). They get no nits now, and unbound the copy is the
// identity (copyMacros).
// copyByTarget (2026-11-29): output copies recognised by their target, the swapchain's backbuffer, where the flat runtime did not name
// the draw (stood down, as at a window size that does not fit, or paused): without it those frames showed the scene unscaled at UI
// white between the runtime's probe frames, and the picture flashed.
struct NitsBindCounts { uint64_t hudTone = 0, tone = 0, toneNoBloom = 0, toneMap = 0, toneMapSdr = 0, toneShop = 0, copy = 0, copyByContext = 0, copyOther = 0, copyIdentity = 0, copyByTarget = 0; uint64_t sinceMs = 0; } g_nitsBinds;

// ---- macOS EDR, from DXMT's winemetal.dll ---------------------------------
// The read costs ~0.9 ms (flight 2026-11-16: DXMT builds a ColorSync profile per call), so it runs on its own thread every 50 ms
// and the render thread only loads the latest reading. A reading taken as macOS ramps the headroom up at first is still right: DXMT
// scales by the headroom of the moment too, so the white tracks it (the 1.2 at attach, a 1333-nit white, showed as 600 nits).
// The two exports (DXMT src/winemetal/winemetal.h, unchanged since ecc799fa 2025-05-27). The description is read into a larger,
// zeroed buffer so a future DXMT that grows the struct cannot write past it.
struct WmtDisplayDescription {
    float red[2], blue[2], green[2], white[2];
    float maximumEdr;            // maximumExtendedDynamicRangeColorComponentValue
    float maximumPotentialEdr;   // maximumPotentialExtendedDynamicRangeColorComponentValue
    float maximumReferenceEdr;   // maximumReferenceExtendedDynamicRangeColorComponentValue
    float spare[21];
};
using PfnWmtPrimaryDisplay = uint32_t(__cdecl*)();
using PfnWmtDisplayDescription = void(__cdecl*)(uint32_t, WmtDisplayDescription*);

// The game's window (the swapchain's OutputWindow, taken at the first Present), for the EDR reader's choice of display.
std::atomic<HWND> g_gameWindow{nullptr};
// Which macOS display the last reading was of: 0 not yet, 1 the primary (CGMainDisplayID), 2 the secondary (winemetal's first online
// display that is not the main one or a mirror), 3 the primary because the secondary was asked for and there is none.
std::atomic<int> g_edrScreen{0};

// false when this is not DXMT (Windows, or a DXMT without the exports). Called from the EDR thread, and once at attach before it.
// The display (2026-11-29): the one the game's window is on. Wine's primary monitor is macOS's main display, so a window on a
// monitor that is not the primary reads winemetal's secondary display; with three or more displays that is the first one that is
// not the main one, which may not be the window's (said once in the log). Before the first Present, the primary.
bool readEdr(hdrrules::EdrReading* out) {
    static PfnWmtPrimaryDisplay primary = nullptr;
    static PfnWmtPrimaryDisplay secondary = nullptr;
    static PfnWmtDisplayDescription describe = nullptr;
    static bool looked = false;
    if (!looked) {
        looked = true;
        if (HMODULE wm = GetModuleHandleW(L"winemetal.dll")) {
            primary = reinterpret_cast<PfnWmtPrimaryDisplay>(GetProcAddress(wm, "WMTGetPrimaryDisplayId"));
            secondary = reinterpret_cast<PfnWmtPrimaryDisplay>(GetProcAddress(wm, "WMTGetSecondaryDisplayId"));
            describe = reinterpret_cast<PfnWmtDisplayDescription>(GetProcAddress(wm, "WMTGetDisplayDescription"));
        }
    }
    if (!primary || !describe) return false;
    bool onPrimary = true;
    if (HWND w = g_gameWindow.load(std::memory_order_acquire)) {
        MONITORINFO mi = {};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(MonitorFromWindow(w, MONITOR_DEFAULTTONEAREST), &mi)) onPrimary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
    }
    uint32_t id = 0;
    int screen = 1;
    if (!onPrimary && secondary) {
        id = secondary();
        screen = id != 0 ? 2 : 3;
    }
    if (id == 0) id = primary();
    g_edrScreen.store(screen, std::memory_order_relaxed);
    WmtDisplayDescription d = {};
    describe(id, &d);
    out->current = d.maximumEdr;
    out->potential = d.maximumPotentialEdr;
    out->reference = d.maximumReferenceEdr;
    return true;
}

std::atomic<float> g_edrCurrent{0.0f}, g_edrPotential{0.0f}, g_edrReference{0.0f};
std::atomic<int> g_edrState{0};   // 0 not started, 1 reading, 2 no DXMT
std::atomic<bool> g_edrStop{false};

// Detached: the graphics module stays mapped for the life of the process (it is pinned), and a join from shutdown could run under
// the loader lock. g_edrStop ends it.
DWORD WINAPI edrThread(void*) {
    double totalUs = 0.0;
    unsigned count = 0;
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    while (!g_edrStop.load(std::memory_order_relaxed)) {
        hdrrules::EdrReading r;
        LARGE_INTEGER t0, t1;
        QueryPerformanceCounter(&t0);
        if (!readEdr(&r)) { g_edrState.store(2, std::memory_order_relaxed); return 0; }
        QueryPerformanceCounter(&t1);
        g_edrCurrent.store(r.current, std::memory_order_relaxed);
        g_edrPotential.store(r.potential, std::memory_order_relaxed);
        g_edrReference.store(r.reference, std::memory_order_relaxed);
        g_edrState.store(1, std::memory_order_release);
        totalUs += 1e6 * double(t1.QuadPart - t0.QuadPart) / double(f.QuadPart);
        if (++count == 200)
            Log::get().note("hdr: auto white: the EDR read costs %.1f us on average, on its own thread every 50 ms", totalUs / count);
        Sleep(50);
    }
    return 0;
}

void startEdrThread() {
    static bool started = false;
    if (started) return;
    started = true;
    if (HANDLE h = CreateThread(nullptr, 0, edrThread, nullptr, 0, nullptr)) CloseHandle(h);
    else Log::get().note("hdr: auto white: the EDR reader thread would not start; the defaults hold");
}

// ---- widened-texture accounting ------------------------------------------
// Updated from whichever thread creates or destroys a texture, so atomics.
std::atomic<uint64_t> g_wideMade{0}, g_wideAlive{0}, g_wideAliveBytes{0}, g_wideMadeBytes{0};
uint64_t g_wideNextReportMs = 0;
uint64_t g_wideReportedMade = 0, g_wideReportedAliveBytes = 0;   // what the last line said
constexpr uint64_t kWideReportEveryMs = 60000;

// {5B1E9C2A-7D43-4E8B-9F0A-3C6D2E8B71A4}
const GUID kWideTrackerGuid = {0x5b1e9c2a, 0x7d43, 0x4e8b,
                               {0x9f, 0x0a, 0x3c, 0x6d, 0x2e, 0x8b, 0x71, 0xa4}};

// Held only by the texture's private data. Its last Release is the texture's
// destruction.
class WideTracker final : public IUnknown {
public:
    explicit WideTracker(uint64_t bytes) : bytes_(bytes) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override {
        if (!out) return E_POINTER;
        if (riid == __uuidof(IUnknown)) { *out = this; AddRef(); return S_OK; }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG left = --refs_;
        if (left == 0) {
            g_wideAlive.fetch_sub(1, std::memory_order_relaxed);
            g_wideAliveBytes.fetch_sub(bytes_, std::memory_order_relaxed);
            delete this;
        }
        return left;
    }
private:
    std::atomic<ULONG> refs_{1};
    uint64_t bytes_;
};

// Guards the learned tone-target shapes below: creates may come from any
// thread, the tone draw from the owner context's.
std::mutex g_wideMutex;

uint64_t wideBytes(const D3D11_TEXTURE2D_DESC& d) {
    uint64_t total = 0;
    const unsigned mips = d.MipLevels ? d.MipLevels : 1;
    for (unsigned m = 0; m < mips; ++m) {
        const uint64_t w = (d.Width >> m) ? (d.Width >> m) : 1;
        const uint64_t h = (d.Height >> m) ? (d.Height >> m) : 1;
        total += w * h * 8ull;
    }
    return total * (d.ArraySize ? d.ArraySize : 1) * (d.SampleDesc.Count ? d.SampleDesc.Count : 1);
}

void reportWideTextures() {
    const uint64_t now = GetTickCount64();
    if (now < g_wideNextReportMs) return;
    g_wideNextReportMs = now + kWideReportEveryMs;
    const uint64_t made = g_wideMade.load(std::memory_order_relaxed);
    const uint64_t alive = g_wideAlive.load(std::memory_order_relaxed);
    const uint64_t aliveBytes = g_wideAliveBytes.load(std::memory_order_relaxed);
    // Only when something changed: a steady session logs this once, after its
    // targets are made, and a creation churn shows as a line a minute.
    if (made == g_wideReportedMade && aliveBytes == g_wideReportedAliveBytes) return;
    g_wideReportedMade = made;
    g_wideReportedAliveBytes = aliveBytes;
    const double mb = 1048576.0;
    Log::get().note("hdr: widened textures: %llu made this session (%.0f MB as FP16), %llu alive "
                    "(%.0f MB as FP16, %.0f MB more than 8-bit would take). Logged when these "
                    "change, at most every %u s.",
                    static_cast<unsigned long long>(made),
                    g_wideMadeBytes.load(std::memory_order_relaxed) / mb,
                    static_cast<unsigned long long>(alive),
                    aliveBytes / mb, aliveBytes / 2 / mb,
                    static_cast<unsigned>(kWideReportEveryMs / 1000));
}

// ---- the learned tone-target shapes -------------------------------------
// Guarded by g_wideMutex.
hdrrules::TextureShape g_toneShapes[hdrrules::kMaxToneShapes];
unsigned g_toneShapeCount = 0;
bool g_toneLearning = true;          // widen every candidate until the tone target is known
std::wstring g_toneShapePath;
const void* g_lastToneRtv = nullptr;
// A resize's learning (startResizeLearning: the window-size hook, or the game's Supersampling setter). While it is on, every tone
// draw is examined, even into the same target, and the learning ends only at a wide draw into a target of a new shape, or, if
// none comes within kResizeHoldMs, at the next wide draw. Without the hold the game's last draws into its old target ended it
// before the re-create (edvr_gfx_20261201_024841 03:05:08: the old 2304x1296 target after "2304x1296 -> 2560x1440"). Without
// the re-examination a resize that keeps the size (a frame added or removed, edvr_gfx_20261201_023520 02:41:46) never ended it.
// g_resizeLearning is atomic for noteToneDraw's lock-free look; the shape and the time are guarded by g_wideMutex.
std::atomic<bool> g_resizeLearning{false};
hdrrules::TextureShape g_resizeOldShape{};
ULONGLONG g_resizeStartMs = 0;
// 3 s: a Supersampling change re-created the tone target 1.39 s after the setter (edvr_gfx_20261201_060843 06:14:48.770 ->
// 06:14:50.156, 1088x612), after a 1 s hold had ended on the old target, so the new one was made 8-bit.
constexpr ULONGLONG kResizeHoldMs = 3000;
hdrrules::TextureShape g_lastToneShape{};  // the shape of the tone shader's last target (g_wideMutex)
hdrrules::TextureShape g_predictedTone{};  // window x Supersampling as the game saved them, at startup (predictToneShape); width 0: none (g_wideMutex)

hdrrules::TextureShape shapeOf(const D3D11_TEXTURE2D_DESC& d) {
    return hdrrules::TextureShape{d.Width, d.Height, d.BindFlags, d.MipLevels, d.MiscFlags,
                                  d.SampleDesc.Count, d.ArraySize};
}

// Next to the settings file: edup_hdr_tone_targets.txt. Read from the name it had before the ED-UP rename,
// edvr_hdr_tone_targets.txt, while the new one does not exist yet, so an update does not relearn; always written
// under the new name.
std::wstring toneShapeDir() {
    std::wstring path = Config::get().path();
    const size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? std::wstring() : path.substr(0, slash + 1);
}

void loadToneShapes() {
    const std::wstring dir = toneShapeDir();
    g_toneShapePath = dir + L"edup_hdr_tone_targets.txt";
    g_toneShapeCount = 0;
    FILE* f = _wfopen(g_toneShapePath.c_str(), L"rb");
    if (!f) f = _wfopen((dir + L"edvr_hdr_tone_targets.txt").c_str(), L"rb");
    if (f) {
        char line[256];
        while (std::fgets(line, sizeof line, f) && g_toneShapeCount < hdrrules::kMaxToneShapes) {
            hdrrules::TextureShape shape;
            if (hdrrules::parseShapeLine(line, &shape)) g_toneShapes[g_toneShapeCount++] = shape;
        }
        std::fclose(f);
    }
    g_toneLearning = g_toneShapeCount == 0;
}

// Caller holds g_wideMutex.
bool saveToneShapes() {
    std::string text = "# fix.hdr: the shapes of the texture Elite's tone shader draws into, most recent\n"
                       "# first (width height bind mips misc samples array). Written by ED-UP; only these\n"
                       "# are created 16-bit float. Delete the file to relearn on the next launch.\n";
    char buf[128];
    for (unsigned i = 0; i < g_toneShapeCount; ++i) {
        const auto& t = g_toneShapes[i];
        std::snprintf(buf, sizeof buf, "tone %u %u %u %u %u %u %u\n", t.width, t.height,
                      t.bindFlags, t.mipLevels, t.miscFlags, t.sampleCount, t.arraySize);
        text += buf;
    }
    std::wstring error;
    return writeFileAtomic(g_toneShapePath, text, &error);
}

constexpr unsigned kInexactViewNotes = 8;
constexpr unsigned kPassNotes = 4;
constexpr UINT kNitsSlot = 13;   // edvrHdrNits : register(b13) in hdr_output_shaders.h

// ---- shader compilation --------------------------------------------------

using PfnD3DCompile = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*,
                                       void*, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**,
                                       ID3DBlob**);

PfnD3DCompile compiler() {
    static PfnD3DCompile fn = nullptr;
    static bool tried = false;
    if (!tried) {
        tried = true;
        // The one beside the game, the way EDHDR loaded it, and never freed:
        // the shaders it compiles outlive the module handle's usefulness.
        HMODULE module = LoadLibraryA("d3dcompiler_47.dll");
        if (module) fn = reinterpret_cast<PfnD3DCompile>(
                reinterpret_cast<void*>(GetProcAddress(module, "D3DCompile")));
        if (!fn) Log::get().note("hdr: d3dcompiler_47.dll has no D3DCompile; HDR stands down");
    }
    return fn;
}

// Compile an HDR shader, entry point "m" (EDHDR's convention).
// Returns a blob the caller releases, or null with the
// compiler's own message in the log.
ID3DBlob* compileHlsl(const char* source, const char* name, const char* profile,
                      const char* entry, const D3D_SHADER_MACRO* macros) {
    PfnD3DCompile compile = compiler();
    if (!compile) return nullptr;
    ID3DBlob* blob = nullptr;
    ID3DBlob* errors = nullptr;
    const HRESULT hr = compile(source, std::strlen(source), name, macros, nullptr, entry,
                               profile, 0, 0, &blob, &errors);
    if (FAILED(hr) || !blob) {
        char message[400] = {};
        if (errors && errors->GetBufferPointer())
            std::snprintf(message, sizeof message, "%.390s",
                          static_cast<const char*>(errors->GetBufferPointer()));
        Log::get().note("hdr: %s (%s, entry \"%s\") would not compile, 0x%08lX: %s", name,
                        profile, entry, static_cast<unsigned long>(hr), message);
        if (errors) errors->Release();
        if (blob) blob->Release();
        return nullptr;
    }
    if (errors) errors->Release();
    return blob;
}

// The output transform as a compute shader over the backbuffer itself. The
// transform is EDHDR's pixel shader text with its input adapter swapped, the
// way EDHDR's own in-place build did it (output_uav_source.h), so there is no
// second copy of the gamma, gamut and PQ equations to keep in step.
//
// The bounds are baked in as macros, which is EDHDR's form and not a choice.
// The obvious alternative -- ask the image its own size with
// RWTexture2D::GetDimensions, so a resize needs no recompile -- is what the
// first cut did, and the 2026-11-01 flight refused it:
//
//   outdecode_cs:50:16: Method 'GetDimensions' is not defined on type
//   'RWTexture2D<float4>'
//
// That is not Microsoft's compiler talking. The d3dcompiler_47 this runs
// against is Wine's, and its HLSL front end does not implement the
// resource-info methods on a UAV type. The compile failed, the in-place path
// stood down, and the output stage ran at twice the bandwidth as a copy and a
// fullscreen draw -- a correct picture, which is why only the log showed it.
// Baked bounds compile everywhere; a resize rebuilds the shader instead
// (prepareDomain), which costs one compile at a resize and nothing in a frame.
bool encodeComputeSource(std::string& out) {
    const char* signature = "float4 m(float4 pos : SV_Position) : SV_Target {";
    const char* load = "float4 c = t0.Load(int3(int2(pos.xy), 0));";
    out = kHdrOutDecodePs;
    const auto sig = out.find(signature);
    const auto read = out.find(load);
    if (sig == std::string::npos || read == std::string::npos || read < sig ||
        out.find(signature, sig + 1) != std::string::npos ||
        out.find(load, read + 1) != std::string::npos) {
        Log::get().note("hdr: the output transform's text is not the shape the compute "
                        "wrapper edits; in-place encode stands down");
        return false;
    }
    out.erase(read, std::strlen(load));
    out.replace(sig, std::strlen(signature), "float4 edvrHdrEncode(float4 c) {");
    out +=
        "\n"
        "RWTexture2D<float4> edvrHdrImage : register(u0);\n"
        "[numthreads(8, 8, 1)]\n"
        "void edvrHdrCompute(uint3 id : SV_DispatchThreadID) {\n"
        "    if (id.x >= EDVR_HDR_OUTPUT_WIDTH || id.y >= EDVR_HDR_OUTPUT_HEIGHT) return;\n"
        "    edvrHdrImage[id.xy] = edvrHdrEncode(edvrHdrImage[id.xy]);\n"
        "}\n";
    return true;
}

void releaseEncodeTargets() {
    if (g.backUav) { g.backUav->Release(); g.backUav = nullptr; }
    if (g.scratchSrv) { g.scratchSrv->Release(); g.scratchSrv = nullptr; }
    if (g.scratch) { g.scratch->Release(); g.scratch = nullptr; }
    if (g.backRtv) { g.backRtv->Release(); g.backRtv = nullptr; }
}

void releaseBackBuffer() {
    releaseEncodeTargets();
    if (g.backBuffer) { g.backBuffer->Release(); g.backBuffer = nullptr; }
    g.backWidth = g.backHeight = 0;
    g.csWidth = g.csHeight = 0;
}

// The nits as HLSL macro text. The caller keeps the returned value alive for
// as long as its D3D_SHADER_MACRO array points into it.
// Since 2026-11-16 each is the live value from b13 (edvrHdrNits, EDVR_LIVE_NITS) with the value at compile time as the fallback
// for a draw EDVR did not bind it for.
struct NitsMacros {
    char scene[64], ui[64], peak[64], linearGain[80];
};
NitsMacros nitsMacros() {
    NitsMacros m;
    std::snprintf(m.scene, sizeof m.scene, "(edvrNits.x > 0.0 ? edvrNits.x : %.9g)", g.nits.scene);
    std::snprintf(m.ui, sizeof m.ui, "(edvrNits.y > 0.0 ? edvrNits.y : %.9g)", g.nits.ui);
    std::snprintf(m.peak, sizeof m.peak, "(edvrNits.z > 0.0 ? edvrNits.z : %.9g)", g.nits.peak);
    // Linear scRGB: 1.0 is 80 nits, so UI white lands at ui/80.
    std::snprintf(m.linearGain, sizeof m.linearGain, "((edvrNits.y > 0.0 ? edvrNits.y : %.9g) / 80.0)", g.nits.ui);
    return m;
}

int activeGammaMode() {
    if (g.mapFocus == 6u) return g.galaxyMapGamma;
    if (g.mapFocus == 7u || g.mapFocus == 8u) return g.systemMapGamma;
    return g.srgbDecode ? 1 : 0;
}

const char* gammaModeName(int mode) {
    switch (mode) {
        case 1: return "srgb";
        case 2: return "2.0";
        case 3: return "1.8";
        case 4: return "2.4";
        default: return "2.2";
    }
}

// edvrNits.w: 1 + 2 x hue-preserving highlights + 4 x the game's grading + 8 x the knee roll-off + 16 x the late release + 32 x scene
// light, no curve + 64 x scene light log + 128 x auto fitted + 256 x highlight roll-off mode (bits 8..10: 0 off, 1 agx, 2 pbr,
// 3 aces2, 4 luma) + 2048 x gamma mode (bits 11..13: 0=2.2, 1=sRGB, 2=2.0, 3=1.8, 4=2.4) + 16384 x system map highlight expand (bit 14)
// (hdr_output_shaders.h; 0 would mean "as compiled").
float liveFlags() {
    const bool autoFitted = g.release == 3 && g.autoRel.fitted;
    const bool sysMapExpand = (g.mapFocus == 7u || g.mapFocus == 8u) && g.systemMapMode == 2;
    return 1.0f + (g.huePreserve ? 2.0f : 0.0f) + (g.grading ? 4.0f : 0.0f) + (g.knee ? 8.0f : 0.0f) +
           (g.release == 1 || (g.release == 3 && !autoFitted) ? 16.0f : 0.0f) + (g.release == 2 ? 32.0f : 0.0f) + (autoFitted ? 128.0f : 0.0f) +
           (g.scene.on && g.scene.uav ? 64.0f : 0.0f) + static_cast<float>(activeGammaMode() * 2048) + (sysMapExpand ? 16384.0f : 0.0f);
}

bool srgbDecodeOf(const Config& cfg, std::string* rawOut = nullptr) {
    const std::string v = cfg.getString("advanced.hdr_gamma", "srgb");
    if (rawOut) *rawOut = v;
    return _stricmp(v.c_str(), "2.2") != 0;
}

// (1.8 (default) | srgb | 2.2 | 2.0)
int systemMapGammaOf(const Config& cfg) {
    const std::string v = cfg.getString("advanced.hdr_system_map_gamma", "1.8");
    if (_stricmp(v.c_str(), "srgb") == 0) return 1;
    if (_stricmp(v.c_str(), "2.2") == 0) return 0;
    if (_stricmp(v.c_str(), "2.0") == 0) return 2;
    return 3;   // 1.8 (default)
}

int galaxyMapGammaOf(const Config& cfg) {
    const std::string v = cfg.getString("advanced.hdr_galaxy_map_gamma", "2.2");
    if (_stricmp(v.c_str(), "srgb") == 0) return 1;
    if (_stricmp(v.c_str(), "2.4") == 0) return 4;
    return 0;   // 2.2 (default)
}

int systemMapModeOf(const Config& cfg) {
    const std::string v = cfg.getString("advanced.hdr_system_map_mode", "hdr");
    if (_stricmp(v.c_str(), "sdr") == 0) return 1;
    if (_stricmp(v.c_str(), "expand") == 0) return 2;
    return 0;   // hdr (default)
}

const char* systemMapModeName(int mode) {
    switch (mode) {
        case 1: return "sdr";
        case 2: return "expand";
        default: return "hdr";
    }
}

// The scene-light buffer, made the first time advanced.hdr_scene_log is on. False (said once) when D3D refuses it.
bool ensureSceneLight() {
    if (g.scene.uav) return true;
    if (g.scene.failed || !g.device) return false;
    D3D11_BUFFER_DESC d = {};
    d.ByteWidth = 8 * sizeof(uint32_t);
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    // Structured, of uint: the shader's RWStructuredBuffer<uint> (hdr_output_shaders.h edvrSceneMax says why it is not raw).
    d.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    d.StructureByteStride = sizeof(uint32_t);
    D3D11_UNORDERED_ACCESS_VIEW_DESC u = {};
    u.Format = DXGI_FORMAT_UNKNOWN;
    u.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    u.Buffer.NumElements = 8;
    // The staging copy keeps the structure (CopyResource between buffers of the same size and stride).
    D3D11_BUFFER_DESC st = d;
    st.Usage = D3D11_USAGE_STAGING;
    st.BindFlags = 0;
    st.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(g.device->CreateBuffer(&d, nullptr, &g.scene.buf)) || FAILED(g.device->CreateUnorderedAccessView(g.scene.buf, &u, &g.scene.uav)) ||
        FAILED(g.device->CreateBuffer(&st, nullptr, &g.scene.stage))) {
        if (g.scene.uav) { g.scene.uav->Release(); g.scene.uav = nullptr; }
        if (g.scene.buf) { g.scene.buf->Release(); g.scene.buf = nullptr; }
        if (g.scene.stage) { g.scene.stage->Release(); g.scene.stage = nullptr; }
        g.scene.failed = true;
        Log::get().note("hdr scene light: the measuring buffer could not be made; advanced.hdr_scene_log does nothing this session");
        return false;
    }
    return true;
}

// Once a second at Present: read the second copied a second ago, copy this one and clear it; every 30 s, the line.
void sceneLightTick(ID3D11DeviceContext* context) {
    if (!context || !g.scene.uav) return;
    const uint64_t now = GetTickCount64();
    if (now - g.scene.lastMs < 1000) return;
    g.scene.lastMs = now;
    if (g.scene.pending) {
        D3D11_MAPPED_SUBRESOURCE m = {};
        if (SUCCEEDED(context->Map(g.scene.stage, 0, D3D11_MAP_READ, 0, &m))) {
            uint32_t v[8] = {};
            std::memcpy(v, m.pData, sizeof v);
            context->Unmap(g.scene.stage, 0);
            float hot = 0.0f;
            std::memcpy(&hot, &v[0], sizeof hot);
            if (hot > g.scene.maxHot) g.scene.maxHot = hot;
            const double area = double(g.scene.framesPending) * double(g.scene.pixels);
            for (int i = 0; i < 6; ++i) {
                const float frac = area > 0.0 ? float(double(v[1 + i]) / area) : 0.0f;
                g.scene.sumFrac[i] += frac;
                if (frac > g.scene.maxFrac[i]) g.scene.maxFrac[i] = frac;
            }
            ++g.scene.seconds;
        }
        g.scene.pending = false;
    }
    if (g.scene.on) {
        context->CopyResource(g.scene.stage, g.scene.buf);
        const UINT zero[4] = {0, 0, 0, 0};
        context->ClearUnorderedAccessViewUint(g.scene.uav, zero);
        g.scene.framesPending = g.scene.frames;
        g.scene.frames = 0;
        g.scene.pending = true;
    }
    if (now - g.scene.logMs < 30000 || g.scene.seconds == 0) return;
    g.scene.logMs = now;
    const JournalRawStatus raw = journalRawStatus();
    const uint32_t n = g.scene.seconds;
    Log::get().note("hdr scene light 30s: %s: brightest %.0f x mid grey (%.1f x SDR white); share of the picture above 10 / 30 / 100 / 300 / 1000 / 3000 "
                    "x mid grey, mean (most in a second): %.3f%% (%.3f) / %.3f%% (%.3f) / %.3f%% (%.3f) / %.4f%% (%.4f) / %.4f%% (%.4f) / %.4f%% (%.4f); "
                    "before any curve, as the tone pass sees it",
                    haze::placeOf(raw.active && raw.statusSamples > 0, journalStatusFlags(), journalStatusFlags2()), g.scene.maxHot,
                    g.scene.maxHot * 0.119121851f,
                    100.0 * g.scene.sumFrac[0] / n, 100.0f * g.scene.maxFrac[0], 100.0 * g.scene.sumFrac[1] / n, 100.0f * g.scene.maxFrac[1],
                    100.0 * g.scene.sumFrac[2] / n, 100.0f * g.scene.maxFrac[2], 100.0 * g.scene.sumFrac[3] / n, 100.0f * g.scene.maxFrac[3],
                    100.0 * g.scene.sumFrac[4] / n, 100.0f * g.scene.maxFrac[4], 100.0 * g.scene.sumFrac[5] / n, 100.0f * g.scene.maxFrac[5]);
    g.scene.maxHot = 0.0f;
    for (int i = 0; i < 6; ++i) g.scene.sumFrac[i] = 0.0, g.scene.maxFrac[i] = 0.0f;
    g.scene.seconds = 0;
}
bool g_sceneUavBound = false;   // the render thread's tone draw has the scene-light buffer beside its target
// advanced.hdr_ui_nits unset or auto: the UI's white is the scene's (since 2026-12-01; auto followed macOS's SDR white on its own
// before). The cockpit HUD is in the 3D scene and follows scene white anyway; the game's 2D interface and F8 then match it, as in SDR.
// A number is an ini override.
bool uiWhiteFollowsScene(const Config& cfg) {
    const std::string v = cfg.getString("advanced.hdr_ui_nits", "");
    return v.empty() || _stricmp(v.c_str(), "auto") == 0;
}
// advanced.hdr_release: late (the default since 2026-12-01, the owner's choice on the MacBook), midgrey (RenoDX's release at the
// curve's inflection) or scene (2026-12-02: no curve at all, the scene's light in proportion, anchored so mid grey is SDR's mid grey,
// the game's grading left out). Anything else reads as late.
int releaseOf(const Config& cfg) {
    const std::string v = cfg.getString("advanced.hdr_release", "auto");   // auto the default since 2026-12-02 (late before)
    return _stricmp(v.c_str(), "midgrey") == 0 ? 0 : _stricmp(v.c_str(), "scene") == 0 ? 2 : _stricmp(v.c_str(), "auto") == 0 ? 3 : 1;
}
const char* releaseName(int r) { return r == 0 ? "mid grey" : r == 2 ? "scene light (no curve)" : r == 3 ? "auto (the display's headroom)" : "60% white"; }

// advanced.hdr_release = auto (2026-12-02): the peak becomes the display's own (100 x macOS's potential EDR headroom, or DXGI's
// MaxLuminance without a reading), or advanced.hdr_peak_nits when set as a lower ceiling (clamped to [1.25 x scene, displayPeak]),
// so DXMT passes the picture through and ED-UP's PQ-space AgX roll-off fits highlights to that peak. Any other choice leaves the nits as they are.
// In maps (Galaxy/System/Orrery): Auto map white caps at ITU-R BT.2408 reference white (203 nits), and Auto map peak targets
// 2 x map white (1 stop of flare headroom) capped at the display's own peak.
constexpr float kMapAutoWhiteCapNits = 203.0f;
void applyMapWhiteAndPeak(hdrrules::HdrNits* n, const hdrrules::EdrReading& r) {
    if (!g.inMap) return;
    const float dispPeak = hdrrules::edrUsable(r) ? hdrrules::edrPeakNits(r) : g.displayPeak;
    if (g.autoMap) {
        float w = hdrrules::edrUsable(r) ? hdrrules::clampNits(hdrrules::edrSdrWhiteNits(r), hdrrules::kMinWhiteNits, hdrrules::kMaxWhiteNits)
                                         : kMapAutoWhiteCapNits;
        if (w > kMapAutoWhiteCapNits) w = kMapAutoWhiteCapNits;
        if (dispPeak > 0.0f && w * hdrrules::kMinPeakOverScene > dispPeak) w = dispPeak / hdrrules::kMinPeakOverScene;
        n->scene = hdrrules::clampNits(w, hdrrules::kMinWhiteNits, hdrrules::kMaxWhiteNits);
    }
    if (g.autoMapPeak) {
        float p = 2.0f * n->scene;
        if (dispPeak > 0.0f && p > dispPeak) p = dispPeak;
        if (p < hdrrules::peakFloorNits(n->scene)) p = hdrrules::peakFloorNits(n->scene);
        n->peak = hdrrules::clampNits(p, hdrrules::kMinPeakNits, hdrrules::kMaxPeakNits);
    }
}

void applyAutoRelease(hdrrules::HdrNits* n, const hdrrules::EdrReading& r) {
    if (g.release != 3) {
        g.autoRel = hdrrules::AutoRelease{};
        return;
    }
    const float dispPeak = hdrrules::edrUsable(r) ? 100.0f * r.potential : g.displayPeak;
    float peak = dispPeak;
    const float effCfgPeak = g.inMap ? g.cfgMapPeak : g.cfgPeak;
    if (effCfgPeak > 0.0f) {
        float capped = hdrrules::clampNits(effCfgPeak, hdrrules::kMinPeakNits, hdrrules::kMaxPeakNits);
        if (n->scene > 0.0f && capped < hdrrules::peakFloorNits(n->scene)) capped = hdrrules::peakFloorNits(n->scene);
        if (dispPeak > 0.0f && capped > dispPeak) capped = dispPeak;
        peak = capped;
    } else if (g.inMap && n->scene > 0.0f) {
        float p = 2.0f * n->scene;
        if (dispPeak > 0.0f && p > dispPeak) p = dispPeak;
        if (p < hdrrules::peakFloorNits(n->scene)) p = hdrrules::peakFloorNits(n->scene);
        peak = p;
    }
    if (peak > 0.0f) n->peak = peak;
    const hdrrules::AutoRelease prev = g.autoRel;
    g.autoRel = (peak > 0.0f && n->scene > 0.0f) ? hdrrules::autoRelease(peak / n->scene) : hdrrules::AutoRelease{};
    if (g.autoRel.fitted != prev.fitted || std::fabs(g.autoRel.yr - prev.yr) >= 0.01f) {
        if (g.autoRel.fitted && g.huePreserve) {
            // hdr_highlights = hue (the default): PQ-space autoHueRolloff + baked-in AgX highlight path-to-white.
            const float headroom = peak / n->scene;
            Log::get().note("hdr: highlights from auto (hue + AgX): headroom %.2f (peak %.0f / scene white %.0f nits): Vivid's "
                            "curve up to %.0f%% of white, then PQ-space AgX roll-off to the peak at %.0f x mid grey",
                            headroom, peak, n->scene, 100.0f * std::min(1.0f, 0.8f * headroom), hdrrules::kAutoLevelMidGreys);
        } else if (g.autoRel.fitted)
            Log::get().note("hdr: highlights from auto (channel): the display's headroom %.2f (peak %.0f / scene white %.0f nits): Elite's "
                            "curve up to %.0f%% of white, then a power %.3f per channel that reaches the peak at %.0f x mid grey",
                            peak / n->scene, peak, n->scene, 100.0f * g.autoRel.yr, g.autoRel.k, hdrrules::kAutoLevelMidGreys);
        else
            Log::get().note("hdr: highlights from auto: no usable display headroom (peak %.0f, scene white %.0f nits): 60%% white is used",
                            peak, n->scene);
    }
}

// advanced.hdr_rolloff: knee unless it says renodx.
bool rolloffKnee(const Config& cfg) { return _stricmp(cfg.getString("advanced.hdr_rolloff", "auto").c_str(), "renodx") != 0; }
// advanced.hdr_rolloff = display: the knee's curve at a content ceiling, and DXMT maps it to the display.
// auto (the default, 2026-12-01) is display where DXMT can map (sendHdrMetadata finds out at the first Present), the knee otherwise.
bool rolloffDisplay(const Config& cfg) {
    const std::string v = cfg.getString("advanced.hdr_rolloff", "auto");
    return _stricmp(v.c_str(), "display") == 0 || _stricmp(v.c_str(), "auto") == 0;
}

// advanced.hdr_hud_peak (2026-12-02): how bright the cockpit HUD's brightest parts may get, in scene whites, as a soft cap on the HUD's
// own tone re-issue that keeps their colour (hdr_output_shaders.h). off or 0: the HUD takes the scene's curve, as before. Unset: 1.0
// (the owner's look, 2026-12-04: 1.0 kept both orange and green holograms' edges; at 1.25 orange was good, green only ok). No F8 row
// since 2026-12-04. A number is held to 1..8.
float hudPeakOf(const Config& cfg) {
    const std::string v = cfg.getString("advanced.hdr_hud_peak", "1");
    if (_stricmp(v.c_str(), "off") == 0) return 0.0f;
    const float f = static_cast<float>(std::atof(v.c_str()));
    if (!(f > 0.0f)) return 0.0f;
    return f < 1.0f ? 1.0f : f > 8.0f ? 8.0f : f;
}

// Upload g.nits and the switches to the live buffers (a no-op before they exist).
void uploadNits(ID3D11DeviceContext* context) {
    if (!context) return;
    float v[8] = {g.nits.scene, g.nits.ui, g.nits.peak, liveFlags(), g.autoRel.xr, g.autoRel.yr, g.autoRel.k, 0.0f};
    if (g.nitsCb) context->UpdateSubresource(g.nitsCb, 0, nullptr, v, 0, 0);
    v[7] = g.hudPeak;
    if (g.nitsHudCb) context->UpdateSubresource(g.nitsHudCb, 0, nullptr, v, 0, 0);
    v[7] = (g.mapFocus == 7u || g.mapFocus == 8u) ? -1.0f : -2.0f;
    if (g.nitsMapSdrCb) context->UpdateSubresource(g.nitsMapSdrCb, 0, nullptr, v, 0, 0);
}

// Scene white is auto when it says so or is not set at all (2026-11-18: the unset default follows macOS's SDR white; 261, the
// RenoDX preset's diffuse white, stays only as resolveNits' fallback where auto has no EDR reading). UI white keeps 500 unset.
bool sceneNitsAuto(const Config& cfg) {
    const std::string v = cfg.getString("advanced.hdr_scene_nits", "");
    return v.empty() || _stricmp(v.c_str(), "auto") == 0;
}

bool mapNitsAuto(const Config& cfg) {
    const std::string v = cfg.getString("advanced.hdr_map_nits", "");
    return v.empty() || _stricmp(v.c_str(), "auto") == 0;
}

// advanced.hdr_peak_nits: a value in nits, or auto (the F8 row's word, 2026-11-24), unset or 0, which all ask the display. 0 means ask; auto is
// read as 0 here so getFloat never sees the word (it would log it as "not a number").
float configuredPeakNits(const Config& cfg) {
    if (_stricmp(cfg.getString("advanced.hdr_peak_nits", "").c_str(), "auto") == 0) return 0.0f;
    return cfg.getFloat("advanced.hdr_peak_nits", 0.0f);
}

float configuredMapPeakNits(const Config& cfg) {
    if (_stricmp(cfg.getString("advanced.hdr_map_peak_nits", "").c_str(), "auto") == 0) return 0.0f;
    return cfg.getFloat("advanced.hdr_map_peak_nits", 0.0f);
}

// advanced.hdr_calibration: off | peak | sdr | probe (anything else reads as off). advanced.hdr_probe = on (the HDR probe row, 2026-12-02)
// is the probe whatever hdr_calibration says.
int calibrationModeOf(const Config& cfg) {
    if (cfg.getBool("advanced.hdr_probe", false)) return 3;
    const std::string v = cfg.getString("advanced.hdr_calibration", "off");
    if (_stricmp(v.c_str(), "peak") == 0) return 1;
    if (_stricmp(v.c_str(), "sdr") == 0) return 2;
    if (_stricmp(v.c_str(), "probe") == 0) return 3;
    return 0;
}

void noteCalibration() {
    static const char* const kWhat[4] = {
        "off",
        "peak: twelve boxes at the F8 peak values, 250 to 2000 nits, each in a ring at 10000; the brightest box still told apart "
        "from its ring is the display's real peak (the box at the peak in effect is marked under its label)",
        "SDR comparison: the left half of the screen as the game would look in SDR (light relative to scene white, clipped, at "
        "macOS's SDR white), the right half HDR, each labelled",
        "probe: a box at the centre of the screen, marked at its corners and shown with the menu closed too, read every second and "
        "logged (hdr probe:) as the light in it, in HDR as shown and in SDR"};
    Log::get().note("hdr: calibration patterns %s (advanced.hdr_calibration, or advanced.hdr_probe for the probe; drawn after the output transform, right of the F8 card, "
                    "at absolute brightness whatever the whites and the peak say)", kWhat[g.calibMode]);
}

// The calibration shader and its constants, built at first use; a failure is said once and the patterns stay off.
bool ensureCalibration() {
    if (g.calibCs && g.calibCb) return true;
    if (g.calibFailed || !g.device) return false;
    g.calibFailed = true;
    ID3DBlob* cs = compileHlsl(kHdrCalibrationCs, "calibration_cs", "cs_5_0", "m", nullptr);
    if (!cs) {
        Log::get().note("hdr: calibration patterns: the shader would not compile; they stay off");
        return false;
    }
    const HRESULT hr = g.device->CreateComputeShader(cs->GetBufferPointer(), cs->GetBufferSize(), nullptr, &g.calibCs);
    cs->Release();
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = 80;   // c0..c4 (c4: the auto release)
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    if (FAILED(hr) || FAILED(g.device->CreateBuffer(&bd, nullptr, &g.calibCb))) {
        if (g.calibCs) { g.calibCs->Release(); g.calibCs = nullptr; }
        Log::get().note("hdr: calibration patterns: the compute shader or its constants could not be created; they stay off");
        return false;
    }
    g.calibFailed = false;
    return true;
}

void releaseProbe() {
    if (g.probe.uav) { g.probe.uav->Release(); g.probe.uav = nullptr; }
    if (g.probe.buf) { g.probe.buf->Release(); g.probe.buf = nullptr; }
    if (g.probe.stage) { g.probe.stage->Release(); g.probe.stage = nullptr; }
    g.probe.side = 0;
    g.probe.pending = false;
}

// The probe's box: 4% of the picture's height a side (16 to 96 pixels), its samples a float4 a pixel.
bool ensureProbe(unsigned side) {
    if (g.probe.side == side && g.probe.uav && g.probe.stage) return true;
    releaseProbe();
    if (g.probe.failed || !g.device) return false;
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = side * side * 16;
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    bd.StructureByteStride = 16;
    D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
    ud.Format = DXGI_FORMAT_UNKNOWN;
    ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    ud.Buffer.NumElements = side * side;
    D3D11_BUFFER_DESC sd = bd;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(g.device->CreateBuffer(&bd, nullptr, &g.probe.buf)) ||
        FAILED(g.device->CreateUnorderedAccessView(g.probe.buf, &ud, &g.probe.uav)) ||
        FAILED(g.device->CreateBuffer(&sd, nullptr, &g.probe.stage))) {
        releaseProbe();
        g.probe.failed = true;
        Log::get().note("hdr: probe: its buffers could not be created; nothing is logged");
        return false;
    }
    g.probe.side = side;
    return true;
}

// The probe's figures for one column of samples, in the box's own order (row by row): percentiles of the light, and the fine detail
// in the brighter half of the box, as the step in stops between each pixel and its right and lower neighbours where both are at least
// the box's median. A smooth glow steps little from pixel to pixel; grille lines step a lot. So a detail that SDR keeps and HDR loses
// shows as a larger step in SDR's column than in HDR's, whatever the glow does.
struct ProbeStats {
    float pct[8] = {};
    float stepMean = 0.0f, stepP90 = 0.0f;
    size_t pairs = 0;
};

ProbeStats probeStats(const std::vector<float>& grid, unsigned side) {
    ProbeStats st;
    const size_t n = size_t(side) * side;
    if (!n || grid.size() < n) return st;
    std::vector<float> sorted(grid.begin(), grid.begin() + n);
    std::sort(sorted.begin(), sorted.end());
    static const float kPct[8] = {0.01f, 0.10f, 0.25f, 0.50f, 0.75f, 0.90f, 0.99f, 1.0f};
    for (int i = 0; i < 8; ++i) st.pct[i] = sorted[std::min(n - 1, size_t(kPct[i] * float(n - 1) + 0.5f))];
    const float floor = std::max(st.pct[3], 0.02f);
    std::vector<float> steps;
    steps.reserve(2 * n);
    auto pair = [&](float a, float b) {
        if (a >= floor && b >= floor) steps.push_back(std::fabs(std::log2(a / b)));
    };
    for (unsigned y = 0; y < side; ++y)
        for (unsigned x = 0; x < side; ++x) {
            const float v = grid[size_t(y) * side + x];
            if (x + 1 < side) pair(v, grid[size_t(y) * side + x + 1]);
            if (y + 1 < side) pair(v, grid[size_t(y + 1) * side + x]);
        }
    st.pairs = steps.size();
    if (!steps.empty()) {
        double sum = 0.0;
        for (float s : steps) sum += s;
        st.stepMean = float(sum / double(steps.size()));
        std::sort(steps.begin(), steps.end());
        st.stepP90 = steps[std::min(steps.size() - 1, size_t(0.9f * float(steps.size() - 1) + 0.5f))];
    }
    return st;
}

std::string probeColumn(const char* name, const ProbeStats& st) {
    static const char* const kName[8] = {"p1", "p10", "p25", "p50", "p75", "p90", "p99", "max"};
    std::string out = name;
    out += ":";
    char b[96];
    for (int i = 0; i < 8; ++i) {
        std::snprintf(b, sizeof b, " %s %.3f", kName[i], st.pct[i]);
        out += b;
    }
    std::snprintf(b, sizeof b, "; spread p90/p10 %.2f stops; fine detail %.3f mean, %.3f p90 stops (%zu pairs)",
                  st.pct[1] > 1e-6f ? std::log2(st.pct[5] / st.pct[1]) : 99.0f, st.stepMean, st.stepP90, st.pairs);
    out += b;
    return out;
}

// The samples copied last, once the GPU has them, as light relative to SDR white in each of the three columns.
void logProbe(ID3D11DeviceContext* context) {
    if (!g.probe.pending || !g.probe.stage) return;
    D3D11_MAPPED_SUBRESOURCE m = {};
    const HRESULT hr = context->Map(g.probe.stage, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
    if (hr == DXGI_ERROR_WAS_STILL_DRAWING) return;
    g.probe.pending = false;
    if (FAILED(hr) || !m.pData) return;
    const auto& p = g.probe;
    const size_t n = size_t(p.side) * p.side;
    // Light relative to SDR white, as the screen has it: DXMT's EETF when it maps the display, else as ED-UP wrote it (its knee
    // already fitted it); DXMT's EDR scale then puts SDR white at macOS's SDR white, so the ratio is what the eye compares.
    const float white = p.sdrWhite > 1.0f ? p.sdrWhite : 1.0f;
    auto shown = [&](float nits) {
        return (p.mapped ? hdrrules::dxmtShownNits(nits, p.contentPeak, p.displayPeak, p.scene) : nits) / white;
    };
    std::vector<float> game(n), hdr(n), sdr(n), other(n);
    const float* f = static_cast<const float*>(m.pData);
    for (size_t i = 0; i < n; ++i) {
        game[i] = f[i * 4];
        hdr[i] = shown(f[i * 4]);
        sdr[i] = f[i * 4 + 1];
        other[i] = shown(f[i * 4 + 2]);
    }
    context->Unmap(g.probe.stage, 0);
    std::vector<float> nits = game;
    std::sort(nits.begin(), nits.end());
    Log::get().note("hdr probe: HDR on, %ux%u px at the centre; scene white %.0f, SDR white %.0f, display peak %.0f, %s, highlights from "
                    "%s; ED-UP's nits p10 %.0f p50 %.0f p90 %.0f. Brightest channel relative to SDR white, each column on its own. %s | %s | %s",
                    p.side, p.side, p.scene, p.sdrWhite, p.displayPeak,
                    p.mapped ? "DXMT maps the display" : "ED-UP's knee fits the display", releaseName(p.release),
                    nits[n / 10], nits[n / 2], nits[std::min(n - 1, n * 9 / 10)],
                    probeColumn("HDR as shown", probeStats(hdr, p.side)).c_str(),
                    probeColumn("SDR rebuilt (Elite's curve; approximate)", probeStats(sdr, p.side)).c_str(),
                    probeColumn(p.release == 1 ? "HDR from mid grey" : "HDR from 60% white", probeStats(other, p.side)).c_str());
}

// ---- the probe with HDR output off (2026-12-01) ----
// advanced.hdr_calibration = probe while fix.hdr is off: the same centre box, read from the game's own SDR backbuffer by a copy (no
// shader: the SDR backbuffer need not take a UAV), decoded with the sRGB curve as macOS shows it, and logged with the same figures,
// so HDR can be compared with real SDR rather than with SDR rebuilt from the HDR picture. The corner marks are copies of a small
// white texture.
struct SdrProbe {
    uint32_t cfgGeneration = ~0u;
    bool on = false;
    bool failed = false;
    bool noted = false;
    unsigned side = 0, thick = 0, arm = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    ID3D11Texture2D* stage = nullptr;
    ID3D11Texture2D* markH = nullptr;   // arm x thick, white
    ID3D11Texture2D* markV = nullptr;   // thick x arm, white
    bool pending = false;
    uint64_t lastMs = 0;
} g_sdrProbe;

void releaseSdrProbe() {
    SdrProbe& s = g_sdrProbe;
    if (s.stage) { s.stage->Release(); s.stage = nullptr; }
    if (s.markH) { s.markH->Release(); s.markH = nullptr; }
    if (s.markV) { s.markV->Release(); s.markV = nullptr; }
    s.side = 0;
    s.pending = false;
}

// 8-bit RGBA or BGRA, or 10-bit RGB: the formats an SDR swapchain has. All bits set is white in each.
bool sdrProbeFormat(DXGI_FORMAT f) {
    return f == DXGI_FORMAT_R8G8B8A8_UNORM || f == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || f == DXGI_FORMAT_B8G8R8A8_UNORM ||
           f == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB || f == DXGI_FORMAT_R10G10B10A2_UNORM;
}

float srgbToLinear(float v) { return v <= 0.04045f ? v / 12.92f : std::pow((v + 0.055f) / 1.055f, 2.4f); }

}  // namespace

void hdrOutputSdrProbe(IDXGISwapChain* swapChain, ID3D11DeviceContext* context) {
    SdrProbe& s = g_sdrProbe;
    const Config& cfg = Config::get();
    if (cfg.generation() != s.cfgGeneration) {
        s.cfgGeneration = cfg.generation();
        const bool on = calibrationModeOf(cfg) == 3;
        if (on != s.on) {
            s.on = on;
            Log::get().note("hdr probe: %s with HDR output off (advanced.hdr_probe, or hdr_calibration = probe)%s", on ? "on" : "off",
                            on ? ": the centre box of the game's SDR picture, logged every second" : "");
            if (!on) releaseSdrProbe();
        }
    }
    if (!s.on || s.failed || !swapChain || !context) return;
    ID3D11Texture2D* back = nullptr;
    if (FAILED(swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&back))) || !back) return;
    D3D11_TEXTURE2D_DESC bd = {};
    back->GetDesc(&bd);
    const unsigned side = std::min(96u, std::max(16u, unsigned(0.04f * bd.Height)));
    if (!sdrProbeFormat(bd.Format) || bd.SampleDesc.Count != 1 || bd.Width < side + 16 || bd.Height < side + 16) {
        if (!s.noted) {
            s.noted = true;
            Log::get().note("hdr probe: the SDR backbuffer (format %u, %ux%u, %u samples) is not one the probe reads; nothing is logged",
                            unsigned(bd.Format), bd.Width, bd.Height, bd.SampleDesc.Count);
        }
        back->Release();
        return;
    }
    if (s.side != side || s.format != bd.Format) {
        releaseSdrProbe();
        ID3D11Device* dev = nullptr;
        context->GetDevice(&dev);
        s.thick = std::max(2u, side / 24);
        s.arm = side / 4 + s.thick;
        D3D11_TEXTURE2D_DESC sd = {};
        sd.Width = sd.Height = side;
        sd.MipLevels = sd.ArraySize = 1;
        sd.Format = bd.Format;
        sd.SampleDesc.Count = 1;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        std::vector<uint32_t> ones(size_t(s.arm) * s.arm, 0xFFFFFFFFu);
        D3D11_SUBRESOURCE_DATA init = {ones.data(), s.arm * 4u, 0};
        D3D11_TEXTURE2D_DESC md = sd;
        md.Usage = D3D11_USAGE_DEFAULT;
        md.CPUAccessFlags = 0;
        md.Width = s.arm;
        md.Height = s.thick;
        D3D11_TEXTURE2D_DESC vd = md;
        vd.Width = s.thick;
        vd.Height = s.arm;
        D3D11_SUBRESOURCE_DATA initV = {ones.data(), s.thick * 4u, 0};
        const bool ok = dev && SUCCEEDED(dev->CreateTexture2D(&sd, nullptr, &s.stage)) &&
                        SUCCEEDED(dev->CreateTexture2D(&md, &init, &s.markH)) && SUCCEEDED(dev->CreateTexture2D(&vd, &initV, &s.markV));
        if (dev) dev->Release();
        if (!ok) {
            releaseSdrProbe();
            s.failed = true;
            Log::get().note("hdr probe: the SDR probe's textures could not be created; nothing is logged");
            back->Release();
            return;
        }
        s.side = side;
        s.format = bd.Format;
    }
    const unsigned x0 = (bd.Width - side) / 2, y0 = (bd.Height - side) / 2;

    // Last second's copy, once the GPU has it.
    if (s.pending) {
        D3D11_MAPPED_SUBRESOURCE m = {};
        const HRESULT hr = context->Map(s.stage, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
        if (hr != DXGI_ERROR_WAS_STILL_DRAWING) {
            s.pending = false;
            if (SUCCEEDED(hr) && m.pData) {
                std::vector<float> sdr(size_t(side) * side);
                for (unsigned y = 0; y < side; ++y) {
                    const uint32_t* row = reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(m.pData) + size_t(y) * m.RowPitch);
                    for (unsigned x = 0; x < side; ++x) {
                        const uint32_t v = row[x];
                        float c0, c1, c2;
                        if (s.format == DXGI_FORMAT_R10G10B10A2_UNORM) {
                            c0 = float(v & 1023u) / 1023.0f; c1 = float((v >> 10) & 1023u) / 1023.0f; c2 = float((v >> 20) & 1023u) / 1023.0f;
                        } else {
                            c0 = float(v & 255u) / 255.0f; c1 = float((v >> 8) & 255u) / 255.0f; c2 = float((v >> 16) & 255u) / 255.0f;
                        }
                        sdr[size_t(y) * side + x] = srgbToLinear(std::max(c0, std::max(c1, c2)));
                    }
                }
                context->Unmap(s.stage, 0);
                Log::get().note("hdr probe: HDR off, %ux%u px at the centre of the game's SDR picture (format %u, decoded with the sRGB "
                                "curve). Brightest channel relative to SDR white. %s",
                                side, side, unsigned(s.format), probeColumn("SDR measured", probeStats(sdr, side)).c_str());
            }
        }
    }
    const uint64_t now = GetTickCount64();
    if (!s.pending && now - s.lastMs >= 1000) {
        const D3D11_BOX box = {x0, y0, 0, x0 + side, y0 + side, 1};
        context->CopySubresourceRegion(s.stage, 0, 0, 0, 0, back, 0, &box);
        s.pending = true;
        s.lastMs = now;
    }
    // The corner marks, just outside the box (after the copy, and never over it).
    const unsigned t = s.thick, a = s.arm;
    const unsigned left = x0 - t, top = y0 - t, right = x0 + side, bottom = y0 + side;
    const unsigned lastX = right + t - a, lastY = bottom + t - a;
    context->CopySubresourceRegion(back, 0, left, top, 0, s.markH, 0, nullptr);
    context->CopySubresourceRegion(back, 0, lastX, top, 0, s.markH, 0, nullptr);
    context->CopySubresourceRegion(back, 0, left, bottom, 0, s.markH, 0, nullptr);
    context->CopySubresourceRegion(back, 0, lastX, bottom, 0, s.markH, 0, nullptr);
    context->CopySubresourceRegion(back, 0, left, top, 0, s.markV, 0, nullptr);
    context->CopySubresourceRegion(back, 0, right, top, 0, s.markV, 0, nullptr);
    context->CopySubresourceRegion(back, 0, left, lastY, 0, s.markV, 0, nullptr);
    context->CopySubresourceRegion(back, 0, right, lastY, 0, s.markV, 0, nullptr);
    back->Release();
}

namespace {

// The patterns, over the encoded backbuffer through the in-place path's view. Right of the F8 card (upper left, at most about a
// third of the width), so the menu stays usable while they show.
void drawCalibration(ID3D11DeviceContext* context) {
    if (!g.calibMode || !context) return;
    if (!g.backUav) {
        if (!g.calibNoUavNoted) {
            g.calibNoUavNoted = true;
            Log::get().note("hdr: calibration patterns need the in-place output path (a backbuffer view for compute), which this "
                            "session does not have; they are not drawn");
        }
        return;
    }
    const bool probe = g.calibMode == 3;
    if (!probe) releaseProbe();
    if (probe) logProbe(context);
    if (!menuIsOpen() && !probe) return;   // the patterns go with the menu; the probe is aimed with it closed
    // The peak boxes measure the display's peak by eye; with the display mapped by DXMT (advanced.hdr_rolloff = display) its EETF
    // reshapes them, and DXMT reads the peak from macOS anyway (2026-12-01). Not drawn then; F8 does not offer them.
    if (g.calibMode == 1 && g.displayMap) {
        if (!g.calibPeakMappedNoted) {
            g.calibPeakMappedNoted = true;
            Log::get().note("hdr: calibration peak boxes are not drawn while DXMT maps the display (advanced.hdr_rolloff = display)");
        }
        return;
    }
    if (!ensureCalibration()) return;
    // The patterns right of the F8 card; the SDR comparison over the whole screen (it maps the left half and labels both).
    const bool split = g.calibMode == 2;
    float x0 = split ? 0.0f : std::floor(0.56f * g.backWidth), y0 = split ? 0.0f : std::floor(0.08f * g.backHeight);
    float w = split ? float(g.backWidth) : std::floor(0.40f * g.backWidth);
    float h = split ? float(g.backHeight) : std::floor(0.84f * g.backHeight);
    // The probe: its box at the centre, the region around it wide enough for the corner marks.
    const unsigned side = std::min(96u, std::max(16u, unsigned(0.04f * g.backHeight)));
    const float thick = std::max(2.0f, std::floor(side / 24.0f)), margin = thick + 2.0f;
    if (probe) {
        if (!ensureProbe(side)) return;
        x0 = std::floor(0.5f * (g.backWidth - side)) - margin;
        y0 = std::floor(0.5f * (g.backHeight - side)) - margin;
        w = h = side + 2.0f * margin;
    }
    float sdrWhite = g.nits.scene;   // no reading: SDR white taken as scene white
    if (g_edrState.load(std::memory_order_acquire) == 1) {
        hdrrules::EdrReading r;
        r.current = g_edrCurrent.load(std::memory_order_relaxed);
        r.potential = g_edrPotential.load(std::memory_order_relaxed);
        if (hdrrules::edrUsable(r)) sdrWhite = hdrrules::edrSdrWhiteNits(r);
    }
    const float undo = !g.knee || (g.release == 3 && g.autoRel.fitted) ? 0.0f : g.huePreserve ? 1.0f : 2.0f;   // auto: no knee   // the SDR side undoes ED-UP's knee (hdr_output_shaders.h)
    const int rel = g.release == 3 && !g.autoRel.fitted ? 1 : g.release;   // auto not fitted runs as 60% white
    const float v[20] = {float(g.calibMode), g.nits.scene, g.nits.ui, sdrWhite, g.effectivePq ? 1.0f : 0.0f, g.nits.peak, undo,
                         float(rel),
                         x0, y0, w, h,
                         float(side), margin, thick, 0.0f,
                         g.autoRel.xr, g.autoRel.yr, g.autoRel.k, 0.0f};
    context->UpdateSubresource(g.calibCb, 0, nullptr, v, 0, 0);

    ID3D11RenderTargetView* oldRtv[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ID3D11DepthStencilView* oldDsv = nullptr;
    ID3D11ComputeShader* oldCs = nullptr;
    ID3D11UnorderedAccessView* oldUav[2] = {};
    ID3D11Buffer* oldCb = nullptr;
    ID3D11Predicate* oldPredicate = nullptr;
    BOOL oldPredicateValue = FALSE;
    context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, oldRtv, &oldDsv);
    context->CSGetShader(&oldCs, nullptr, nullptr);
    context->CSGetUnorderedAccessViews(0, 2, oldUav);
    context->CSGetConstantBuffers(0, 1, &oldCb);
    context->GetPredication(&oldPredicate, &oldPredicateValue);
    if (oldPredicate) context->SetPredication(nullptr, FALSE);
    context->OMSetRenderTargets(0, nullptr, nullptr);
    ID3D11UnorderedAccessView* uavs[2] = {g.backUav, probe ? g.probe.uav : nullptr};
    context->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
    context->CSSetShader(g.calibCs, nullptr, 0);
    ID3D11Buffer* cb = g.calibCb;
    context->CSSetConstantBuffers(0, 1, &cb);
    context->Dispatch((unsigned(w) + 7) / 8, (unsigned(h) + 7) / 8, 1);
    context->CSSetConstantBuffers(0, 1, &oldCb);
    context->CSSetShader(oldCs, nullptr, 0);
    context->CSSetUnorderedAccessViews(0, 2, oldUav, nullptr);
    context->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, oldRtv, oldDsv);
    if (oldPredicate) context->SetPredication(oldPredicate, oldPredicateValue);
    const uint64_t now = GetTickCount64();
    if (probe && !g.probe.pending && now - g.probe.lastMs >= 1000) {
        context->CopyResource(g.probe.stage, g.probe.buf);
        g.probe.pending = true;
        g.probe.lastMs = now;
        g.probe.scene = g.nits.scene;
        g.probe.sdrWhite = sdrWhite;
        const float potential = g_edrPotential.load(std::memory_order_relaxed);
        g.probe.displayPeak = potential > 1.0f ? 100.0f * potential : g.nits.peak;
        g.probe.contentPeak = float(g.metaSent > 0 ? g.metaSent : 0);
        g.probe.mapped = g.metaSent > 0;
        g.probe.release = g.release == 3 && !g.autoRel.fitted ? 1 : g.release;
    }
    for (auto* rtv : oldRtv) if (rtv) rtv->Release();
    if (oldDsv) oldDsv->Release();
    if (oldCs) oldCs->Release();
    for (auto* u : oldUav) if (u) u->Release();
    if (oldCb) oldCb->Release();
    if (oldPredicate) oldPredicate->Release();
}

// The live settings (2026-11-16): advanced.hdr_scene_nits, hdr_ui_nits, hdr_peak_nits, hdr_highlights and hdr_grading are read
// again whenever the config changes (the ini is re-read when its file changes), so an A/B comparison needs no restart. fix.hdr,
// hdr_encode, hdr_gamma and hdr_widen still take a restart (the swapchain, the transform's domain and the textures are settled early).
void refreshSettings(ID3D11DeviceContext* context) {
    const Config& cfg = Config::get();
    const uint32_t gen = cfg.generation();
    if (gen == g.cfgGeneration) return;
    g.cfgGeneration = gen;
    {
        const bool want = cfg.getBool("advanced.hdr_scene_log", false);
        if (want != g.scene.on) {
            g.scene.on = want && ensureSceneLight();
            g.scene.logMs = GetTickCount64();
            uploadNits(context);
            Log::get().note("hdr scene light: %s (advanced.hdr_scene_log)%s", g.scene.on ? "measured" : "not measured",
                            g.scene.on ? ": the tone pass notes its brightest light and how much of the picture is above 10 to 3000 x mid grey, "
                                         "logged every 30 s (hdr scene light 30s:)" : "");
        }
    }
    const int calib = calibrationModeOf(cfg);
    if (calib != g.calibMode) {
        g.calibMode = calib;
        noteCalibration();
        hdrrules::EdrReading probe;
        if (calib && readEdr(&probe)) startEdrThread();   // the macOS SDR white patch
    }
    const bool autoScene = sceneNitsAuto(cfg);
    const bool autoMap = mapNitsAuto(cfg);
    const bool uiFollows = uiWhiteFollowsScene(cfg);
    const bool autoUi = false;   // the UI follows scene white instead (uiFollows)
    const float scene = autoScene ? 0.0f : cfg.getFloat("advanced.hdr_scene_nits", 0.0f);
    const float mapScene = autoMap ? 0.0f : cfg.getFloat("advanced.hdr_map_nits", 0.0f);
    const float ui = uiFollows ? 0.0f : cfg.getFloat("advanced.hdr_ui_nits", 0.0f);
    const float peak = configuredPeakNits(cfg);
    const float mapPeak = configuredMapPeakNits(cfg);
    const bool hue = _stricmp(cfg.getString("advanced.hdr_highlights", "hue").c_str(), "channel") != 0;
    const bool grading = _stricmp(cfg.getString("advanced.hdr_grading", "game").c_str(), "off") != 0;
    const bool knee = rolloffKnee(cfg);
    const bool displayMap = rolloffDisplay(cfg) && !g.displayMapRefused;
    const int release = releaseOf(cfg);
    const bool srgbDecode = srgbDecodeOf(cfg);
    const int systemMapGamma = systemMapGammaOf(cfg);
    const int galaxyMapGamma = galaxyMapGammaOf(cfg);
    const int systemMapMode = systemMapModeOf(cfg);
    const float hudPeak = hudPeakOf(cfg);
    if (hudPeak != g.hudPeak) {
        g.hudPeak = hudPeak;
        uploadNits(context);
        if (hudPeak > 0.0f)
            Log::get().note("hdr: settings changed (live): cockpit HUD held below %.2f x scene white, keeping its colour", hudPeak);
        else
            Log::get().note("hdr: settings changed (live): cockpit HUD on the scene's curve (advanced.hdr_hud_peak off)");
    }
    if (autoScene == g.autoScene && autoMap == g.autoMap && autoUi == g.autoUi && scene == g.cfgScene && mapScene == g.cfgMap &&
        ui == g.cfgUi && peak == g.cfgPeak && mapPeak == g.cfgMapPeak && hue == g.huePreserve && grading == g.grading &&
        knee == g.knee && displayMap == g.displayMap && release == g.release && uiFollows == g.uiFollowsScene &&
        srgbDecode == g.srgbDecode && systemMapGamma == g.systemMapGamma && galaxyMapGamma == g.galaxyMapGamma &&
        systemMapMode == g.systemMapMode)
        return;
    g.release = release;
    g.srgbDecode = srgbDecode;
    g.systemMapGamma = systemMapGamma;
    g.galaxyMapGamma = galaxyMapGamma;
    g.systemMapMode = systemMapMode;
    g.uiFollowsScene = uiFollows;
    g.displayMap = displayMap;
    g.autoPeak = peak <= 0.0f;
    g.autoMapPeak = mapPeak <= 0.0f;
    g.autoScene = autoScene;
    g.autoMap = autoMap;
    g.autoUi = autoUi;
    g.cfgScene = scene;
    g.cfgMap = mapScene;
    g.cfgUi = ui;
    g.cfgPeak = peak;
    g.cfgMapPeak = mapPeak;
    g.huePreserve = hue;
    g.grading = grading;
    g.knee = knee;
    const bool effAutoScene = g.inMap ? g.autoMap : g.autoScene;
    const float effCfgScene = g.inMap ? g.cfgMap : g.cfgScene;
    const bool effAutoPeak = g.inMap ? g.autoMapPeak : g.autoPeak;
    const float effCfgPeak = g.inMap ? g.cfgMapPeak : g.cfgPeak;
    g.baseNits = hdrrules::resolveNits(effCfgScene, ui, effCfgPeak, g.displayPeak);
    g.nits = hdrrules::applyAutoNits(g.baseNits, effAutoScene, g.autoUi, effAutoPeak, g.edr);
    applyMapWhiteAndPeak(&g.nits, g.edr);
    if (displayMap) g.nits.peak = hdrrules::displayMapPeakNits(effCfgPeak, g.nits.scene);
    applyAutoRelease(&g.nits, g.edr);
    if (uiFollows) g.nits.ui = g.nits.scene;
    if (autoScene || autoMap || autoUi || g.autoPeak || g.autoMapPeak) {
        hdrrules::EdrReading probe;
        if (readEdr(&probe)) startEdrThread();
    }
    g.notedScene = g.nits.scene;
    g.notedUi = g.nits.ui;
    uploadNits(context);
    Log::get().note("hdr: settings changed (live): scene white %.1f%s, UI white %.1f%s, peak %.0f nits; highlights rolled off %s, %s; "
                    "transfer %s; system map %s; the game's display grading %s",
                    g.nits.scene, autoScene ? " (auto)" : "", g.nits.ui, autoUi ? " (auto)" : "", g.nits.peak,
                    displayMap ? "from a knee at 75% of the content peak; DXMT maps the content to the display (HDR10 metadata)"
                    : knee   ? "from a knee at 75% of the peak"
                             : "on RenoDX's shoulder from mid grey",
                    hue ? "AgX (preserving hue)" : "per channel",
                    gammaModeName(activeGammaMode()),
                    systemMapModeName(g.systemMapMode),
                    grading ? "applied" : "off");
}

// True when a map (Galaxy 6, System 7, Orrery 8) is open this frame — uses flatRuntimeMapOpen() in flat (which covers both
// Status.json GuiFocus and the on-foot map canvas fallback, since journalWatchActive() is VR-only and returns false in flat).
uint32_t mapGuiFocus() {
    if (runtimeFlatProfile()) return flatRuntimeMapFocus();
    uint32_t guiFocus = 0;
    return (journalGuiFocus(&guiFocus) && (guiFocus == 6u || guiFocus == 7u || guiFocus == 8u)) ? guiFocus : 0u;
}
bool isMapGuiFocus() { return mapGuiFocus() != 0u; }

// The auto whites, from the EDR thread's latest reading, checked every frame. Logs a change of 1% or more, at most every 2 s, and says once
// why auto cannot follow (no DXMT, no usable reading yet).
void refreshAutoWhite(ID3D11DeviceContext* context) {
    const bool effAutoScene = g.inMap ? g.autoMap : g.autoScene;
    const bool effAutoPeak = g.inMap ? g.autoMapPeak : g.autoPeak;
    const float effCfgPeak = g.inMap ? g.cfgMapPeak : g.cfgPeak;
    if (!effAutoScene && !g.autoUi && !effAutoPeak) return;
    const int state = g_edrState.load(std::memory_order_acquire);
    if (state == 0) return;
    const ULONGLONG now = GetTickCount64();
    hdrrules::EdrReading r;
    r.current = g_edrCurrent.load(std::memory_order_relaxed);
    r.potential = g_edrPotential.load(std::memory_order_relaxed);
    r.reference = g_edrReference.load(std::memory_order_relaxed);
    if (r.current == g.edr.current && r.potential == g.edr.potential && state == 1) return;
    if (state == 1) {
        constexpr ULONGLONG kEdrSettleMs = 300;
        if (r.current != g.edrPending.current || r.potential != g.edrPending.potential) {
            g.edrPending = r;
            g.edrPendingSinceMs = now;
            ++g.edrSettleHeld;
            return;
        }
        if (now - g.edrPendingSinceMs < kEdrSettleMs) return;
    }
    const bool read = state == 1;
    if (!read) {
        if (!g.edrAbsentNoted) {
            g.edrAbsentNoted = true;
            Log::get().note("hdr: auto white: DXMT's winemetal.dll (WMTGetDisplayDescription) is not here, so there is no macOS SDR "
                            "white to follow; scene white %.0f, UI white %.0f nits (the defaults)", g.nits.scene, g.nits.ui);
        }
        return;
    }
    g.edr = r;
    if (!hdrrules::edrUsable(r)) {
        if (!g.edrUnusableNoted) {
            g.edrUnusableNoted = true;
            Log::get().note("hdr: auto white: macOS EDR headroom %.3f now, %.3f potential, %.3f reference: not usable yet (1.0 while "
                            "no EDR content is shown); white held at scene %.0f, UI %.0f nits", r.current, r.potential, r.reference,
                            g.nits.scene, g.nits.ui);
        }
        return;
    }
    g.edrEverUsable = true;
    const int screen = g_edrScreen.load(std::memory_order_relaxed);
    if (screen != g.edrScreenNoted) {
        g.edrScreenNoted = screen;
        Log::get().note("hdr: auto: reading macOS's %s (the game's window is on %s)",
                        screen == 2 ? "secondary display" : "main display",
                        screen == 2 ? "a monitor that is not the primary; with three or more displays, the first that is not the main one"
                        : screen == 3 ? "a monitor that is not the primary, but winemetal names no secondary display"
                                      : "the primary monitor");
    }
    hdrrules::HdrNits next = hdrrules::applyAutoNits(g.baseNits, effAutoScene, g.autoUi, effAutoPeak, r);
    applyMapWhiteAndPeak(&next, r);
    if (g.displayMap) next.peak = hdrrules::displayMapPeakNits(effCfgPeak, next.scene);
    applyAutoRelease(&next, r);
    if (g.uiFollowsScene) next.ui = next.scene;
    if (next.scene == g.nits.scene && next.ui == g.nits.ui && next.peak == g.nits.peak) return;
    const bool peakMoved = std::fabs(next.peak - g.nits.peak) > 0.01f * g.nits.peak;
    g.nits = next;
    uploadNits(context);
    const bool big = std::fabs(next.scene - g.notedScene) > 0.01f * g.notedScene || std::fabs(next.ui - g.notedUi) > 0.01f * g.notedUi ||
                     peakMoved;
    if (big && now >= g.nextNitsNote) {
        g.nextNitsNote = now + 2000;
        g.notedScene = next.scene;
        g.notedUi = next.ui;
        Log::get().note("hdr: auto white: macOS EDR headroom %.3f now of %.3f potential (reference %.3f) -> SDR white %.1f nits; "
                        "scene white %.1f%s, UI white %.1f%s, peak %.0f nits%s",
                        r.current, r.potential, r.reference, hdrrules::edrSdrWhiteNits(r), g.nits.scene, g.autoScene ? " (auto)" : "",
                        g.nits.ui, g.autoUi ? " (auto)" : "", g.nits.peak, g.autoPeak ? " (auto: 100 x potential)" : "");
    }
}

// Maps (Galaxy/System/Orrery) use advanced.hdr_map_nits (default auto = macOS SDR white) so lowering HDR scene white to 203-300
// nits does not dim maps, while still letting the user pick a separate map brightness on F8.
void refreshMapWhite(ID3D11DeviceContext* context) {
    const uint32_t focus = mapGuiFocus();
    if (focus == g.mapFocus) return;
    const int prevGamma = activeGammaMode();
    g.mapFocus = focus;
    const bool inMap = focus != 0u;
    g.inMap = inMap;
    const bool effAutoScene = inMap ? g.autoMap : g.autoScene;
    const float effCfgScene = inMap ? g.cfgMap : g.cfgScene;
    const bool effAutoPeak = inMap ? g.autoMapPeak : g.autoPeak;
    const float effCfgPeak = inMap ? g.cfgMapPeak : g.cfgPeak;
    if ((effAutoScene || effAutoPeak) && g_edrState.load(std::memory_order_acquire) == 1) {
        hdrrules::EdrReading latest;
        latest.current = g_edrCurrent.load(std::memory_order_relaxed);
        latest.potential = g_edrPotential.load(std::memory_order_relaxed);
        latest.reference = g_edrReference.load(std::memory_order_relaxed);
        if (hdrrules::edrUsable(latest)) g.edr = latest;
    }
    g.baseNits = hdrrules::resolveNits(effCfgScene, g.cfgUi, effCfgPeak, g.displayPeak);
    hdrrules::HdrNits next = hdrrules::applyAutoNits(g.baseNits, effAutoScene, g.autoUi, effAutoPeak, g.edr);
    applyMapWhiteAndPeak(&next, g.edr);
    if (g.displayMap) next.peak = hdrrules::displayMapPeakNits(effCfgPeak, next.scene);
    applyAutoRelease(&next, g.edr);
    if (g.uiFollowsScene) next.ui = next.scene;
    const int nextGamma = activeGammaMode();
    if (nextGamma == prevGamma && next.scene == g.nits.scene && next.ui == g.nits.ui && next.peak == g.nits.peak) return;
    g.nits = next;
    uploadNits(context);
    Log::get().note("hdr: map brightness: %s -> scene white %.1f%s, UI white %.1f, peak %.0f%s nits, gamma %s",
                    focus == 6u ? "galaxy map open" : (focus == 7u || focus == 8u) ? "system map open" : "map closed",
                    g.nits.scene, effAutoScene ? " (auto)" : "", g.nits.ui, g.nits.peak, effAutoPeak ? " (auto)" : "",
                    gammaModeName(nextGamma));
}

// The display's peak luminance as DXGI reports it (DXMT: the panel's potential
// EDR headroom x 100), from the device's adapter's first output. 0 when any
// step fails; resolveNits then falls back.
// colorSpace / haveColorSpace (2026-11-16): the output's colour space, for the HDR gate. DXMT reports G2084 (PQ BT.2020) only when
// The monitor the HDR gate read at launch (the window's, Elite's saved one or the first output), for the check at the first Present.
HMONITOR g_launchMonitor = nullptr;

// The game's window at attach, if it is up: this process's largest visible top-level window with no owner. Elite makes its window
// before its device, but nothing promises it, so nullptr is an answer (the saved monitor is used then).
BOOL CALLBACK findGameWindow(HWND w, LPARAM out) {
    DWORD pid = 0;
    GetWindowThreadProcessId(w, &pid);
    if (pid != GetCurrentProcessId() || !IsWindowVisible(w) || GetWindow(w, GW_OWNER)) return TRUE;
    RECT r = {};
    if (!GetWindowRect(w, &r)) return TRUE;
    auto* best = reinterpret_cast<std::pair<HWND, LONG>*>(out);
    const LONG area = (r.right - r.left) * (r.bottom - r.top);
    if (area > best->second) *best = {w, area};
    return TRUE;
}

// Elite's saved <Monitor> (Options\Graphics\DisplaySettings.xml): the DXGI output it opens on. -1 when unknown.
int eliteSavedMonitor() {
    wchar_t appdata[MAX_PATH] = {};
    const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", appdata, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return -1;
    const std::wstring path = std::wstring(appdata) + L"\\Frontier Developments\\Elite Dangerous\\Options\\Graphics\\DisplaySettings.xml";
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return -1;
    int monitor = -1;
    const DWORD size = GetFileSize(f, nullptr);
    if (size != INVALID_FILE_SIZE && size > 0 && size <= (1u << 16)) {
        std::string text(size, '\0');
        DWORD read = 0;
        if (!ReadFile(f, &text[0], size, &read, nullptr) || !rules::displaySettingsInt(text.c_str(), read, "<Monitor>", &monitor)) monitor = -1;
    }
    CloseHandle(f);
    return monitor;
}

// The peak and colour space of the display the game shows on (2026-12-02; until then always output 0, the system's main display,
// which may be SDR while the game's is HDR, or the reverse). macOS gives a screen EDR headroom (dxgi_output.cpp: potential > 1);
// Windows reports it while its HDR switch is on.
float displayPeakNits(ID3D11Device* device, unsigned* outputIndex, DXGI_COLOR_SPACE_TYPE* colorSpace, bool* haveColorSpace) {
    *outputIndex = 0;
    *haveColorSpace = false;
    float peak = 0.0f;
    IDXGIDevice* dxgiDevice = nullptr;
    IDXGIAdapter* adapter = nullptr;
    if (FAILED(device->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgiDevice))) || FAILED(dxgiDevice->GetAdapter(&adapter))) {
        if (dxgiDevice) dxgiDevice->Release();
        return peak;
    }
    std::pair<HWND, LONG> window{nullptr, 0};
    EnumWindows(findGameWindow, reinterpret_cast<LPARAM>(&window));
    const HMONITOR windowMonitor = window.first ? MonitorFromWindow(window.first, MONITOR_DEFAULTTONEAREST) : nullptr;
    constexpr int kMaxOutputs = 8;
    HMONITOR monitors[kMaxOutputs] = {};
    int count = 0, windowOutput = -1;
    for (; count < kMaxOutputs; ++count) {
        IDXGIOutput* o = nullptr;
        if (FAILED(adapter->EnumOutputs(static_cast<UINT>(count), &o))) break;
        DXGI_OUTPUT_DESC d = {};
        if (SUCCEEDED(o->GetDesc(&d))) monitors[count] = d.Monitor;
        o->Release();
        if (windowMonitor && monitors[count] == windowMonitor) windowOutput = count;
    }
    const int saved = eliteSavedMonitor();
    rules::LaunchDisplayWhy why = rules::LaunchDisplayWhy::First;
    const int index = rules::launchDisplayOutput(windowOutput, saved, count, &why);
    *outputIndex = static_cast<unsigned>(index);
    g_launchMonitor = index < count ? monitors[index] : nullptr;
    Log::get().note("hdr: launch display: output %d of %d, %s (the game's window %s; Elite's saved monitor %d)", index, count,
                    why == rules::LaunchDisplayWhy::Window ? "the one the game's window is on"
                    : why == rules::LaunchDisplayWhy::SavedMonitor ? "Elite's saved monitor (DisplaySettings.xml <Monitor>)"
                                                                   : "the first output",
                    window.first ? (windowOutput >= 0 ? "found" : "found, on no output DXGI lists") : "not up yet", saved);
    IDXGIOutput* output = nullptr;
    IDXGIOutput6* output6 = nullptr;
    if (count > 0 && SUCCEEDED(adapter->EnumOutputs(static_cast<UINT>(index), &output)) &&
        SUCCEEDED(output->QueryInterface(__uuidof(IDXGIOutput6), reinterpret_cast<void**>(&output6)))) {
        DXGI_OUTPUT_DESC1 desc = {};
        if (SUCCEEDED(output6->GetDesc1(&desc))) {
            peak = desc.MaxLuminance;
            *colorSpace = desc.ColorSpace;
            *haveColorSpace = true;
        }
    }
    if (output6) output6->Release();
    if (output) output->Release();
    adapter->Release();
    dxgiDevice->Release();
    return peak;
}

// The output transform's three shaders, for one domain. The domain is a
// compile-time branch in the HLSL (OUTDECODE_PQ), so a fall back from PQ to
// linear scRGB is a rebuild, not a flag flip -- which is why this is a
// function and not a stretch of hdrOutputAttach.
bool buildTransformShaders(bool pq) {
    if (!g.device) return false;
    releaseEncodeTargets();
    if (g.encodeCs) { g.encodeCs->Release(); g.encodeCs = nullptr; }
    g.csWidth = g.csHeight = 0;
    if (g.drawPs) { g.drawPs->Release(); g.drawPs = nullptr; }
    if (g.drawVs) { g.drawVs->Release(); g.drawVs = nullptr; }

    const NitsMacros n = nitsMacros();
    const D3D_SHADER_MACRO macros[] = {{"EDVR_LIVE_NITS", "1"},
                                       {"OUTDECODE_GAIN", n.linearGain},
                                       {"OUTDECODE_PQ", pq ? "1" : "0"},
                                       {"GRAPHICS_WHITE_NITS", n.ui},
                                       {"OUTDECODE_SRGB", g.srgbDecode ? "1" : "0"},
                                       {nullptr, nullptr}};
    ID3DBlob* ps = compileHlsl(kHdrOutDecodePs, "outdecode_ps", "ps_5_0", "m", macros);
    ID3DBlob* vs = compileHlsl(kHdrOutDecodeVs, "outdecode_vs", "vs_5_0", "m", nullptr);
    bool ok = ps && vs;
    if (ok) {
        ok = SUCCEEDED(g.device->CreatePixelShader(ps->GetBufferPointer(),
                                                   ps->GetBufferSize(), nullptr, &g.drawPs)) &&
             SUCCEEDED(g.device->CreateVertexShader(vs->GetBufferPointer(),
                                                    vs->GetBufferSize(), nullptr, &g.drawVs));
    }
    if (ps) ps->Release();
    if (vs) vs->Release();
    return ok;
}

// The in-place form, for one domain at one size. Optional: without it the
// fullscreen draw is the whole transform, which is what EDHDR had to do.
//
// It is built here and not in buildTransformShaders because its bounds are
// baked in (see encodeComputeSource), so it cannot be compiled until the
// backbuffer's size is known, and it has to be compiled again when that size
// changes. Returns true when the in-place path is available afterwards.
bool buildEncodeCompute(bool pq, unsigned width, unsigned height) {
    if (g.encodeCs && g.csWidth == width && g.csHeight == height) return true;
    if (g.encodeCs) { g.encodeCs->Release(); g.encodeCs = nullptr; }
    if (g.backUav) { g.backUav->Release(); g.backUav = nullptr; }
    g.csWidth = g.csHeight = 0;
    if (!g.device || !width || !height) return false;

    std::string source;
    if (!encodeComputeSource(source)) return false;
    char w[16], h[16];
    const NitsMacros n = nitsMacros();
    std::snprintf(w, sizeof w, "%u", width);
    std::snprintf(h, sizeof h, "%u", height);
    const D3D_SHADER_MACRO macros[] = {{"EDVR_LIVE_NITS", "1"},
                                       {"OUTDECODE_GAIN", n.linearGain},
                                       {"OUTDECODE_PQ", pq ? "1" : "0"},
                                       {"GRAPHICS_WHITE_NITS", n.ui},
                                       {"OUTDECODE_SRGB", g.srgbDecode ? "1" : "0"},
                                       {"EDVR_HDR_OUTPUT_WIDTH", w},
                                       {"EDVR_HDR_OUTPUT_HEIGHT", h},
                                       {nullptr, nullptr}};
    ID3DBlob* cs = compileHlsl(source.c_str(), "outdecode_cs", "cs_5_0", "edvrHdrCompute",
                               macros);
    if (!cs) return false;
    if (FAILED(g.device->CreateComputeShader(cs->GetBufferPointer(), cs->GetBufferSize(),
                                             nullptr, &g.encodeCs)))
        g.encodeCs = nullptr;
    cs->Release();
    if (!g.encodeCs) return false;
    g.csWidth = width;
    g.csHeight = height;
    return true;
}

// ---- the output domain ---------------------------------------------------

// Tag the swapchain. PQ code values mean nothing without
// RGB_FULL_G2084_NONE_P2020: the format alone does not establish a transfer
// function, so the tag and the shader's branch have to agree or the image is
// wrong in a way that looks like a tone bug.
HRESULT applyColorSpace(IDXGISwapChain* swapChain, bool pq, UINT* support) {
    *support = 0;
    IDXGISwapChain3* sc3 = nullptr;
    HRESULT hr = swapChain->QueryInterface(__uuidof(IDXGISwapChain3),
                                          reinterpret_cast<void**>(&sc3));
    if (FAILED(hr) || !sc3) return FAILED(hr) ? hr : E_NOINTERFACE;
    const DXGI_COLOR_SPACE_TYPE space = pq ? DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020
                                           : DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709;
    hr = sc3->CheckColorSpaceSupport(space, support);
    if (SUCCEEDED(hr) && !(*support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT))
        hr = E_FAIL;
    if (SUCCEEDED(hr)) hr = sc3->SetColorSpace1(space);
    sc3->Release();
    return hr;
}

bool ensureBackBuffer(IDXGISwapChain* swapChain) {
    if (g.backBuffer) return true;
    ID3D11Texture2D* texture = nullptr;
    // DXMT refuses GetBuffer for an RTV IID; take the texture.
    if (FAILED(swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D),
                                    reinterpret_cast<void**>(&texture))) ||
        !texture)
        return false;
    D3D11_TEXTURE2D_DESC desc = {};
    texture->GetDesc(&desc);
    if (desc.Format != kHdrFormat) {
        // Not ours: the swapchain was made before the hook, or something
        // downstream refused the format. Leave every pixel alone.
        texture->Release();
        return false;
    }
    g.backBuffer = texture;
    g.backWidth = desc.Width;
    g.backHeight = desc.Height;
    return true;
}

// The in-place path's admission test, and the UAV it needs. Fails quietly into
// the out-of-place path.
bool ensureEncodeUav() {
    if (g.backUav) return true;
    if (!g.device || !g.backBuffer || !g.encodeCs) return false;
    D3D11_TEXTURE2D_DESC desc = {};
    g.backBuffer->GetDesc(&desc);
    if (desc.Format != kHdrFormat || desc.SampleDesc.Count != 1 || desc.MipLevels > 1 ||
        desc.ArraySize != 1)
        return false;
    if (!(desc.BindFlags & D3D11_BIND_UNORDERED_ACCESS)) return false;
    // A typed FP16 UAV load and store, asked of the runtime rather than
    // assumed: the shader reads the pixel it writes.
    D3D11_FEATURE_DATA_FORMAT_SUPPORT2 support2 = {kHdrFormat, 0};
    if (FAILED(g.device->CheckFeatureSupport(D3D11_FEATURE_FORMAT_SUPPORT2, &support2,
                                             sizeof support2)))
        return false;
    const UINT wanted = D3D11_FORMAT_SUPPORT2_UAV_TYPED_LOAD |
                        D3D11_FORMAT_SUPPORT2_UAV_TYPED_STORE;
    if ((support2.OutFormatSupport2 & wanted) != wanted) return false;
    D3D11_UNORDERED_ACCESS_VIEW_DESC uavd = {};
    uavd.Format = kHdrFormat;
    uavd.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
    if (FAILED(g.device->CreateUnorderedAccessView(g.backBuffer, &uavd, &g.backUav))) {
        g.backUav = nullptr;
        return false;
    }
    return true;
}

// The out-of-place path's scratch copy, its SRV, and an RTV over the real
// backbuffer. The backbuffer cannot be sampled while it is the render target,
// which is the whole reason this path copies.
bool ensureEncodeDrawTargets() {
    if (g.scratch && g.scratchSrv && g.backRtv) return true;
    if (!g.device || !g.backBuffer || !g.drawVs || !g.drawPs) return false;
    D3D11_TEXTURE2D_DESC desc = {};
    g.backBuffer->GetDesc(&desc);
    if (desc.Format != kHdrFormat) return false;
    D3D11_TEXTURE2D_DESC scratch = desc;
    scratch.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    scratch.MiscFlags = 0;
    scratch.CPUAccessFlags = 0;
    scratch.Usage = D3D11_USAGE_DEFAULT;
    if (FAILED(g.device->CreateTexture2D(&scratch, nullptr, &g.scratch))) {
        g.scratch = nullptr;
        return false;
    }
    D3D11_SHADER_RESOURCE_VIEW_DESC srvd = {};
    srvd.Format = kHdrFormat;
    srvd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvd.Texture2D.MipLevels = 1;
    D3D11_RENDER_TARGET_VIEW_DESC rtvd = {};
    rtvd.Format = kHdrFormat;
    rtvd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    if (FAILED(g.device->CreateShaderResourceView(g.scratch, &srvd, &g.scratchSrv)) ||
        FAILED(g.device->CreateRenderTargetView(g.backBuffer, &rtvd, &g.backRtv))) {
        releaseEncodeTargets();
        return false;
    }
    return true;
}

// Compile and allocate BEFORE tagging, never after: a frame presented under a
// PQ tag without the transform applied is a bright, wrong frame, and that is
// the one failure mode worth structural care.
// The swapchain's HDR10 metadata (advanced.hdr_rolloff = display): the content's mastering peak and maximum light level are the
// tone curve's ceiling, in BT.2020 primaries and D65, so DXMT's present shader maps the content to the display (dxmt_command.metal
// fs_present_quad: BT.2408 EETF from that ceiling to the display's potential EDR x 100). Otherwise none, and DXMT passes the PQ
// through as before. Sent when it changes; DXMT rebuilds its present pipeline then.
void sendHdrMetadata(IDXGISwapChain* swapChain, ID3D11DeviceContext* context) {
    // Display maps needs our DXMT: stock DXMT drops the metadata (its SetHDRMetaData returns first), so the content would reach macOS
    // overrange and be fitted channel by channel (bright saturated colours went white, 2026-12-01). Without it the knee runs at the
    // display's peak instead (g.displayMapRefused, refreshSettings).
    const bool dxmtMaps = dxmtMapsHdrWithReferenceWhite(context);
    if (g.displayMap && !dxmtMaps && !g.displayMapRefused) {
        g.displayMapRefused = true;
        g.cfgGeneration = 0;   // refreshSettings runs again and drops the content ceiling
        Log::get().note("hdr: highlights: this D3D11 does not map HDR10 content to the display (ED Unofficial Patch for Mac's DXMT "
                        "does; stock DXMT drops the metadata), so ED-UP's knee fits them to the display's peak instead");
    }
    // Auto whites: nothing is given until macOS's reading is usable, so DXMT never keeps a white from before it (a first second
    // at 1333 nits, edvr_gfx_20261201_110454).
    if ((g.autoScene || g.autoUi) && g_edrState.load(std::memory_order_acquire) == 1 && !g.edrEverUsable) return;
    // The reference white DXMT's EETF keeps: scene white. Given whenever it changes. Not the brighter of scene and UI white (until
    // 2026-12-01): a UI white above scene white then moved the knee, and the 3D scene's highlights between the two stopped being fitted
    // (a blurred menu background brightened with UI white). A UI white above scene white is now fitted like a highlight.
    const float white = g.displayMap && dxmtMaps && g.effectivePq ? g.nits.scene : 0.0f;
    if (white != g.refWhiteSent) {
        swapChain->SetPrivateData(kDxmtHdrReferenceWhite, sizeof(white), &white);
        g.refWhiteSent = white;
    }
    const int wanted = g.displayMap && dxmtMaps && g.effectivePq ? static_cast<int>(g.nits.peak + 0.5f) : 0;
    if (wanted == g.metaSent) return;
    IDXGISwapChain4* sc4 = nullptr;
    HRESULT hr = swapChain->QueryInterface(__uuidof(IDXGISwapChain4), reinterpret_cast<void**>(&sc4));
    if (FAILED(hr) || !sc4) {
        g.metaSent = wanted;
        Log::get().note("hdr: no IDXGISwapChain4 (0x%08lX): HDR metadata cannot be given; the display mapping is not DXMT's",
                        static_cast<unsigned long>(hr));
        return;
    }
    if (wanted > 0) {
        DXGI_HDR_METADATA_HDR10 md = {};
        // BT.2020 primaries and D65, in 0.00002 units.
        md.RedPrimary[0] = 35400;   md.RedPrimary[1] = 14600;
        md.GreenPrimary[0] = 8500;  md.GreenPrimary[1] = 39850;
        md.BluePrimary[0] = 6550;   md.BluePrimary[1] = 2300;
        md.WhitePoint[0] = 15635;   md.WhitePoint[1] = 16450;
        md.MaxMasteringLuminance = static_cast<UINT>(wanted);   // nits
        md.MinMasteringLuminance = 0;                           // 0.0001-nit units
        md.MaxContentLightLevel = static_cast<UINT16>(wanted);
        md.MaxFrameAverageLightLevel = 0;
        hr = sc4->SetHDRMetaData(DXGI_HDR_METADATA_TYPE_HDR10, sizeof(md), &md);
    } else {
        hr = sc4->SetHDRMetaData(DXGI_HDR_METADATA_TYPE_NONE, 0, nullptr);
    }
    sc4->Release();
    g.metaSent = wanted;
    if (wanted > 0)
        Log::get().note("hdr: HDR10 metadata given (0x%08lX): content peak %d nits, BT.2020; DXMT maps the content to the display, "
                        "leaving everything up to %.0f nits (scene white) as it is", static_cast<unsigned long>(hr), wanted, white);
    else
        Log::get().note("hdr: HDR metadata cleared (0x%08lX): DXMT passes the PQ through", static_cast<unsigned long>(hr));
}

void prepareDomain(IDXGISwapChain* swapChain) {
    if (!g.domainDirty) return;
    if (!ensureBackBuffer(swapChain)) return;
    g.domainDirty = false;
    const bool wasPq = g.effectivePq;
    // The in-place shader's bounds are baked in, so it is compiled here -- the
    // first point where the backbuffer's size is known -- and again whenever a
    // resize changes it. A failure is not fatal: the draw path below covers it.
    if (!g.shadersFailed) buildEncodeCompute(g.wantPq, g.backWidth, g.backHeight);
    if (g.wantPq && !g.shadersFailed) {
        g.effectivePq = true;
        const bool ready = ensureEncodeUav() || ensureEncodeDrawTargets();
        UINT support = 0;
        const HRESULT hr = ready ? applyColorSpace(swapChain, true, &support) : E_FAIL;
        if (SUCCEEDED(hr)) {
            Log::get().note("hdr: output domain PQ BT.2020, UI white %.0f nits, "
                            "%ux%u format %u, in place=%d (SetColorSpace1 0x%08lX support 0x%X)",
                            g.nits.ui, g.backWidth, g.backHeight, unsigned(kHdrFormat),
                            g.backUav ? 1 : 0, static_cast<unsigned long>(hr), support);
            return;
        }
        Log::get().note("hdr: PQ is unavailable here (0x%08lX, support 0x%X); falling back "
                        "to linear scRGB", static_cast<unsigned long>(hr), support);
        g.effectivePq = false;
        g.wantPq = false;
        // The domain is a compile-time branch, so the fallback is a rebuild.
        // The tag goes on in the pass below this one, on this same Present.
        if (!buildTransformShaders(false)) {
            g.shadersFailed = true;
            Log::get().note("hdr: the linear output transform would not build either; "
                            "fix.hdr stands down");
            return;
        }
        buildEncodeCompute(false, g.backWidth, g.backHeight);
    }
    UINT support = 0;
    const HRESULT hr = applyColorSpace(swapChain, false, &support);
    if (FAILED(hr) && wasPq) {
        // Never draw linear code values under a retained PQ tag.
        g.encodeFailed = true;
        Log::get().note("hdr: the linear tag would not go back on (0x%08lX); the output "
                        "transform is off for this session", static_cast<unsigned long>(hr));
        return;
    }
    const bool ready = ensureEncodeUav() || ensureEncodeDrawTargets();
    Log::get().note("hdr: output domain linear scRGB, %ux%u format %u, in place=%d, "
                    "targets=%d (SetColorSpace1 0x%08lX support 0x%X)", g.backWidth,
                    g.backHeight, unsigned(kHdrFormat), g.backUav ? 1 : 0, ready,
                    static_cast<unsigned long>(hr), support);
}

// ---- the transform ------------------------------------------------------

// One dispatch over the backbuffer. The state this touches is the state it
// puts back: the render targets (the backbuffer is one of them, so it has to
// come off before it can be a UAV), the compute shader, compute UAV slot 0 and
// the predicate. EDHDR's version saved and cleared 64 OM UAVs, 64 compute UAVs
// and six stages of 128 SRVs because its clone chain could alias any of them.
// In place there is one aliasing resource -- the backbuffer -- and the game has
// it bound as a render target, not as a texture.
bool encodeInPlace(ID3D11DeviceContext* context) {
    if (!ensureEncodeUav()) return false;

    ID3D11RenderTargetView* oldRtv[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ID3D11DepthStencilView* oldDsv = nullptr;
    ID3D11ComputeShader* oldCs = nullptr;
    ID3D11UnorderedAccessView* oldUav = nullptr;
    ID3D11Predicate* oldPredicate = nullptr;
    BOOL oldPredicateValue = FALSE;
    context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, oldRtv, &oldDsv);
    context->CSGetShader(&oldCs, nullptr, nullptr);
    context->CSGetUnorderedAccessViews(0, 1, &oldUav);
    context->GetPredication(&oldPredicate, &oldPredicateValue);
    ID3D11Buffer* oldCb = nullptr;
    context->CSGetConstantBuffers(kNitsSlot, 1, &oldCb);

    if (oldPredicate) context->SetPredication(nullptr, FALSE);
    context->OMSetRenderTargets(0, nullptr, nullptr);
    ID3D11UnorderedAccessView* uav = g.backUav;
    context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
    context->CSSetShader(g.encodeCs, nullptr, 0);
    ID3D11Buffer* nits = g.nitsCb;
    context->CSSetConstantBuffers(kNitsSlot, 1, &nits);
    context->Dispatch((g.backWidth + 7) / 8, (g.backHeight + 7) / 8, 1);
    context->CSSetConstantBuffers(kNitsSlot, 1, &oldCb);
    if (oldCb) oldCb->Release();

    // Putting slot 0 back also takes our view off it, which has to happen
    // before the backbuffer can be a render target again.
    context->CSSetShader(oldCs, nullptr, 0);
    context->CSSetUnorderedAccessViews(0, 1, &oldUav, nullptr);
    context->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, oldRtv, oldDsv);
    if (oldPredicate) context->SetPredication(oldPredicate, oldPredicateValue);

    for (auto* rtv : oldRtv) if (rtv) rtv->Release();
    if (oldDsv) oldDsv->Release();
    if (oldCs) oldCs->Release();
    if (oldUav) oldUav->Release();
    if (oldPredicate) oldPredicate->Release();
    return true;
}

// Copy the backbuffer out, transform it back in with a fullscreen triangle.
// The path EDHDR had to use, kept for a backbuffer that will not take a UAV.
bool encodeByDraw(ID3D11DeviceContext* context) {
    if (!ensureEncodeDrawTargets()) return false;

    ID3D11RenderTargetView* oldRtv[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ID3D11DepthStencilView* oldDsv = nullptr;
    ID3D11BlendState* oldBlend = nullptr;
    FLOAT oldFactors[4] = {};
    UINT oldMask = 0;
    ID3D11DepthStencilState* oldDepth = nullptr;
    UINT oldStencilRef = 0;
    ID3D11RasterizerState* oldRaster = nullptr;
    ID3D11PixelShader* oldPs = nullptr;
    ID3D11VertexShader* oldVs = nullptr;
    ID3D11ShaderResourceView* oldPsSrv = nullptr;
    D3D11_VIEWPORT oldViewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
    UINT oldViewportCount = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    D3D11_PRIMITIVE_TOPOLOGY oldTopology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, oldRtv, &oldDsv);
    context->OMGetBlendState(&oldBlend, oldFactors, &oldMask);
    context->OMGetDepthStencilState(&oldDepth, &oldStencilRef);
    context->RSGetState(&oldRaster);
    context->RSGetViewports(&oldViewportCount, oldViewports);
    context->PSGetShader(&oldPs, nullptr, nullptr);
    context->VSGetShader(&oldVs, nullptr, nullptr);
    context->PSGetShaderResources(0, 1, &oldPsSrv);
    context->IAGetPrimitiveTopology(&oldTopology);
    ID3D11Buffer* oldCb = nullptr;
    context->PSGetConstantBuffers(kNitsSlot, 1, &oldCb);

    context->CopyResource(g.scratch, g.backBuffer);
    ID3D11RenderTargetView* target = g.backRtv;
    context->OMSetRenderTargets(1, &target, nullptr);
    context->OMSetDepthStencilState(g.drawDepth, 0);
    context->OMSetBlendState(g.drawBlend, nullptr, 0xFFFFFFFFu);
    context->RSSetState(g.drawRaster);
    const D3D11_VIEWPORT viewport = {0.0f, 0.0f, static_cast<float>(g.backWidth),
                                     static_cast<float>(g.backHeight), 0.0f, 1.0f};
    context->RSSetViewports(1, &viewport);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->VSSetShader(g.drawVs, nullptr, 0);
    context->PSSetShader(g.drawPs, nullptr, 0);
    ID3D11ShaderResourceView* source = g.scratchSrv;
    context->PSSetShaderResources(0, 1, &source);
    ID3D11Buffer* nits = g.nitsCb;
    context->PSSetConstantBuffers(kNitsSlot, 1, &nits);
    context->Draw(3, 0);
    context->PSSetConstantBuffers(kNitsSlot, 1, &oldCb);
    if (oldCb) oldCb->Release();

    // Targets before textures: binding the output may have unbound an
    // aliasing view.
    context->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, oldRtv, oldDsv);
    context->PSSetShaderResources(0, 1, &oldPsSrv);
    context->PSSetShader(oldPs, nullptr, 0);
    context->VSSetShader(oldVs, nullptr, 0);
    context->IASetPrimitiveTopology(oldTopology);
    context->RSSetState(oldRaster);
    context->OMSetDepthStencilState(oldDepth, oldStencilRef);
    context->OMSetBlendState(oldBlend, oldFactors, oldMask);
    if (oldViewportCount) context->RSSetViewports(oldViewportCount, oldViewports);
    else context->RSSetViewports(0, nullptr);

    for (auto* rtv : oldRtv) if (rtv) rtv->Release();
    if (oldDsv) oldDsv->Release();
    if (oldBlend) oldBlend->Release();
    if (oldDepth) oldDepth->Release();
    if (oldRaster) oldRaster->Release();
    if (oldPs) oldPs->Release();
    if (oldVs) oldVs->Release();
    if (oldPsSrv) oldPsSrv->Release();
    return true;
}

}  // namespace

// ---- the hook faces ------------------------------------------------------

void hdrOutputStartup() {
    const Config& cfg = Config::get();
    const std::string mode = cfg.getString("fix.hdr", "off");
    g.on = _stricmp(mode.c_str(), "on") == 0 || _stricmp(mode.c_str(), "1") == 0;
    const std::string encode = cfg.getString("advanced.hdr_encode", "pq");
    const bool linear = _stricmp(encode.c_str(), "linear") == 0;
    g.wantPq = !linear;
    g.autoScene = sceneNitsAuto(cfg);
    g.autoMap = mapNitsAuto(cfg);
    g.uiFollowsScene = uiWhiteFollowsScene(cfg);
    g.autoUi = false;
    g.cfgScene = g.autoScene ? 0.0f : cfg.getFloat("advanced.hdr_scene_nits", 0.0f);
    g.cfgMap = g.autoMap ? 0.0f : cfg.getFloat("advanced.hdr_map_nits", 0.0f);
    g.cfgUi = g.uiFollowsScene ? 0.0f : cfg.getFloat("advanced.hdr_ui_nits", 0.0f);
    g.cfgPeak = configuredPeakNits(cfg);
    g.autoPeak = g.cfgPeak <= 0.0f;
    g.cfgMapPeak = configuredMapPeakNits(cfg);
    g.autoMapPeak = g.cfgMapPeak <= 0.0f;
    g.calibMode = calibrationModeOf(cfg);
    std::string gamma;
    g.srgbDecode = srgbDecodeOf(cfg, &gamma);
    g.systemMapGamma = systemMapGammaOf(cfg);
    g.galaxyMapGamma = galaxyMapGammaOf(cfg);
    g.systemMapMode = systemMapModeOf(cfg);
    const std::string widen = cfg.getString("advanced.hdr_widen", "auto");
    g.widenMode = rules::parseWidenMode(widen.c_str(), &g.widenMask);
    if (g.on && g.widenMode == rules::WidenMode::List)
        Log::get().note("hdr: advanced.hdr_widen \"%s\": only those candidates are widened "
                        "(mask 0x%llX); the rest stay 8-bit", widen.c_str(), g.widenMask);
    if (g.on && g.widenMode == rules::WidenMode::Auto) {
        // The game's saved window size and Supersampling: a folder scan and small reads, here at startup, off the render thread.
        float hmd = 0.0f, ssaa = 0.0f;
        uint32_t displayW = 0, displayH = 0;
        deviceHookPanelSettings(&hmd, &ssaa, &displayW, &displayH);
        std::lock_guard<std::mutex> lock(g_wideMutex);
        loadToneShapes();
        hdrrules::TextureShape like;
        like.bindFlags = 0x28;  // render target | shader resource: the tone target's every learned shape
        like.mipLevels = 1;
        if (g_toneShapeCount) {
            like = g_toneShapes[0];
        }
        if (hdrrules::predictToneShape(displayW, displayH, ssaa, like, &g_predictedTone)) {
            bool known = false;
            for (unsigned i = 0; i < g_toneShapeCount && i < hdrrules::kWidenRecentShapes; ++i) known = known || g_toneShapes[i] == g_predictedTone;
            Log::get().note("hdr: widening: the tone target is predicted at %ux%u (the game's saved window %ux%u x Supersampling %.3f)%s",
                            g_predictedTone.width, g_predictedTone.height, displayW, displayH, ssaa,
                            known ? ", a shape already widened" : ": not among the shapes widened, so textures of it are widened too, and "
                                                                  "the tone target is wide from the start");
        } else {
            g_predictedTone = hdrrules::TextureShape{};
            Log::get().note("hdr: widening: no predicted tone-target shape (the game's saved window %ux%u, Supersampling %.3f); only "
                            "learned shapes are widened", displayW, displayH, ssaa);
        }
        if (g_toneShapeCount)
            Log::get().note("hdr: widening: %u learned tone-target shape(s), the latest %ux%u bind 0x%X; "
                            "only textures of those shapes are created 16-bit float",
                            g_toneShapeCount, g_toneShapes[0].width, g_toneShapes[0].height,
                            g_toneShapes[0].bindFlags);
        else
            Log::get().note("hdr: widening: no tone-target shape learned yet; every candidate is widened "
                            "this session and the tone target's shape is learned at its first draw");
    }
    if (g.on && g.widenMode == rules::WidenMode::All)
        Log::get().note("hdr: widening: advanced.hdr_widen = all; every candidate is widened");
    const std::string grading = cfg.getString("advanced.hdr_grading", "game");
    g.grading = _stricmp(grading.c_str(), "off") != 0;
    if (g.on && g.grading && _stricmp(grading.c_str(), "game") != 0)
        Log::get().note("hdr: advanced.hdr_grading \"%s\" is not a value this reads; using game "
                        "(game, off)", grading.c_str());
    // hue is the default since 2026-11-16: scaling red, green and blue together keeps a lit surface's colour; channel (RenoDX's
    // shoulder) shifts hue and saturation with brightness.
    const std::string rolloff = cfg.getString("advanced.hdr_rolloff", "auto");
    g.knee = _stricmp(rolloff.c_str(), "renodx") != 0;
    g.displayMap = rolloffDisplay(cfg);
    g.release = releaseOf(cfg);
    g.hudPeak = hudPeakOf(cfg);
    if (g.on && g.knee && !g.displayMap && _stricmp(rolloff.c_str(), "knee") != 0)
        Log::get().note("hdr: advanced.hdr_rolloff \"%s\" is not a value this reads; using knee (auto, display, knee, renodx)", rolloff.c_str());
    const std::string highlights = cfg.getString("advanced.hdr_highlights", "hue");
    g.huePreserve = _stricmp(highlights.c_str(), "channel") != 0;
    if (g.on && g.huePreserve && _stricmp(highlights.c_str(), "hue") != 0)
        Log::get().note("hdr: advanced.hdr_highlights \"%s\" is not a value this reads; using "
                        "hue (hue, channel)", highlights.c_str());
    if (g.on && g.srgbDecode && _stricmp(gamma.c_str(), "srgb") != 0)
        Log::get().note("hdr: advanced.hdr_gamma \"%s\" is not a value this reads; using srgb "
                        "(srgb, 2.2)", gamma.c_str());
    if (!g.on) {
        if (_stricmp(mode.c_str(), "off") != 0)
            Log::get().note("hdr: \"%s\" is not a value this reads; HDR is off (on, off)",
                            mode.c_str());
        return;
    }
    Log::get().note("hdr: on. The swapchain becomes %u (R16G16B16A16_FLOAT) with "
                    "unordered access, Elite's post-tone RGBA8 targets are created wide, "
                    "its tone and final-copy pixel shaders are substituted, and the frame "
                    "is encoded to %s immediately before Present. No separate HDR proxy is "
                    "needed or expected in the chain.",
                    unsigned(kHdrFormat), g.wantPq ? "PQ BT.2020" : "linear scRGB");
}

bool hdrOutputOn() { return g.on; }

bool hdrOutputDisplayMapped() { return g.on && g.displayMap; }

bool hdrOutputAutoNits(float* white, float* peak) {
    if (!g.on || g_edrState.load(std::memory_order_acquire) != 1) return false;
    // The settled reading the auto values use (refreshAutoWhite), so a brightness ramp does not flash through F8; the reader's latest
    // only while nothing has settled yet (no row on Auto).
    hdrrules::EdrReading r = g.edr;
    if (!hdrrules::edrUsable(r)) {
        r.current = g_edrCurrent.load(std::memory_order_relaxed);
        r.potential = g_edrPotential.load(std::memory_order_relaxed);
    }
    if (!hdrrules::edrUsable(r)) return false;
    if (white) *white = hdrrules::clampNits(hdrrules::edrSdrWhiteNits(r), hdrrules::kMinWhiteNits, hdrrules::kMaxWhiteNits);
    // Display maps (advanced.hdr_rolloff = display) with non-Auto release: auto is the content's ceiling; Auto uses the display's peak.
    if (peak) *peak = (g.displayMap && g.release != 3) ? hdrrules::displayMapPeakNits(0.0f, white ? *white : 0.0f) : hdrrules::edrPeakNits(r);
    return true;
}

bool hdrOutputLiveNits(float* scene, float* ui, float* peak) {
    if (!g.on || !g.device) return false;
    if (scene) *scene = g.nits.scene;
    if (ui) *ui = g.nits.ui;
    if (peak) *peak = g.nits.peak;
    return true;
}

bool hdrOutputSwapChainDesc(const DXGI_SWAP_CHAIN_DESC& asked, DXGI_SWAP_CHAIN_DESC* out) {
    if (!g.on || !out) return false;
    *out = asked;
    out->BufferDesc.Format = kHdrFormat;
    out->BufferUsage |= DXGI_USAGE_UNORDERED_ACCESS;
    Log::get().note("hdr: swapchain asked for format %u, created as %u with unordered "
                    "access (%ux%u, %u buffers)", unsigned(asked.BufferDesc.Format),
                    unsigned(kHdrFormat), asked.BufferDesc.Width, asked.BufferDesc.Height,
                    asked.BufferCount);
    return true;
}

bool hdrOutputSwapChainDesc1(const DXGI_SWAP_CHAIN_DESC1& asked, DXGI_SWAP_CHAIN_DESC1* out) {
    if (!g.on || !out) return false;
    *out = asked;
    out->Format = kHdrFormat;
    out->BufferUsage |= DXGI_USAGE_UNORDERED_ACCESS;
    Log::get().note("hdr: swapchain (hwnd) asked for format %u, created as %u with "
                    "unordered access (%ux%u, %u buffers)", unsigned(asked.Format),
                    unsigned(kHdrFormat), asked.Width, asked.Height, asked.BufferCount);
    return true;
}

DXGI_FORMAT hdrOutputResizeFormat(DXGI_FORMAT asked) {
    return g.on ? kHdrFormat : asked;
}

void hdrOutputSwapChainChanged() {
    if (!g.on) return;
    releaseBackBuffer();
    // DXMT reinitialises the FP16 layer as G10/P709 across a resize, so the
    // tag has to be applied again whatever it was before.
    g.domainDirty = true;
    g.metaSent = -1;   // the metadata is given again with the tag
    g.refWhiteSent = -1.0f;
}

bool hdrOutputWidenTexture(const D3D11_TEXTURE2D_DESC& asked, D3D11_TEXTURE2D_DESC* out) {
    // The whole predicate is hdr_output_rules.h's: format and bind class, no
    // size test of any kind, and the exclusions it documents. advanced.hdr_widen
    // can then leave chosen candidates 8-bit (a diagnostic for narrowing).
    if (!g.on || !out || !rules::widens(askOf(asked))) return false;
    static std::atomic<unsigned> candidates{0};
    const unsigned candidate = ++candidates;
    bool selected = true;
    const char* why = "created wide";
    if (g.widenMode == rules::WidenMode::List) {
        selected = rules::widenSelected(false, g.widenMask, candidate);
        if (!selected) why = "left 8-bit by advanced.hdr_widen";
    } else if (g.widenMode == rules::WidenMode::Auto) {
        std::lock_guard<std::mutex> lock(g_wideMutex);
        const hdrrules::TextureShape shape = shapeOf(asked);
        selected = rules::widenInAuto(g_toneShapes, g_toneShapeCount, shape, g_toneLearning);
        const bool predicted = !selected && g_predictedTone.width != 0 && shape == g_predictedTone;
        selected = selected || predicted;
        why = !selected ? "left 8-bit, not a learned tone-target shape"
              : predicted ? "created wide, the predicted tone-target shape (window x Supersampling)"
              : g_toneLearning ? "created wide (learning the tone target: every candidate widens)"
                               : "created wide, a learned tone-target shape";
    }
    // The first 24 candidates, then widened ones only, up to 64 lines.
    static std::atomic<unsigned> notes{0};
    const unsigned note = ++notes;
    if (note <= 24 || (selected && note <= 64))
        Log::get().note("hdr: target #%u %s: %ux%u r8g8b8a8_typeless%s (bind 0x%X, %u mips)",
                        candidate, why, asked.Width, asked.Height,
                        selected ? " -> r16g16b16a16_typeless" : "", asked.BindFlags,
                        asked.MipLevels);
    if (!selected) return false;
    ++g.widened;
    *out = asked;
    out->Format = kWideTypeless;
    return true;
}

bool hdrOutputViewFormat(ID3D11Resource* resource, DXGI_FORMAT asked, DXGI_FORMAT* mapped) {
    if (!g.on || !resource || !mapped) return false;
    if (!rules::eightBitRgba(asked)) return false;   // the cheap test first
    D3D11_RESOURCE_DIMENSION dimension = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    resource->GetType(&dimension);
    if (dimension != D3D11_RESOURCE_DIMENSION_TEXTURE2D) return false;
    auto* texture = static_cast<ID3D11Texture2D*>(resource);
    D3D11_TEXTURE2D_DESC desc = {};
    texture->GetDesc(&desc);
    unsigned chosen = 0;
    bool exact = false;
    if (!rules::viewFormat(desc.Format, asked, &chosen, &exact)) return false;
    *mapped = static_cast<DXGI_FORMAT>(chosen);
    if (!exact && ++g.inexactViews <= kInexactViewNotes)
        Log::get().note("hdr: a view over a widened %ux%u target asked for format %u, which "
                        "is not colour-compatible with r16g16b16a16_float; it was mapped "
                        "anyway rather than refused (a refused create is fatal in Elite). "
                        "That pass reads what EDHDR's clone chain would have let it read "
                        "8-bit.", desc.Width, desc.Height, unsigned(asked));
    return true;
}

const void* hdrOutputViewDescFor(ID3D11Resource* resource, const void* desc, void* scratch,
                                 size_t descBytes) {
    if (!g.on || !resource || !desc || !scratch || descBytes < sizeof(DXGI_FORMAT))
        return desc;
    DXGI_FORMAT mapped = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT asked = DXGI_FORMAT_UNKNOWN;
    std::memcpy(&asked, desc, sizeof asked);
    if (!hdrOutputViewFormat(resource, asked, &mapped)) return desc;
    std::memcpy(scratch, desc, descBytes);
    std::memcpy(scratch, &mapped, sizeof mapped);
    return scratch;
}

void hdrOutputAttach(ID3D11Device* device) {
    if (!g.on || !device || g.device) return;
    g.device = device;

    // The substitutions first, because the game creates its pixel shaders
    // while it loads and a replacement that is not ready by then is a
    // replacement that never happens.
    unsigned outputIndex = 0;
    DXGI_COLOR_SPACE_TYPE colorSpace = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    bool haveColorSpace = false;
    const float displayPeak = displayPeakNits(device, &outputIndex, &colorSpace, &haveColorSpace);
    // The HDR gate (2026-11-16): a display that does not report HDR gets the game as it ships -- nothing widened, no shader
    // substituted, the swapchain as asked. This runs before the game's first swapchain and texture creates, so standing down here
    // leaves nothing behind. The display is the one the game shows on (displayPeakNits, 2026-12-02); a window moved to another
    // display later is said at the first Present (hdrOutputBeforePresent).
    if (haveColorSpace && colorSpace != DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020) {
        Log::get().note("hdr: the display (output %u) does not report HDR (colour space %u, not PQ BT.2020; peak %.0f nits): fix.hdr "
                        "stands down for this session and the game runs as it ships. Under DXMT this means macOS gives the screen no "
                        "EDR headroom (an SDR display); on Windows, that Windows HDR is off.",
                        outputIndex, unsigned(colorSpace), displayPeak);
        g.on = false;
        g.device = nullptr;
        return;
    }
    if (!haveColorSpace)
        Log::get().note("hdr: the display's colour space could not be read (no IDXGIOutput6 on output 0); fix.hdr carries on without "
                        "the HDR check");
    else
        Log::get().note("hdr: the display (output %u) reports HDR (PQ BT.2020)", outputIndex);
    g.displayPeak = displayPeak;
    g.cfgGeneration = Config::get().generation();
    g.baseNits = hdrrules::resolveNits(g.cfgScene, g.cfgUi, g.cfgPeak, displayPeak);
    g.nits = g.baseNits;
    if (g.autoScene || g.autoMap || g.autoUi || g.autoPeak || g.autoMapPeak) {
        hdrrules::EdrReading r;
        const bool dxmt = readEdr(&r);
        char autoKeys[128] = {};
        std::snprintf(autoKeys, sizeof autoKeys, "%s%s%s%s%s%s%s", g.autoScene ? "hdr_scene_nits" : "",
                      g.autoScene && (g.autoMap || g.autoUi || g.autoPeak) ? ", " : "", g.autoMap ? "hdr_map_nits" : "",
                      g.autoMap && (g.autoUi || g.autoPeak) ? ", " : "", g.autoUi ? "hdr_ui_nits" : "",
                      g.autoUi && g.autoPeak ? ", " : "", g.autoPeak ? "hdr_peak_nits" : "");
        Log::get().note("hdr: auto (advanced.%s = auto): a white follows macOS's SDR white live, 100 x potential / current EDR "
                        "headroom in the game's nits (DXMT presents PQ scaled by current/potential); the peak follows 100 x potential. "
                        "Of the display the game's window is on, once its first Present names the window. At attach: %s",
                        autoKeys,
                        !dxmt ? "no DXMT reading (winemetal.dll's WMTGetDisplayDescription); the defaults hold"
                              : "followed from the first frame (a reader thread, every 50 ms)");
        if (dxmt) g.nits = hdrrules::applyAutoNits(g.baseNits, g.autoScene, g.autoUi, g.autoPeak, r);
        if (dxmt) startEdrThread();
        if (dxmt)
            Log::get().note("hdr: macOS EDR headroom at attach: %.3f now, %.3f potential, %.3f reference", r.current, r.potential,
                            r.reference);
    }
    if (g.displayMap) g.nits.peak = hdrrules::displayMapPeakNits(g.cfgPeak, g.nits.scene);
    {
        hdrrules::EdrReading now;
        if (!readEdr(&now)) now = hdrrules::EdrReading{};
        applyAutoRelease(&g.nits, now);
    }
    if (g.uiFollowsScene) g.nits.ui = g.nits.scene;
    if (g.calibMode) noteCalibration();
    {
        // The EDR reader runs whenever DXMT is here (2026-11-29): F8 shows what Auto would give on the whites and the peak, and
        // places Auto among the values by it, whether or not a row is on Auto; the SDR comparison reads macOS's SDR white from it.
        hdrrules::EdrReading probe;
        if (readEdr(&probe)) startEdrThread();
    }
    {
        D3D11_BUFFER_DESC bd = {};
        bd.ByteWidth = 32;   // edvrNits, then edvrRelease (the auto release)
        bd.Usage = D3D11_USAGE_DEFAULT;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        const float v[8] = {g.nits.scene, g.nits.ui, g.nits.peak, liveFlags(), g.autoRel.xr, g.autoRel.yr, g.autoRel.k, 0.0f};
        D3D11_SUBRESOURCE_DATA init = {v, 0, 0};
        if (FAILED(device->CreateBuffer(&bd, &init, &g.nitsCb))) {
            g.nitsCb = nullptr;
            Log::get().note("hdr: the live nits buffer would not create; the nits stay as compiled (auto white cannot move them)");
        }
        float hv[8];
        std::memcpy(hv, v, sizeof hv);
        hv[7] = g.hudPeak;
        D3D11_SUBRESOURCE_DATA hudInit = {hv, 0, 0};
        if (g.nitsCb && FAILED(device->CreateBuffer(&bd, &hudInit, &g.nitsHudCb))) {
            g.nitsHudCb = nullptr;
            Log::get().note("hdr: the HUD's nits buffer would not create; the cockpit HUD takes the scene's curve (advanced.hdr_hud_peak does nothing)");
        }
        if (g.nitsHudCb) {
            if (g.hudPeak > 0.0f)
                Log::get().note("hdr: cockpit HUD: its brightest parts are held below %.2f x scene white, keeping their colour (advanced.hdr_hud_peak)",
                                g.hudPeak);
            else
                Log::get().note("hdr: cockpit HUD: the scene's curve (advanced.hdr_hud_peak off)");
        }
        hv[7] = -1.0f;
        if (g.nitsCb && FAILED(device->CreateBuffer(&bd, &hudInit, &g.nitsMapSdrCb))) {
            g.nitsMapSdrCb = nullptr;
        }
    }
    Log::get().note("hdr: brightness: scene white %.0f nits%s, UI white %.0f nits%s, peak %.0f "
                    "nits (%s; the display reports %.0f on output %u); shadows decoded with %s; "
                    "highlights rolled off %s; the game's display grading %s",
                    g.nits.scene, g.cfgScene > 0.0f ? "" : " (default)", g.nits.ui,
                    g.cfgUi > 0.0f ? "" : " (default)", g.nits.peak,
                    g.cfgPeak > 0.0f ? "advanced.hdr_peak_nits"
                    : g.nits.peakFromDisplay ? "from the display"
                                             : "fallback, the display gave no usable value",
                    displayPeak, outputIndex,
                    g.srgbDecode ? "the sRGB curve" : "the 2.2 power",
                    g.huePreserve ? "preserving hue" : "per channel",
                    g.grading ? "applied (gamma setting, LUT, contrast, black lift, saturation)"
                              : "off");
    const NitsMacros n = nitsMacros();
    const char* hue = g.huePreserve ? "1" : "0";
    const char* grade = g.grading ? "1" : "0";
    const char* kneeMacro = g.knee ? "1" : "0";
    const D3D_SHADER_MACRO bloom[] = {{"EDVR_LIVE_NITS", "1"},
                                      {"PEAK_WHITE_NITS", n.peak},
                                      {"DIFFUSE_WHITE_NITS", n.scene},
                                      {"HDR_TONE_HUE_PRESERVE", hue},
                                      {"HDR_TONE_GRADING", grade},
                                      {"HDR_TONE_KNEE", kneeMacro},
                                      {nullptr, nullptr}};
    const D3D_SHADER_MACRO noBloom[] = {{"EDVR_LIVE_NITS", "1"},
                                        {"HDR_TONE_NO_BLOOM", "1"},
                                        {"PEAK_WHITE_NITS", n.peak},
                                        {"DIFFUSE_WHITE_NITS", n.scene},
                                        {"HDR_TONE_HUE_PRESERVE", hue},
                                        {"HDR_TONE_GRADING", grade},
                                        {"HDR_TONE_KNEE", kneeMacro},
                                        {nullptr, nullptr}};
    // The copy's scale is scene/UI only where the nits are bound (the output copy, hdrOutputNitsBind); unbound both read 1 and the
    // copy is the identity, as the game's own copy shader was for its other passes (2026-11-29).
    const D3D_SHADER_MACRO copyMacros[] = {{"EDVR_LIVE_NITS", "1"},
                                           {"DIFFUSE_WHITE_NITS", "(edvrNits.x > 0.0 ? edvrNits.x : 1.0)"},
                                           {"GRAPHICS_WHITE_NITS", "(edvrNits.y > 0.0 ? edvrNits.y : 1.0)"},
                                           {"OUTDECODE_SRGB", g.srgbDecode ? "1" : "0"},
                                           {nullptr, nullptr}};
    ID3DBlob* tone = compileHlsl(kHdrToneReplacementPs, "tone_hdr_ps", "ps_5_0", "m", bloom);
    ID3DBlob* toneNoBloom = compileHlsl(kHdrToneReplacementPs, "tone_hdr_no_bloom_ps",
                                      "ps_5_0", "m", noBloom);
    ID3DBlob* copy = compileHlsl(kHdrCopyScalePs, "copyscale_ps", "ps_5_0", "m", copyMacros);
    // The maps' tone: the same nits and highlight switches as the world's (its curve and grading are its own).
    const D3D_SHADER_MACRO mapMacros[] = {{"EDVR_LIVE_NITS", "1"},
                                          {"PEAK_WHITE_NITS", n.peak},
                                          {"DIFFUSE_WHITE_NITS", n.scene},
                                          {"HDR_TONE_HUE_PRESERVE", hue},
                                          {"HDR_TONE_KNEE", kneeMacro},
                                          {nullptr, nullptr}};
    ID3DBlob* toneMap = compileHlsl(kHdrMapToneReplacementPs, "map_tone_hdr_ps", "ps_5_0", "m", mapMacros);
    const D3D_SHADER_MACRO shopMacros[] = {{"EDVR_LIVE_NITS", "1"},
                                           {"HDR_TONE_FIXED_EXPOSURE", "1"},
                                           {"PEAK_WHITE_NITS", n.peak},
                                           {"DIFFUSE_WHITE_NITS", n.scene},
                                           {"HDR_TONE_HUE_PRESERVE", hue},
                                           {"HDR_TONE_GRADING", grade},
                                           {"HDR_TONE_KNEE", kneeMacro},
                                           {nullptr, nullptr}};
    ID3DBlob* toneShop = compileHlsl(kHdrToneReplacementPs, "tone_hdr_shop_ps", "ps_5_0", "m", shopMacros);
    bool ok = tone && toneNoBloom && copy && toneMap && toneShop;
    if (ok) {
        ok = SUCCEEDED(device->CreatePixelShader(tone->GetBufferPointer(),
                                                 tone->GetBufferSize(), nullptr, &g.tonePs)) &&
             SUCCEEDED(device->CreatePixelShader(toneNoBloom->GetBufferPointer(),
                                                 toneNoBloom->GetBufferSize(), nullptr, &g.toneNoBloomPs)) &&
             SUCCEEDED(device->CreatePixelShader(copy->GetBufferPointer(),
                                                 copy->GetBufferSize(), nullptr, &g.copyPs)) &&
             SUCCEEDED(device->CreatePixelShader(toneMap->GetBufferPointer(),
                                                 toneMap->GetBufferSize(), nullptr, &g.toneMapPs)) &&
             SUCCEEDED(device->CreatePixelShader(toneShop->GetBufferPointer(),
                                                 toneShop->GetBufferSize(), nullptr, &g.toneShopPs));
    }
    if (tone) tone->Release();
    if (toneNoBloom) toneNoBloom->Release();
    if (copy) copy->Release();
    if (toneMap) toneMap->Release();
    if (toneShop) toneShop->Release();
    if (ok) ok = buildTransformShaders(g.wantPq);

    // The fullscreen path's fixed states. No blending -- the transform
    // replaces a pixel, it never modulates it -- no depth, and no culling, so
    // the triangle covers every pixel whatever the game left behind.
    if (ok) {
        D3D11_BLEND_DESC blend = {};
        for (auto& rt : blend.RenderTarget) {
            rt.BlendEnable = FALSE;
            rt.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        }
        D3D11_DEPTH_STENCIL_DESC depth = {};
        depth.DepthEnable = FALSE;
        depth.StencilEnable = FALSE;
        D3D11_RASTERIZER_DESC raster = {};
        raster.FillMode = D3D11_FILL_SOLID;
        raster.CullMode = D3D11_CULL_NONE;
        raster.DepthClipEnable = TRUE;
        if (FAILED(device->CreateBlendState(&blend, &g.drawBlend)) ||
            FAILED(device->CreateDepthStencilState(&depth, &g.drawDepth)) ||
            FAILED(device->CreateRasterizerState(&raster, &g.drawRaster)))
            ok = false;
    }
    if (!ok) {
        g.shadersFailed = true;
        Log::get().note("hdr: the HDR shaders would not build; fix.hdr stands down and the "
                        "frame is left exactly as the game drew it");
        hdrOutputShutdown();
        g.on = false;
        return;
    }
    // The in-place shader is NOT built here: its bounds are baked in, so it
    // waits for the first Present, where the backbuffer's size is known. Which
    // path actually ran is the "output domain" line's in_place field, and that
    // is the one to read -- this line can only promise the attempt.
    Log::get().note("hdr: shaders ready at device attach -- tone, the maps' and the shop preview's tones, copy scale and the "
                    "output transform's draw path (%s). The in-place compute form is built "
                    "at the first Present, once the backbuffer's size is known, and the "
                    "\"output domain\" line's in place= says whether it took. No compile "
                    "happens in a steady-state frame.",
                    g.wantPq ? "PQ BT.2020" : "linear scRGB");
}

ID3D11PixelShader* hdrOutputReplacementPs(const void* bytecode, size_t length) {
    if (!g.on || g.shadersFailed || !bytecode || !length) return nullptr;
    ID3D11PixelShader* replacement = nullptr;
    const char* which = nullptr;
    switch (hdrShaderKind(bytecode, length)) {
    case HdrShaderKind::ToneBloom:
        replacement = g.tonePs;
        which = "tone (bloom)";
        break;
    case HdrShaderKind::ToneNoBloom:
        replacement = g.toneNoBloomPs;
        which = "tone (no bloom)";
        break;
    case HdrShaderKind::Copy:
        replacement = g.copyPs;
        which = "final copy";
        break;
    case HdrShaderKind::MapTone:
        replacement = g.toneMapPs;
        which = "map tone";
        break;
    case HdrShaderKind::ShopTone:
        replacement = g.toneShopPs;
        which = "shop preview tone";
        break;
    default: break;
    }
    if (!replacement) return nullptr;
    replacement->AddRef();
    static unsigned notes = 0;
    if (++notes <= 4)
        Log::get().note("hdr: the game's %s pixel shader (len %zu crc 0x%08X) was handed "
                        "the HDR replacement; ED-UP still records the original hash, so "
                        "every recogniser sees the draw it expects", which, length,
                        hdrShaderIdentity(bytecode, length).crc);
    return replacement;
}

void hdrOutputWidenedCreated(ID3D11Texture2D* texture, const D3D11_TEXTURE2D_DESC& wide) {
    if (!texture) return;
    const uint64_t bytes = wideBytes(wide);
    g_wideMade.fetch_add(1, std::memory_order_relaxed);
    g_wideMadeBytes.fetch_add(bytes, std::memory_order_relaxed);
    WideTracker* tracker = new (std::nothrow) WideTracker(bytes);
    if (!tracker) return;
    g_wideAlive.fetch_add(1, std::memory_order_relaxed);
    g_wideAliveBytes.fetch_add(bytes, std::memory_order_relaxed);
    // On success the texture holds its own reference; ours is dropped either
    // way, so a refused attach undoes the count at once.
    texture->SetPrivateDataInterface(kWideTrackerGuid, tracker);
    tracker->Release();
}

// The tone draw: learn what it draws into. Cheap when it is not the tone
// shader (one pointer compare against the two replacements EDVR handed out).
void noteToneDraw(ID3D11DeviceContext* ctx) {
    void* ps = bindingGet(BindSlot::Ps);
    if (!ps || (ps != g.tonePs && ps != g.toneNoBloomPs)) return;
    ID3D11RenderTargetView* rtv = nullptr;
    ctx->OMGetRenderTargets(1, &rtv, nullptr);
    if (!rtv) return;
    if (rtv == g_lastToneRtv && !g_resizeLearning.load(std::memory_order_relaxed)) { rtv->Release(); return; }
    g_lastToneRtv = rtv;
    ID3D11Resource* resource = nullptr;
    rtv->GetResource(&resource);
    rtv->Release();
    ID3D11Texture2D* texture = nullptr;
    if (resource) resource->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&texture));
    if (resource) resource->Release();
    if (!texture) return;
    D3D11_TEXTURE2D_DESC desc = {};
    texture->GetDesc(&desc);
    texture->Release();
    // 16-bit float or wider reaches the output as HDR. Until 2026-11-19 only R16G16B16A16 counted, so an R32G32B32A32_FLOAT target
    // (the tone shader drew alternately into one and an fp16 target at 2867x1862, session 20261119_043447) read as "8-BIT", re-armed
    // the learning below on every alternation and logged it each time (~4,900 lines).
    const bool wide = desc.Format == DXGI_FORMAT_R16G16B16A16_TYPELESS || desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT ||
                      desc.Format == DXGI_FORMAT_R32G32B32A32_TYPELESS || desc.Format == DXGI_FORMAT_R32G32B32A32_FLOAT ||
                      desc.Format == DXGI_FORMAT_R32G32B32_TYPELESS || desc.Format == DXGI_FORMAT_R32G32B32_FLOAT;
    const hdrrules::TextureShape shape = shapeOf(desc);
    bool learned = false, saved = false, wasLearning = false, learningEnded = false, firstSight = false;
    {
        std::lock_guard<std::mutex> lock(g_wideMutex);
        wasLearning = g_toneLearning;
        if (g.widenMode == rules::WidenMode::Auto) {
            learned = hdrrules::rememberShape(g_toneShapes, &g_toneShapeCount, shape);
            if (learned) saved = saveToneShapes();
            // A miss means the shape changed (a resolution or render-scale change): widen every candidate, so the game's next
            // re-create is wide, and the next launch narrows to the new shape. That re-create is the end of it: once the tone shader
            // draws into a wide target again, its shape is learned (above) and the learning stops. Until 2026-11-19 it lasted the
            // rest of the session, widening every 8-bit texture the game made: ~2,700 in five minutes on foot (18.8 GB made, about
            // 1 GB alive), GPU memory climbing about 1 GB a minute and ED-UP's CPU per frame from ~2 ms to ~20 ms.
            if (!wide) g_toneLearning = true;
            else if (g_toneLearning && g_toneShapeCount > 0) {
                // A resize's learning holds through draws into the old shape for kResizeHoldMs (the game may draw a frame
                // or two into its old target before it re-creates it).
                const bool hold = g_resizeLearning.load(std::memory_order_relaxed) && shape == g_resizeOldShape &&
                                  GetTickCount64() - g_resizeStartMs < kResizeHoldMs;
                if (!hold) {
                    g_toneLearning = false;
                    learningEnded = wasLearning;
                    g_resizeLearning.store(false, std::memory_order_relaxed);
                }
            }
        }
        g_lastToneShape = shape;
        // The launch's prediction has done its work at the first tone draw: from here the learned shapes (and the learning a resize or a
        // Supersampling change starts) decide, so a stale prediction never widens a size the game has since moved away from.
        g_predictedTone = hdrrules::TextureShape{};
        // One line per target (size, format) the tone shader is seen drawing into, not one per change between two of them.
        static uint32_t seen[16][3] = {};
        static unsigned seenCount = 0;
        firstSight = true;
        for (unsigned i = 0; i < seenCount; ++i)
            if (seen[i][0] == desc.Width && seen[i][1] == desc.Height && seen[i][2] == unsigned(desc.Format)) { firstSight = false; break; }
        if (firstSight) {
            const unsigned at = seenCount < 16 ? seenCount++ : (desc.Width + desc.Height) % 16;
            seen[at][0] = desc.Width; seen[at][1] = desc.Height; seen[at][2] = unsigned(desc.Format);
        }
    }
    if (learningEnded)
        Log::get().note("hdr: the tone shader draws into a wide %ux%u target again: its shape is learned, so only textures of learned "
                        "shapes are widened from here (the widening of every candidate that the new shape started is over).",
                        desc.Width, desc.Height);
    if (!firstSight && !learned && !(learningEnded)) return;
    Log::get().note("hdr: the tone shader draws into a %ux%u target (bind 0x%X, %u mips, format %u), "
                    "which is %s.%s%s",
                    desc.Width, desc.Height, desc.BindFlags, desc.MipLevels, unsigned(desc.Format),
                    wide ? "16-bit float or wider: HDR reaches the output"
                         : "8-BIT: HDR is clipped to SDR for this target",
                    learned ? (saved ? " Its shape is learned and saved; the next launch widens only "
                                       "textures of a learned shape."
                                     : " Its shape is learned but could NOT be saved; the next launch "
                                       "learns again.")
                            : "",
                    (!wide && g.widenMode == rules::WidenMode::Auto)
                        ? (wasLearning ? "" : " Every candidate widens until the tone shader draws into a wide target again.")
                        : "");
}

bool startResizeLearning();  // below, with the window-size hook

bool startResizeLearning();  // below, with the window-size hook

void hdrOutputRenderSizeMayChange() {
    // The game's Supersampling setter runs when its graphics settings are applied, before it re-creates its targets: a
    // resolution or Supersampling change that leaves the window alone (edvr_gfx_20261201_024841 02:54:03: 1920x1080 on a 2560x1440
    // output, the tone target made 8-bit) has no window message to start the learning, but it has this call.
    if (startResizeLearning())
        Log::get().note("hdr: the game is applying its Supersampling or resolution: every candidate widens until the tone shader draws "
                        "into a wide target of a new shape (or, after %llu ms, any wide target), so a re-created tone target is wide",
                        static_cast<unsigned long long>(kResizeHoldMs));
}

void hdrOutputNoteDraw(ID3D11DeviceContext* ctx) {
    if (ctx) noteToneDraw(ctx);
}

// The output copies whose pixel shader is not EDVR's copy replacement, so UI white cannot reach the game's 2D interface there (the main
// menu, 2026-12-01: "269 output copies drew a shader that is not EDVR's copy"). Each distinct shader is named once, with its target's
// size and format, so it can be found in the shader dumps and taught to the substitution (hdrShaderKind).
void noteForeignOutputCopy(ID3D11DeviceContext* ctx, ID3D11PixelShader* ps) {
    static uint64_t seen[16] = {};
    static unsigned seenCount = 0;
    const uint64_t hash = lookupShaderHash(ps);
    for (unsigned i = 0; i < seenCount; ++i) if (seen[i] == hash) return;
    if (seenCount >= 16) return;
    seen[seenCount++] = hash;
    unsigned w = 0, h = 0, fmt = 0;
    ID3D11RenderTargetView* rtv = nullptr;
    ctx->OMGetRenderTargets(1, &rtv, nullptr);
    if (rtv) {
        ID3D11Resource* res = nullptr;
        rtv->GetResource(&res);
        ID3D11Texture2D* tex = nullptr;
        if (res) res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&tex));
        if (tex) {
            D3D11_TEXTURE2D_DESC d = {};
            tex->GetDesc(&d);
            w = d.Width; h = d.Height; fmt = unsigned(d.Format);
            tex->Release();
        }
        if (res) res->Release();
        rtv->Release();
    }
    const uint64_t vs = lookupShaderHash(bindingGet(BindSlot::Vs));
    Log::get().note("hdr: the game's output copy drew vs_%016llX / ps_%016llX into a %ux%u format %u target, not ED-UP's copy replacement: "
                    "UI white does not reach the game's 2D interface on this screen (%u such shader(s) so far)",
                    static_cast<unsigned long long>(vs), static_cast<unsigned long long>(hash), w, h, fmt, seenCount);
}

bool hdrOutputNitsBind(ID3D11DeviceContext* ctx, ID3D11Buffer** saved, bool outputCopy) {
    *saved = nullptr;
    if (!ctx || !g.nitsCb) return false;
    void* ps = bindingGet(BindSlot::Ps);
    // The game's output copy (the flat runtime says which draw it is, once a frame): the shader actually bound decides, not the
    // shadow. With flat AA on, the copy's draw scope resolves before the game's issue and the shadow stopped naming the copy's
    // pixel shader (flight 2026-11-18 03:45: 0 final-copy binds with AA on, one per tone draw with it off).
    // The tone draw as well (2026-11-23): with flat AA on its draw scope runs the resolve and the HUD merge first, and the shadow did not name
    // the tone replacement on most frames, which then drew with the nits compiled at attach (28% darker with AA on at the live auto white).
    if (outputCopy && ps != g.copyPs && ps != g.tonePs && ps != g.toneNoBloomPs && ps != g.toneMapPs && ps != g.toneShopPs) {
        ID3D11PixelShader* bound = nullptr;
        ctx->PSGetShader(&bound, nullptr, nullptr);
        if (bound) bound->Release();   // identity only; the context keeps its own reference
        if (bound == g.copyPs || bound == g.tonePs || bound == g.toneNoBloomPs || bound == g.toneMapPs || bound == g.toneShopPs) {
            ps = bound;
            ++g_nitsBinds.copyByContext;
        } else {
            ++g_nitsBinds.copyOther;
            noteForeignOutputCopy(ctx, bound);
        }
    }
    if (!ps || (ps != g.tonePs && ps != g.toneNoBloomPs && ps != g.toneMapPs && ps != g.toneShopPs && ps != g.copyPs)) return false;
    if (ps == g.copyPs && !outputCopy && g.backBuffer) {
        // Not named by the flat runtime: the output copy all the same when it draws into the swapchain's backbuffer.
        ID3D11RenderTargetView* rtv = nullptr;
        ctx->OMGetRenderTargets(1, &rtv, nullptr);
        if (rtv) {
            ID3D11Resource* res = nullptr;
            rtv->GetResource(&res);
            if (res) {
                if (res == g.backBuffer) {
                    outputCopy = true;
                    ++g_nitsBinds.copyByTarget;
                }
                res->Release();
            }
            rtv->Release();
        }
    }
    if (ps == g.copyPs && !outputCopy) {
        ++g_nitsBinds.copyIdentity;   // not the output copy: left unbound, so the replacement copies as the game's shader did
        return false;
    }
    ++(ps == g.copyPs ? g_nitsBinds.copy : ps == g.tonePs ? g_nitsBinds.tone : ps == g.toneMapPs ? g_nitsBinds.toneMap : ps == g.toneShopPs ? g_nitsBinds.toneShop : g_nitsBinds.toneNoBloom);
    ctx->PSGetConstantBuffers(kNitsSlot, 1, saved);
    // The cockpit HUD's own tone re-issue (fix.ui_quality's HUD layer) reads the HUD's buffer: the same nits and its cap.
    const bool hudTone = ps != g.copyPs && ps != g.toneMapPs && ps != g.toneShopPs && g.nitsHudCb && g.hudPeak > 0.0f && uiLayerHudToneStep();
    if (hudTone) ++g_nitsBinds.hudTone;
    // MapTone (ps 9270C355389DA302) is also used by the spinning-ship loading screen (census 2026-12-11): only apply HDR map tone when
    // a map (Galaxy 6, System 7, Orrery 8) is open. Outside a map, run vanilla SDR curve so the loading hologram keeps its orange colour.
    bool mapSdr = false;
    if (ps == g.toneMapPs && g.nitsMapSdrCb) {
        mapSdr = !isMapGuiFocus() || ((g.mapFocus == 7u || g.mapFocus == 8u) && g.systemMapMode == 1);
        if (mapSdr) ++g_nitsBinds.toneMapSdr;
    }
    ID3D11Buffer* nits = hudTone ? g.nitsHudCb : mapSdr ? g.nitsMapSdrCb : g.nitsCb;
    ctx->PSSetConstantBuffers(kNitsSlot, 1, &nits);
    if (g.scene.on && !hudTone && g.scene.uav && ps != g.copyPs && ps != g.toneMapPs) {
        // Beside the tone target, at u1 (one render target, so slot 1 is free), as ED-UP's own bind: the flat runtime's OM hook passes it through.
        ID3D11RenderTargetView* rtv = nullptr;
        ctx->OMGetRenderTargets(1, &rtv, nullptr);
        if (rtv) {
            ID3D11Resource* res = nullptr;
            rtv->GetResource(&res);
            D3D11_TEXTURE2D_DESC td = {};
            if (res) {
                if (ID3D11Texture2D* t = static_cast<ID3D11Texture2D*>(res)) t->GetDesc(&td);
                res->Release();
            }
            rtv->Release();
            g.scene.pixels = uint64_t(td.Width) * td.Height;
            ID3D11UnorderedAccessView* uav = g.scene.uav;
            const UINT keep = UINT(-1);
            FlatComputeInternalScope internal;
            ctx->OMSetRenderTargetsAndUnorderedAccessViews(D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL, nullptr, nullptr, 1, 1, &uav, &keep);
            g_sceneUavBound = true;
            ++g.scene.frames;
        }
    }
    return true;
}

// ---- the game window's size (2026-11-30) ----
// A window moved to a display of another size (or resized) makes the game re-create its tone target at the new size BEFORE it calls
// ResizeBuffers, so the learning that ResizeBuffers or the tone draw would start comes one target too late: the target is made 8-bit and
// the game keeps it until its next resize (edvr_gfx_20261130_071848: 2560x1440 stayed SDR). A thread hook on the window's own thread sees
// WM_WINDOWPOSCHANGING, sent before the size changes and so before the game can react, and starts the learning there: every candidate
// widens until the tone shader draws into a wide target again (noteToneDraw ends it, as for any other new shape). A size the session has
// learned ends it at that first draw, so a resize to a known size costs a frame's candidates at most.
HHOOK g_sizeHook = nullptr;          // the WH_CALLWNDPROC hook on the game window's thread (render thread installs and removes it)
std::atomic<HWND> g_sizeHookWindow{nullptr};

// Starts a resize's learning (see g_resizeLearning). False when the HDR output is off, widening is not Auto, or one is running.
bool startResizeLearning() {
    if (!g.on) return false;
    std::lock_guard<std::mutex> lock(g_wideMutex);
    if (g.widenMode != rules::WidenMode::Auto || g_resizeLearning.load(std::memory_order_relaxed)) return false;
    g_toneLearning = true;
    g_resizeOldShape = g_lastToneShape;
    g_resizeStartMs = GetTickCount64();
    g_resizeLearning.store(true, std::memory_order_relaxed);
    return true;
}

LRESULT CALLBACK windowSizeHook(int code, WPARAM wParam, LPARAM lParam) {
    if (code == HC_ACTION && lParam) {
        const CWPSTRUCT* m = reinterpret_cast<const CWPSTRUCT*>(lParam);
        if (m->message == WM_WINDOWPOSCHANGING && m->lParam && m->hwnd == g_sizeHookWindow.load(std::memory_order_relaxed)) {
            const WINDOWPOS* wp = reinterpret_cast<const WINDOWPOS*>(m->lParam);
            RECT r = {};
            if (!(wp->flags & SWP_NOSIZE) && GetWindowRect(m->hwnd, &r) && (wp->cx != r.right - r.left || wp->cy != r.bottom - r.top)) {
                if (startResizeLearning())
                    Log::get().note("hdr: the game window is resizing (%ldx%ld -> %dx%d): every candidate widens until the tone shader draws "
                                    "into a wide target again, so the game's re-created tone target is wide",
                                    r.right - r.left, r.bottom - r.top, wp->cx, wp->cy);
            }
        }
    }
    return CallNextHookEx(nullptr, code, wParam, lParam);
}

void watchWindowSize(HWND window) {
    if (g_sizeHook || !window) return;
    const DWORD thread = GetWindowThreadProcessId(window, nullptr);
    if (!thread) return;
    g_sizeHookWindow.store(window, std::memory_order_relaxed);
    g_sizeHook = SetWindowsHookExW(WH_CALLWNDPROC, &windowSizeHook, nullptr, thread);
    static bool said = false;
    if (!said) {
        said = true;
        if (g_sizeHook)
            Log::get().note("hdr: watching the game window's size (a thread hook on its thread): a resize starts the tone-target learning before "
                            "the game re-creates its targets");
        else
            Log::get().note("hdr: could not watch the game window's size (SetWindowsHookEx error %lu): a resize to a new size can leave the "
                            "tone target 8-bit until the next resize", GetLastError());
    }
}

void unwatchWindowSize() {
    if (g_sizeHook) UnhookWindowsHookEx(g_sizeHook);
    g_sizeHook = nullptr;
    g_sizeHookWindow.store(nullptr, std::memory_order_relaxed);
}

void hdrOutputNitsRestore(ID3D11DeviceContext* ctx, ID3D11Buffer* saved) {
    if (ctx && g_sceneUavBound) {
        g_sceneUavBound = false;
        ID3D11UnorderedAccessView* none = nullptr;
        const UINT keep = UINT(-1);
        FlatComputeInternalScope internal;
        ctx->OMSetRenderTargetsAndUnorderedAccessViews(D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL, nullptr, nullptr, 1, 1, &none, &keep);
    }
    if (ctx) ctx->PSSetConstantBuffers(kNitsSlot, 1, &saved);
    if (saved) saved->Release();
}

void hdrOutputBeforePresent(IDXGISwapChain* swapChain, ID3D11DeviceContext* context) {
    if (g.on) reportWideTextures();
    if (g.on && swapChain && !g_gameWindow.load(std::memory_order_relaxed)) {
        DXGI_SWAP_CHAIN_DESC d = {};
        if (SUCCEEDED(swapChain->GetDesc(&d)) && d.OutputWindow) {
            g_gameWindow.store(d.OutputWindow, std::memory_order_release);
            // The launch check read one display; the window may have opened on another. HDR stays on for the session (the swapchain is
            // made): on an SDR display macOS shows it without headroom. Said once, with what to do.
            const HMONITOR now = MonitorFromWindow(d.OutputWindow, MONITOR_DEFAULTTONEAREST);
            if (g_launchMonitor && now != g_launchMonitor)
                Log::get().note("hdr: the game's window is on another display than the one the launch check read; HDR output was decided "
                                "for that one. If this display is SDR, or the other was, restart the game with the window where it will be "
                                "played (Elite's Monitor setting decides where it opens).");
        }
    }
    if (g.on && !g_sizeHook && g.widenMode == rules::WidenMode::Auto) watchWindowSize(g_gameWindow.load(std::memory_order_acquire));
    if (!g.on || g.encodeFailed || g.shadersFailed || !swapChain || !context) return;
    prepareDomain(swapChain);
    sendHdrMetadata(swapChain, context);
    if (!ensureBackBuffer(swapChain) || !g.backWidth || !g.backHeight) return;
    // Timed for the flat census (flat_cpu.h "GPU hdr output"); a no-op off the flat runtime's owner thread.
    if (runtimeFlatProfile()) flatRuntimeHdrSpanBegin();
    const bool inPlace = encodeInPlace(context);
    const bool encoded = inPlace || encodeByDraw(context);
    if (runtimeFlatProfile()) flatRuntimeHdrSpanEnd();
    // After this frame's encode, so a whole frame (tone, copy, encode) uses one white; the next frame starts with the new one.
    refreshSettings(context);
    refreshAutoWhite(context);
    refreshMapWhite(context);
    sceneLightTick(context);
    {
        const uint64_t now = GetTickCount64();
        if (!g_nitsBinds.sinceMs) g_nitsBinds.sinceMs = now;
        if (now - g_nitsBinds.sinceMs >= 30000) {
            Log::get().note("hdr: live nits over %.0f s: bound for %llu tone, %llu tone (no bloom), %llu map tone (%llu SDR), %llu shop preview tone and %llu final-copy draws (%llu of them "
                            "found by the bound shader where the binding shadow missed; %llu output copies drew a shader that is not ED-UP's "
                            "copy; %llu other draws of the copy replacement left unscaled; %llu output copies known by their target, the "
                            "backbuffer; %llu of the tone draws were the cockpit HUD's re-issue, with its cap, advanced.hdr_hud_peak). A tone replacement drawn without them uses the "
                            "values compiled at attach; final-copy 0 while the game draws means its scene-to-UI scale (hdr_scene_nits / "
                            "hdr_ui_nits) is not applied.",
                            double(now - g_nitsBinds.sinceMs) / 1000.0, (unsigned long long)g_nitsBinds.tone,
                            (unsigned long long)g_nitsBinds.toneNoBloom, (unsigned long long)g_nitsBinds.toneMap,
                            (unsigned long long)g_nitsBinds.toneMapSdr,
                            (unsigned long long)g_nitsBinds.toneShop,
                            (unsigned long long)g_nitsBinds.copy,
                            (unsigned long long)g_nitsBinds.copyByContext, (unsigned long long)g_nitsBinds.copyOther,
                            (unsigned long long)g_nitsBinds.copyIdentity, (unsigned long long)g_nitsBinds.copyByTarget,
                            (unsigned long long)g_nitsBinds.hudTone);
            g_nitsBinds = NitsBindCounts{};
            g_nitsBinds.sinceMs = now;
        }
    }
    if (inPlace) drawCalibration(context);
    if (!encoded) {
        g.encodeFailed = true;
        Log::get().note("hdr: neither output path could run (%ux%u); the frame is presented "
                        "as drawn and this is said once", g.backWidth, g.backHeight);
        return;
    }
    if (++g.passes <= kPassNotes)
        Log::get().note("hdr: output transform #%u applied %ux%u %s (display-referred -> %s)",
                        g.passes, g.backWidth, g.backHeight,
                        inPlace ? "in place" : "by copy and draw",
                        g.effectivePq ? "PQ BT.2020" : "linear scRGB");
    if (g.passes == kPassNotes)
        Log::get().note("hdr: the output transform is running every frame and goes quiet "
                        "here");
}

void hdrOutputShutdown() {
    unwatchWindowSize();
    releaseBackBuffer();
    if (g.tonePs) { g.tonePs->Release(); g.tonePs = nullptr; }
    if (g.toneNoBloomPs) { g.toneNoBloomPs->Release(); g.toneNoBloomPs = nullptr; }
    if (g.toneMapPs) { g.toneMapPs->Release(); g.toneMapPs = nullptr; }
    if (g.toneShopPs) { g.toneShopPs->Release(); g.toneShopPs = nullptr; }
    if (g.copyPs) { g.copyPs->Release(); g.copyPs = nullptr; }
    if (g.nitsCb) { g.nitsCb->Release(); g.nitsCb = nullptr; }
    if (g.nitsHudCb) { g.nitsHudCb->Release(); g.nitsHudCb = nullptr; }
    if (g.nitsMapSdrCb) { g.nitsMapSdrCb->Release(); g.nitsMapSdrCb = nullptr; }
    if (g.scene.uav) { g.scene.uav->Release(); g.scene.uav = nullptr; }
    if (g.scene.buf) { g.scene.buf->Release(); g.scene.buf = nullptr; }
    if (g.scene.stage) { g.scene.stage->Release(); g.scene.stage = nullptr; }
    g.scene.on = g.scene.pending = false;
    g_edrStop.store(true, std::memory_order_relaxed);
    if (g.calibCs) { g.calibCs->Release(); g.calibCs = nullptr; }
    if (g.calibCb) { g.calibCb->Release(); g.calibCb = nullptr; }
    releaseProbe();
    releaseSdrProbe();
    if (g.encodeCs) { g.encodeCs->Release(); g.encodeCs = nullptr; }
    if (g.drawVs) { g.drawVs->Release(); g.drawVs = nullptr; }
    if (g.drawPs) { g.drawPs->Release(); g.drawPs = nullptr; }
    if (g.drawBlend) { g.drawBlend->Release(); g.drawBlend = nullptr; }
    if (g.drawDepth) { g.drawDepth->Release(); g.drawDepth = nullptr; }
    if (g.drawRaster) { g.drawRaster->Release(); g.drawRaster = nullptr; }
    g.device = nullptr;
    g.domainDirty = true;
}

}  // namespace edvr
