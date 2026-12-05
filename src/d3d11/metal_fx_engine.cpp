// metal_fx_engine.cpp -- see metal_fx_engine.h for what this is and why it
// exists. All of it is the DXMT extension interface: a QueryInterface, one
// capability query, and one call. There is no Metal here.
#include <cstdio>
#include "metal_fx_engine.h"

#include <d3d11.h>

#include <cstdint>
#include <cstring>

#include "../common/log.h"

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
    bool queried = false;
    bool have = false;            // ext is a usable ContextExt1, not just a reference
    const char *reason = "";
};

// Renderer state: deliberately leaked, one per owner thread, never released.
// Releasing a COM reference under the DLL loader lock is how this file's kind
// of code crashes a process that is already on its way out (the same rule the
// resolver's own State, flat_mono_resolve.cpp:100, states) -- and the cached
// answer is a property of the driver, valid until the process ends, so there
// is nothing to reclaim. A different context drops its own reference from the
// owner thread when it re-queries.
Cached &cached() { return *new Cached; }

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
            Log::get().note("MFX: DXMT temporal interface unavailable (%s); fix.temporal_aa = mfx is inert on this "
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
                 uint32_t outH, float jx, float jy, bool reset, const char **why, bool hdr) {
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
    // MetalFX 4 when fix.metalfx_version asks for it and the fork's DXMT has it. A change of version is a reset: the other
    // generation's scaler (DXMT caches both) holds history from whenever it last ran.
    const uint32_t wanted = g_mfxVersionWanted.load(std::memory_order_relaxed) == 4u ? 4u : 3u;
    static uint32_t s_lastVersion = 0;
    static const char *s_mfx4Refused = nullptr;   // why MetalFX 4 is not used, once known for this session
    uint32_t used = 3;
    if (wanted == 4u && !s_mfx4Refused) {
        mfx::ContextExt3 *ext3 = nullptr;
        BOOL have4 = FALSE;
        if (FAILED(ext->QueryInterface(mfx::kIidContextExt3, reinterpret_cast<void **>(&ext3))) || !ext3) {
            s_mfx4Refused = "this DXMT has no MetalFX 4 interface (IMTLD3D11ContextExt3; the fork's metalfx4 build has it)";
        } else if (FAILED(ext3->CheckFeatureSupport(mfx::Feature::MetalFxTemporalScalerMetal4, &have4, sizeof(have4))) ||
                   !have4) {
            s_mfx4Refused = "DXMT says MetalFX 4 is unavailable on this GPU or macOS";
        } else {
            if (s_lastVersion != 4u) desc.InReset = TRUE;
            const HRESULT hr = ext3->TemporalUpscaleEx(&desc, mfx::kFxGenerationMetal4);
            if (SUCCEEDED(hr)) {
                used = 4;
            } else {
                static char why4[96];
                std::snprintf(why4, sizeof(why4), "DXMT refused the MetalFX 4 request (hr=0x%08lx)",
                              static_cast<unsigned long>(hr));
                s_mfx4Refused = why4;
            }
        }
        if (ext3) ext3->Release();
        if (s_mfx4Refused)
            Log::get().note("MFX: MetalFX 4 asked for (fix.metalfx_version = 4), not used: %s; MetalFX 3 runs instead",
                            s_mfx4Refused);
    }
    if (used == 3u) {
        if (s_lastVersion != 3u && s_lastVersion != 0u) desc.InReset = TRUE;
        ext->TemporalUpscale(&desc);
    }
    if (used != s_lastVersion) {
        Log::get().note("MFX: dispatching %s, MetalFX generation = %u", used == 4u ? "TemporalUpscaleEx" : "TemporalUpscale",
                        used);
        s_lastVersion = used;
    }
    if (wanted == 3u) s_mfx4Refused = nullptr;   // asking for 4 again tries again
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

} // namespace edvr