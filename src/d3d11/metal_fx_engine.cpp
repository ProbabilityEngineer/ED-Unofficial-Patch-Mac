// metal_fx_engine.cpp -- see metal_fx_engine.h for what this is and why it
// exists. All of it is the DXMT extension interface: a QueryInterface, one
// capability query, and one call. There is no Metal here.
#include "metal_fx_engine.h"

#include <d3d11.h>
#include <dxgi.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "../common/config.h"
#include "../common/log.h"
#include "flat_mono_resolve.h"

namespace edvr {
namespace {

// The extension pointer, per device context. Queried once and cached; the
// answer cannot change while the process lives, because it is a property of
// the driver behind the context and the device is not recreated under us. A
// different context (a recreated device) drops the old reference here, from
// the owner thread. A refusal is cached too -- it is a property of the
// driver, not of the frame -- and `have` is what says the cached reference is
// usable, never the pointer alone.
struct Cached {
    ID3D11DeviceContext *context = nullptr;
    void *ext = nullptr;          // mfx::ContextExt1*, an AddRef'd reference
    void *ext3 = nullptr;         // mfx::ContextExt3*, optional AddRef'd reference for MetalFX 4
    void *ext4 = nullptr;         // mfx::ContextExt4*, optional AddRef'd reference for reactive mask
    bool queried = false;
    bool have = false;            // ext is a usable ContextExt1, not just a reference
    bool queried4 = false;
    bool have4 = false;           // ext3 is a usable ContextExt3 and MetalFX 4 is supported
    bool queriedExt4 = false;
    bool queriedGpu = false;
    bool isM5Plus = false;        // true when DXGI adapter is "Apple M5" or newer
    char gpuName[64] = {};
    const char *reason = "";
    const char *reason4 = nullptr;
};

// Detects Apple M5 and newer from DXMT's DXGI adapter description (which carries Metal's [device name], e.g.
// "Apple M4 Max", "Apple M5 Pro"). Used by auto mode so M1-M4 stay on MetalFX 3 while M5+ use MetalFX 4's neural scaler.
bool queryAdapterIsAppleM5OrNewer(ID3D11DeviceContext *ctx, char *nameOut, size_t nameCap) {
    if (nameOut && nameCap) nameOut[0] = '\0';
    if (!ctx) return false;
    ID3D11Device *dev = nullptr;
    ctx->GetDevice(&dev);
    if (!dev) return false;
    IDXGIDevice *dxgiDev = nullptr;
    const HRESULT hrDev = dev->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void **>(&dxgiDev));
    dev->Release();
    if (FAILED(hrDev) || !dxgiDev) return false;
    IDXGIAdapter *adapter = nullptr;
    const HRESULT hrAd = dxgiDev->GetAdapter(&adapter);
    dxgiDev->Release();
    if (FAILED(hrAd) || !adapter) return false;
    DXGI_ADAPTER_DESC desc{};
    const HRESULT hrDesc = adapter->GetDesc(&desc);
    adapter->Release();
    if (FAILED(hrDesc)) return false;

    char ascii[128] = {};
    size_t n = 0;
    for (; n + 1 < sizeof(ascii) && n < 128 && desc.Description[n] != 0; ++n) {
        const wchar_t ch = desc.Description[n];
        ascii[n] = (ch >= 32 && ch < 127) ? static_cast<char>(ch) : '?';
    }
    ascii[n] = '\0';
    if (nameOut && nameCap) std::snprintf(nameOut, nameCap, "%s", ascii);

    const char *p = std::strstr(ascii, "Apple M");
    if (!p) return false;
    p += 7;
    if (*p < '0' || *p > '9') return false;
    unsigned gen = 0;
    while (*p >= '0' && *p <= '9') {
        gen = gen * 10u + static_cast<unsigned>(*p - '0');
        ++p;
    }
    return gen >= 5u;
}

// Renderer state: deliberately leaked, one per owner thread, never released.
// Releasing a COM reference under the DLL loader lock is how this file's kind
// of code crashes a process that is already on its way out (the same rule the
// resolver's own State, flat_mono_resolve.cpp:100, states) -- and the cached
// answer is a property of the driver, valid until the process ends, so there
// is nothing to reclaim. A different context drops its own reference from the
// owner thread when it re-queries.
Cached &cached() {
    static Cached &c = *new Cached;
    return c;
}

// The HDR route's fixed exposure (2026-11-21): a 1x1 R16_FLOAT texture holding 1.0, made once on the context's device and, like
// Cached, never released. flat's input is the game's pre-tonemap radiance, which its own tone pass exposes later, so MetalFX is
// told exposure 1.0 instead of computing one: MetalFX's automatic exposure (DXMT's overlay read "Exposure Auto 8.95") dimmed the
// stars and some holograms against AA off and FSR, as NVIDIA's did on this route (design-flat-temporal-aa section 106).
// Null when it could not be made; the caller then keeps automatic exposure, as before.
ID3D11Texture2D *unitExposure(ID3D11DeviceContext *ctx) {
    static ID3D11Device *madeFor = nullptr;
    static ID3D11Texture2D *tex = nullptr;
    ID3D11Device *dev = nullptr;
    ctx->GetDevice(&dev);
    if (!dev) return nullptr;
    if (dev != madeFor) {
        tex = nullptr;   // a recreated device: its old texture is not usable on this one (leaked, as above)
        D3D11_TEXTURE2D_DESC d{};
        d.Width = d.Height = 1;
        d.MipLevels = d.ArraySize = 1;
        d.Format = DXGI_FORMAT_R16_FLOAT;
        d.SampleDesc.Count = 1;
        d.Usage = D3D11_USAGE_IMMUTABLE;
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        const uint16_t one = 0x3C00;   // 1.0 as a half
        D3D11_SUBRESOURCE_DATA init{&one, sizeof(one), 0};
        if (FAILED(dev->CreateTexture2D(&d, &init, &tex))) tex = nullptr;
        madeFor = dev;
        Log::get().note("MFX: the HDR route's exposure is a fixed 1.0 (a 1x1 texture, automatic exposure off)%s.",
                        tex ? "" : " -- the texture could not be made, so MetalFX keeps its automatic exposure");
    }
    dev->Release();
    return tex;
}

// Said once a session, so a refusal is visible without a flight's log being a
// wall of the same line.
bool g_saidInterface = false, g_saidSupported = false;
constexpr uint32_t kLogCap = 4;
uint32_t g_unsupportedLogged = 0;

void sayUnavailable(const char *what, const char *reason) {
    if (g_unsupportedLogged < kLogCap && reason && *reason) {
        ++g_unsupportedLogged;
        Log::get().note("MFX: %s: %s", what, reason);
    }
}

// Said once a session, so the dispatch proof below is logged once.
bool g_saidGeneration = false;

// The one-time query. Returns the cached extension or null, and sets *why on
// every path that did not get one. A failed QI is the load-bearing refusal:
// it is how a non-DXMT D3D11 (WARP, NVIDIA, AMD, the game's own) says no, and
// it is a normal outcome here, not an error.
mfx::ContextExt1 *extension(ID3D11DeviceContext *ctx, const char **why) {
    if (why) *why = nullptr;
    if (!ctx) {
        if (why) *why = "flat-mfx-no-context";
        sayUnavailable("no immediate context", *why);
        return nullptr;
    }
    Cached &c = cached();
    if (c.queried && c.context == ctx) {
        if (!c.have && why) *why = c.reason;
        return c.have ? static_cast<mfx::ContextExt1 *>(c.ext) : nullptr;
    }
    // A different context (a device recreated, or a second one): drop the old
    // references from the owner thread and ask again.
    if (c.ext4) {
        static_cast<mfx::ContextExt4 *>(c.ext4)->Release();
        c.ext4 = nullptr;
    }
    if (c.ext3) {
        static_cast<mfx::ContextExt3 *>(c.ext3)->Release();
        c.ext3 = nullptr;
    }
    if (c.ext) {
        static_cast<mfx::ContextExt1 *>(c.ext)->Release();
        c.ext = nullptr;
    }
    c = Cached{};
    c.context = ctx;
    c.queried = true;

    mfx::ContextExt *base = nullptr;
    // REFIID is `const IID&` and IID is GUID, so the constant binds directly:
    // no cast, and nothing to get wrong about the cast.
    if (FAILED(ctx->QueryInterface(mfx::kIidContextExt, reinterpret_cast<void **>(&base))) || !base) {
        c.reason = "flat-mfx-no-dxmt-context-ext";
        if (why) *why = c.reason;
        if (!g_saidInterface) {
            g_saidInterface = true;
            Log::get().note("MFX: DXMT temporal interface unavailable (%s); performance.temporal_aa = mfx is inert on this "
                            "device. MetalFX is reached through DXMT's own interface, not a vendor extension.",
                            c.reason);
        }
        sayUnavailable("no DXMT temporal interface", c.reason);
        return nullptr;
    }
    mfx::ContextExt1 *ext1 = nullptr;
    if (FAILED(base->QueryInterface(mfx::kIidContextExt1, reinterpret_cast<void **>(&ext1))) || !ext1) {
        base->Release();
        c.reason = "flat-mfx-no-dxmt-context-ext1";
        if (why) *why = c.reason;
        if (!g_saidInterface) {
            g_saidInterface = true;
            Log::get().note("MFX: DXMT temporal interface available, the feature-query interface is not (%s)",
                            c.reason);
        }
        sayUnavailable("no DXMT feature-query interface", c.reason);
        return nullptr;
    }
    base->Release();
    c.ext = ext1;
    if (!g_saidInterface) {
        g_saidInterface = true;
        Log::get().note("MFX: DXMT temporal interface available (IMTLD3D11ContextExt1)");
    }

    // The one real capability question. DXMT answers it from the Metal device
    // ([MTLFXTemporalScalerDescriptor supportsDevice:] behind
    // MTL_FEATURE_METALFX_TEMPORAL_SCALER), not from a device name or a
    // registry key, so this is a real answer on this GPU.
    BOOL supported = FALSE;
    const HRESULT hr = ext1->CheckFeatureSupport(mfx::Feature::MetalFxTemporalScaler, &supported,
                                                 sizeof(supported));
    if (FAILED(hr)) {
        c.reason = "flat-mfx-check-feature-support-failed";
        if (why) *why = c.reason;
        sayUnavailable("DXMT's feature query failed", c.reason);
        return nullptr;
    }
    if (!supported) {
        c.have = false;
        c.reason = "flat-mfx-unsupported";
        if (why) *why = c.reason;
        if (!g_saidSupported) {
            g_saidSupported = true;
            Log::get().note("MFX: DXMT temporal interface available, MetalFX temporal scaler unsupported");
        }
        sayUnavailable("MetalFX temporal scaler unsupported", c.reason);
        return nullptr;
    }
    c.have = true;
    c.reason = "";
    if (!g_saidSupported) {
        g_saidSupported = true;
        Log::get().note("MFX: DXMT temporal interface available, MetalFX temporal scaler supported");
    }
    return ext1;
}

} // namespace

bool mfxAvailable(ID3D11DeviceContext *ctx, const char **why) {
    if (why) *why = nullptr;
    return extension(ctx, why) != nullptr;
}

bool mfxEvaluate(ID3D11DeviceContext *ctx, ID3D11Texture2D *colour, ID3D11Texture2D *depth,
                 ID3D11Texture2D *mv, ID3D11Texture2D *out, uint32_t w, uint32_t h, uint32_t outW,
                 uint32_t outH, float jx, float jy, bool reset, const char **why, bool hdr,
                 ID3D11Texture2D *reactive) {
    if (why) *why = nullptr;
    // Every one of these is refused before the interface is asked, so a
    // malformed frame can never become a partially filled descriptor crossing
    // into DXMT.
    if (!colour || !depth || !mv || !out) {
        if (why) *why = "flat-mfx-missing-resource";
        sayUnavailable("a required resource was null", *why);
        return false;
    }
    if (!w || !h || !outW || !outH) {
        if (why) *why = "flat-mfx-invalid-extent";
        return false;
    }
    // The capability gate runs BEFORE the descriptor is built, so a refused
    // request never becomes a descriptor crossing into DXMT.
    mfx::ContextExt1 *ext = extension(ctx, why);
    if (!ext) return false;

    mfx::TemporalUpscaleDesc desc{};
    // The whole render-size texture is the input content. 0 would mean "full
    // width" to DXMT, which is the same region, but naming it keeps the
    // descriptor honest about the route and leaves the "0" path untested here.
    desc.InputContentWidth = w;
    desc.InputContentHeight = h;
    // The frontend's own reset, not a MetalFX-specific one: the same value
    // fsr3Evaluate and dlaaEvaluate are handed on this frame.
    desc.InReset = reset ? TRUE : FALSE;
    // EDVR's depth is reversed-Z, d = near/z, saturated to [0,1] by the prep
    // kernel. Zero is the near plane, so MetalFX must be told zero is far.
    desc.DepthReversed = TRUE;
    // EDVR's motion vectors are at the render size, as MetalFX expects by
    // default. dxmt's own MV-downscale kernel (MTLFXMVScaleContext) would
    // instead run and rescale, which is the wrong path for these vectors.
    desc.MotionVectorInDisplayRes = FALSE;
    desc.Color = colour;
    desc.Depth = depth;
    desc.MotionVector = mv;
    desc.Output = out;
    // Render pixels, current -> previous, +Y down, both raster phases already
    // removed by the prep kernel (flat_mono_shader_source.h:194). MetalFX
    // converts to pixels by multiplying by these, so 1 is the identity and any
    // other value would rescale vectors that are already in the units it wants.
    desc.MotionVectorScaleX = 1.0f;
    desc.MotionVectorScaleY = 1.0f;
    // EDVR holds no exposure texture (as on the FSR and NGX HDR routes), so
    // the scaler computes exposure itself and ignores an exposure texture
    // entirely -- which is why the field is left null rather than bound to a
    // constant. Not to be confused with the HD route's radiance scale; nothing
    // here is a tonemap.
    desc.PreExposure = 1.0f;
    desc.ExposureTexture = nullptr;
    desc.AutoExposure = FALSE;
    // The HDR route: a fixed exposure of 1.0 (unitExposure), automatic exposure only if that texture could not be made. The LDR copy
    // route keeps what it always had: automatic exposure off and no texture.
    if (hdr) {
        ID3D11Texture2D *unit = unitExposure(ctx);
        desc.ExposureTexture = unit;
        desc.AutoExposure = unit ? FALSE : TRUE;
    }
    desc.JitterOffsetX = mfxJitterOffsetX(jx);
    desc.JitterOffsetY = mfxJitterOffsetY(jy);

    // DXMT closes the current pass, records the call in this chunk's encoder
    // list between EDVR's prep dispatch and its finish dispatch, and encodes
    // MetalFX into the same MTLCommandBuffer with its own hazard and
    // residency tracking (its TemporalUpscale, d3d11_context_impl.cpp:5214).
    // Ordering is its job; EDVR has nothing to do but be in order
    // itself, which it is. No command buffer, no commit, no wait, no fence,
    // no copy: nothing below the call touches the device.
    //
    // The call returns void, and DXMT's implementation fails silently: a null
    // resource is a bare return, an invalid motion-vector format an ERR log
    // and a return (d3d11_context_impl.cpp:5214). EDVR refuses every malformed
    // frame before the interface is asked, but a scaler that fails to create
    // inside DXMT is invisible from here. Dispatch proves the ask went out
    // (the MFX line below), not that the scaler ran; the flight judges that.
    //
    // Said once a session, next to the dispatch and not at initialisation,
    // so it proves a scaler call actually went out this run rather than
    // only that the capability check passed.
    // MetalFX 4 selection (advanced.metalfx_version: 0 = auto, 3 = force 3, 4 = force 4).
    // In auto mode, MetalFX 4 is used only on Apple M5+ when DXMT exposes IMTLD3D11ContextExt3 with Metal 4 support;
    // M1-M4 stay on MetalFX 3 to avoid the extra Metal 4 queue/event overhead where the neural scaler is not active.
    // A change of generation resets history: DXMT caches both scalers, and the other one's history is from whenever it last ran.
    const uint32_t mode = g_mfxVersionMode.load(std::memory_order_relaxed);
    Cached &c = cached();
    if (mode == 0u && !c.queriedGpu) {
        c.queriedGpu = true;
        c.isM5Plus = queryAdapterIsAppleM5OrNewer(ctx, c.gpuName, sizeof(c.gpuName));
    }
    if (reactive && !c.queriedExt4) {
        c.queriedExt4 = true;
        mfx::ContextExt4 *ext4 = nullptr;
        if (SUCCEEDED(ext->QueryInterface(mfx::kIidContextExt4, reinterpret_cast<void **>(&ext4))) && ext4) {
            c.ext4 = ext4;
            Log::get().note("MFX: reactive mask enabled (IMTLD3D11ContextExt4)");
        } else {
            Log::get().note("MFX: reactive mask unavailable (this DXMT lacks IMTLD3D11ContextExt4); continuing without reactive mask");
        }
    }
    const bool want4 = (mode == 4u) || (mode == 0u && c.isM5Plus);
    static uint32_t s_lastVersion = 0;
    static const char *s_mfx4Refused = nullptr;
    static bool s_autoLoggedPreM5 = false;
    static bool s_reactiveRefused3 = false;
    static bool s_reactiveRefused4 = false;
    uint32_t used = 3;
    bool usedReactive = false;
    if (want4 && !s_mfx4Refused) {
        if (!c.queried4) {
            c.queried4 = true;
            mfx::ContextExt3 *ext3 = nullptr;
            BOOL have4 = FALSE;
            if (FAILED(ext->QueryInterface(mfx::kIidContextExt3, reinterpret_cast<void **>(&ext3))) || !ext3) {
                c.reason4 = "this DXMT has no MetalFX 4 interface (IMTLD3D11ContextExt3)";
            } else if (FAILED(ext3->CheckFeatureSupport(mfx::Feature::MetalFxTemporalScalerMetal4, &have4, sizeof(have4))) ||
                       !have4) {
                ext3->Release();
                c.reason4 = "DXMT says MetalFX 4 is unavailable on this GPU or macOS";
            } else {
                c.ext3 = ext3;
                c.have4 = true;
            }
        }
        if (c.have4 && c.ext3) {
            if (s_lastVersion != 4u) desc.InReset = TRUE;
            HRESULT hr = E_FAIL;
            if (c.ext4 && reactive && !s_reactiveRefused4) {
                hr = static_cast<mfx::ContextExt4 *>(c.ext4)->TemporalUpscaleEx2(&desc, mfx::kFxGenerationMetal4, reactive);
                if (SUCCEEDED(hr)) {
                    usedReactive = true;
                } else {
                    s_reactiveRefused4 = true;
                    Log::get().note("MFX: DXMT refused MetalFX 4 reactive-mask request (hr=0x%08lx); retrying MetalFX 4 without reactive mask",
                                    static_cast<unsigned long>(hr));
                    hr = static_cast<mfx::ContextExt3 *>(c.ext3)->TemporalUpscaleEx(&desc, mfx::kFxGenerationMetal4);
                }
            } else {
                hr = static_cast<mfx::ContextExt3 *>(c.ext3)->TemporalUpscaleEx(&desc, mfx::kFxGenerationMetal4);
            }
            if (SUCCEEDED(hr)) {
                used = 4;
            } else {
                static char why4[96];
                std::snprintf(why4, sizeof(why4), "DXMT refused the MetalFX 4 request (hr=0x%08lx)",
                              static_cast<unsigned long>(hr));
                s_mfx4Refused = why4;
            }
        } else {
            s_mfx4Refused = c.reason4 ? c.reason4 : "MetalFX 4 unavailable";
        }
        if (s_mfx4Refused)
            Log::get().note("MFX: MetalFX 4 %s, not used: %s; MetalFX 3 runs instead",
                            mode == 4u ? "forced (advanced.metalfx_version = 4)" : "eligible (auto, M5+)", s_mfx4Refused);
    }
    if (used == 3u) {
        if (mode == 0u && !c.isM5Plus && !s_autoLoggedPreM5) {
            s_autoLoggedPreM5 = true;
            Log::get().note("MFX: auto generation selected MetalFX 3 (GPU '%s' is pre-M5; set advanced.metalfx_version = 4 to override)",
                            c.gpuName[0] ? c.gpuName : "unknown");
        }
        if (s_lastVersion != 3u && s_lastVersion != 0u) desc.InReset = TRUE;
        if (c.ext4 && reactive && !s_reactiveRefused3) {
            const HRESULT hr = static_cast<mfx::ContextExt4 *>(c.ext4)->TemporalUpscaleEx2(
                &desc, mfx::kFxGenerationMetal3, reactive);
            if (SUCCEEDED(hr)) {
                usedReactive = true;
            } else {
                s_reactiveRefused3 = true;
                Log::get().note("MFX: DXMT refused MetalFX 3 reactive-mask request (hr=0x%08lx); falling back to TemporalUpscale without reactive mask",
                                static_cast<unsigned long>(hr));
                ext->TemporalUpscale(&desc);
            }
        } else {
            ext->TemporalUpscale(&desc);
        }
    }
    if (used != s_lastVersion) {
        g_saidGeneration = true;
        const char *call = usedReactive ? "TemporalUpscaleEx2" : (used == 4u ? "TemporalUpscaleEx" : "TemporalUpscale");
        Log::get().note("MFX: dispatching %s, MetalFX generation = %u, reactive = %s", call, used,
                        usedReactive ? "on" : "off");
        s_lastVersion = used;
    }
    if (!want4) s_mfx4Refused = nullptr;
    return true;
}

bool dxmtFixesPartialWriteMaskDiscard(ID3D11DeviceContext *ctx) {
    static ID3D11DeviceContext *s_context = nullptr;
    static bool s_fixed = false;
    if (!ctx) return false;
    if (ctx == s_context) return s_fixed;
    s_context = ctx;
    s_fixed = false;
    mfx::ContextExt *base = nullptr;
    if (FAILED(ctx->QueryInterface(mfx::kIidContextExt, reinterpret_cast<void **>(&base))) || !base) return false;
    mfx::ContextExt1 *ext1 = nullptr;
    const bool haveExt1 = SUCCEEDED(base->QueryInterface(mfx::kIidContextExt1, reinterpret_cast<void **>(&ext1))) && ext1;
    base->Release();
    if (!haveExt1) return false;
    BOOL fixed = FALSE;
    const HRESULT hr = ext1->CheckFeatureSupport(mfx::Feature::PrivatePartialWriteMaskDiscardFixed, &fixed, sizeof(fixed));
    ext1->Release();
    s_fixed = SUCCEEDED(hr) && fixed;
    return s_fixed;
}

bool dxmtFixesIndexedStreamOutput(ID3D11DeviceContext *ctx) {
    static ID3D11DeviceContext *s_context = nullptr;
    static bool s_fixed = false;
    if (!ctx) return false;
    if (ctx == s_context) return s_fixed;
    s_context = ctx;
    s_fixed = false;
    mfx::ContextExt *base = nullptr;
    if (FAILED(ctx->QueryInterface(mfx::kIidContextExt, reinterpret_cast<void **>(&base))) || !base) return false;
    mfx::ContextExt1 *ext1 = nullptr;
    const bool haveExt1 = SUCCEEDED(base->QueryInterface(mfx::kIidContextExt1, reinterpret_cast<void **>(&ext1))) && ext1;
    base->Release();
    if (!haveExt1) return false;
    BOOL fixed = FALSE;
    const HRESULT hr = ext1->CheckFeatureSupport(mfx::Feature::PrivateIndexedStreamOutputFixed, &fixed, sizeof(fixed));
    ext1->Release();
    s_fixed = SUCCEEDED(hr) && fixed;
    return s_fixed;
}

bool dxmtMapsHdrWithReferenceWhite(ID3D11DeviceContext *ctx) {
    static ID3D11DeviceContext *s_context = nullptr;
    static bool s_maps = false;
    if (!ctx) return false;
    if (ctx == s_context) return s_maps;
    s_context = ctx;
    s_maps = false;
    mfx::ContextExt *base = nullptr;
    if (FAILED(ctx->QueryInterface(mfx::kIidContextExt, reinterpret_cast<void **>(&base))) || !base) return false;
    mfx::ContextExt1 *ext1 = nullptr;
    const bool haveExt1 = SUCCEEDED(base->QueryInterface(mfx::kIidContextExt1, reinterpret_cast<void **>(&ext1))) && ext1;
    base->Release();
    if (!haveExt1) return false;
    BOOL maps = FALSE;
    const HRESULT hr = ext1->CheckFeatureSupport(mfx::Feature::PrivateHdrReferenceWhite, &maps, sizeof(maps));
    ext1->Release();
    s_maps = SUCCEEDED(hr) && maps;
    return s_maps;
}

namespace {

struct FrameInterpState {
    ID3D11DeviceContext *context = nullptr;
    mfx::ContextExt5 *ext5 = nullptr;
    bool queried = false;
    bool supported = false;
    bool loggedAvailable = false;
    bool loggedUnavailable = false;
    bool loggedActive = false;

    bool wasQueued = false;
    bool dynamicPaused = false;
    bool needResumeReset = false;
    float emaMs = 16.67f;
    bool emaInit = false;
    float belowFloorMs = 0.0f;
    float aboveResumeMs = 0.0f;
    int lastMode = -1; // 0 = off, 1 = auto, 2 = on
};

FrameInterpState g_fi;

mfx::ContextExt5 *frameInterpExt5(ID3D11DeviceContext *ctx) {
    if (!ctx) return nullptr;
    if (g_fi.context != ctx) {
        if (g_fi.ext5) {
            g_fi.ext5->Release();
            g_fi.ext5 = nullptr;
        }
        g_fi.context = ctx;
        g_fi.queried = false;
        g_fi.supported = false;
        g_fi.wasQueued = false;
        g_fi.needResumeReset = true;
    }
    if (g_fi.queried) return g_fi.supported ? g_fi.ext5 : nullptr;
    g_fi.queried = true;

    mfx::ContextExt5 *ext5 = nullptr;
    if (FAILED(ctx->QueryInterface(mfx::kIidContextExt5, reinterpret_cast<void **>(&ext5))) || !ext5) {
        if (!g_fi.loggedUnavailable) {
            g_fi.loggedUnavailable = true;
            Log::get().note("MFX FI: unavailable (installed DXMT does not expose IMTLD3D11ContextExt5)");
        }
        return nullptr;
    }
    BOOL ok = FALSE;
    const HRESULT hr = ext5->CheckFeatureSupport(mfx::Feature::MetalFxFrameInterpolator, &ok, sizeof(ok));
    if (FAILED(hr) || !ok) {
        ext5->Release();
        if (!g_fi.loggedUnavailable) {
            g_fi.loggedUnavailable = true;
            Log::get().note("MFX FI: unavailable (MetalFX Frame Interpolator requires macOS 26+ on Apple Silicon)");
        }
        return nullptr;
    }
    g_fi.ext5 = ext5;
    g_fi.supported = true;
    if (!g_fi.loggedAvailable) {
        g_fi.loggedAvailable = true;
        Log::get().note("MFX FI: MetalFX Frame Interpolator available (IMTLD3D11ContextExt5, Metal 3)");
    }
    return g_fi.ext5;
}

int parseFrameInterpMode() {
    const std::string v = Config::get().getString("performance.frame_interpolation", "off");
    if (_stricmp(v.c_str(), "auto") == 0) return 1;
    if (_stricmp(v.c_str(), "on") == 0 || v == "1" || _stricmp(v.c_str(), "true") == 0) return 2;
    return 0;
}

uint32_t parseFrameInterpMinFps() {
    const int v = Config::get().getInt("advanced.frame_interpolation_min_fps", 35);
    return static_cast<uint32_t>(std::clamp(v, 20, 120));
}

} // namespace

void mfxFrameInterpReset() {
    if (g_fi.ext5) {
        g_fi.ext5->QueueFrameInterpolation(nullptr);
        g_fi.ext5->Release();
        g_fi.ext5 = nullptr;
    }
    g_fi.context = nullptr;
    g_fi.queried = false;
    g_fi.supported = false;
    g_fi.wasQueued = false;
    g_fi.dynamicPaused = false;
    g_fi.needResumeReset = true;
    g_fi.emaInit = false;
    g_fi.belowFloorMs = 0.0f;
    g_fi.aboveResumeMs = 0.0f;
}

void mfxFrameInterpTick(ID3D11Device *dev, uint64_t frame, float realFrameMs) {
    if (!dev) return;
    const int mode = parseFrameInterpMode();
    if (mode != g_fi.lastMode) {
        g_fi.lastMode = mode;
        g_fi.dynamicPaused = false;
        g_fi.belowFloorMs = 0.0f;
        g_fi.aboveResumeMs = 0.0f;
        g_fi.needResumeReset = true;
        if (mode == 0) {
            g_fi.loggedActive = false;
        }
    }

    ID3D11DeviceContext *ctx = nullptr;
    dev->GetImmediateContext(&ctx);
    if (!ctx) return;

    if (mode == 0) {
        if (g_fi.wasQueued && g_fi.ext5 && g_fi.context == ctx) {
            g_fi.ext5->QueueFrameInterpolation(nullptr);
            g_fi.wasQueued = false;
        }
        ctx->Release();
        return;
    }

    mfx::ContextExt5 *ext5 = frameInterpExt5(ctx);
    if (!ext5) {
        ctx->Release();
        return;
    }

    // Update smoothed real-frame time (EMA, alpha = 0.1) for dynamic gating.
    const float clampedMs = std::clamp(realFrameMs, 1.0f, 200.0f);
    if (!g_fi.emaInit) {
        g_fi.emaMs = clampedMs;
        g_fi.emaInit = true;
    } else {
        g_fi.emaMs = g_fi.emaMs * 0.9f + clampedMs * 0.1f;
    }

    if (mode == 1) {
        const uint32_t minFps = parseFrameInterpMinFps();
        const uint32_t resumeFps = minFps + 7u;
        const float floorMs = 1000.0f / static_cast<float>(minFps);
        const float resumeMs = 1000.0f / static_cast<float>(resumeFps);
        if (!g_fi.dynamicPaused) {
            if (g_fi.emaMs > floorMs) {
                g_fi.belowFloorMs += clampedMs;
                if (g_fi.belowFloorMs >= 1000.0f) {
                    g_fi.dynamicPaused = true;
                    g_fi.belowFloorMs = 0.0f;
                    g_fi.aboveResumeMs = 0.0f;
                    Log::get().note("MFX FI: auto-paused (base ~%.1f fps < %u fps floor)",
                                    1000.0f / g_fi.emaMs, minFps);
                }
            } else {
                g_fi.belowFloorMs = 0.0f;
            }
        } else {
            if (g_fi.emaMs < resumeMs) {
                g_fi.aboveResumeMs += clampedMs;
                if (g_fi.aboveResumeMs >= 2000.0f) {
                    g_fi.dynamicPaused = false;
                    g_fi.needResumeReset = true;
                    g_fi.aboveResumeMs = 0.0f;
                    g_fi.belowFloorMs = 0.0f;
                    Log::get().note("MFX FI: auto-resumed (base ~%.1f fps >= %u fps)",
                                    1000.0f / g_fi.emaMs, resumeFps);
                }
            } else {
                g_fi.aboveResumeMs = 0.0f;
            }
        }
    } else {
        g_fi.dynamicPaused = false;
    }

    FlatFrameInterpInputs inputs{};
    const bool haveScene = !g_fi.dynamicPaused && flatMonoResolveFrameInterpInputs(frame, &inputs);
    if (!haveScene) {
        if (g_fi.wasQueued) {
            ext5->QueueFrameInterpolation(nullptr);
            g_fi.wasQueued = false;
        }
        g_fi.needResumeReset = true;
        ctx->Release();
        return;
    }

    mfx::FrameInterpDesc desc{};
    desc.InputContentWidth = inputs.renderWidth;
    desc.InputContentHeight = inputs.renderHeight;
    desc.Reset = (inputs.reset || g_fi.needResumeReset) ? TRUE : FALSE;
    desc.DepthReversed = TRUE;
    desc.Depth = inputs.depth;
    desc.MotionVector = inputs.motion;
    desc.UITexture = nullptr;
    desc.UITextureComposited = FALSE;
    desc.MotionVectorScaleX = 1.0f;
    desc.MotionVectorScaleY = 1.0f;
    desc.JitterOffsetX = mfxJitterOffsetX(inputs.jitterX);
    desc.JitterOffsetY = mfxJitterOffsetY(inputs.jitterY);
    const float dtSec = (inputs.deltaMs > 0.5f ? inputs.deltaMs : clampedMs) * 0.001f;
    desc.DeltaTime = std::clamp(dtSec, 0.001f, 0.1f);
    desc.NearPlane = inputs.nearPlane;
    desc.FarPlane = 100000.0f;
    desc.FieldOfView = inputs.fovYDeg;
    desc.AspectRatio = inputs.outputHeight > 0
                           ? static_cast<float>(inputs.outputWidth) / static_cast<float>(inputs.outputHeight)
                           : (16.0f / 9.0f);

    const HRESULT hr = ext5->QueueFrameInterpolation(&desc);
    if (SUCCEEDED(hr)) {
        g_fi.wasQueued = true;
        g_fi.needResumeReset = false;
        if (!g_fi.loggedActive) {
            g_fi.loggedActive = true;
            Log::get().note("MFX FI: active (mode=%s, input=%ux%u, output=%ux%u, min_fps=%u)",
                            mode == 1 ? "auto" : "on", inputs.renderWidth, inputs.renderHeight,
                            inputs.outputWidth, inputs.outputHeight, parseFrameInterpMinFps());
        }
    } else if (g_fi.wasQueued) {
        ext5->QueueFrameInterpolation(nullptr);
        g_fi.wasQueued = false;
    }
    ctx->Release();
}

} // namespace edvr