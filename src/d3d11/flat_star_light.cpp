// visual.star_light_colour: flat_star_light.h says what and why; the rules are flat_star_light_math.h's.
#include "flat_star_light.h"

#include "flat_compute_readback.h"   // FlatComputeInternalScope: EDVR's own copies pass the hooks straight through
#include "flat_deferred_camera.h"    // kFlatDeferredHdrVs/Ps: the sun pair
#include "flat_star_glow_math.h"     // kFlatStarQuadBVs/Ps: the star quad
#include "flat_star_light_math.h"

#include "../common/config.h"
#include "../common/hotkey.h"        // TEMPORARY (diag.dust_light_probe): its keys
#include "../common/log.h"
#include "../common/runtime_profile.h"
#include "journal_watch.h"         // the in-flight test for the ring dust's ambient

#include <windows.h>
#include <d3d11_1.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iterator>
#include <string>
#include <vector>

namespace edvr {

std::atomic<bool> g_starLightLive{false};
std::atomic<void*> g_starLightSunBuffer{nullptr};
std::atomic<void*> g_starLightLightBuffer[kStarLightLightBuffers] = {};
std::atomic<void*> g_starLightDustBuffer{nullptr};
float g_starLightGameLight[3] = {0, 0, 0};   // the game's own light, before the fix (the diagnostic logs it)

namespace {

// Equal visible colour (flat_star_light_math.h equalStrength) is OFF since 2026-11-16 at the user's request: the setting is used as it is
// for every star. Set true to scale it per star by the tint's Oklab chroma again.
constexpr bool kEqualVisibleColour = false;

using Microsoft::WRL::ComPtr;

constexpr unsigned kRow = 40;                 // the light's colour times brightness, in the sun draw's b2 window
constexpr unsigned kReadEveryFrames = 30;     // the star colour is read at most this often (it changes only with the system)
constexpr unsigned kWaitFrames = 3;           // frames between a colour copy and its map

int g_strength = 0;                           // 0..100
uint32_t g_gen = 0;
bool g_genRead = false;

ComPtr<ID3D11Buffer> g_sunBuffer;             // held, so its address cannot be reused by another buffer while it is watched
uint32_t g_rowOffset = kRow * 16u;            // bytes from the buffer's start: the window's first constant * 16 + row 40
void* g_mapped = nullptr;                     // the game's pointer of its current Map of the sun buffer

// The stars seen (a system can show two: Kpelidoog's K star and its M companion). Each write of the light takes the star whose tint
// explains the game's light best (starlight::misfit): the light lies between its source's tint and white at any distance.
constexpr unsigned kMaxStars = 4;
struct Star { float disc[3]; float tint[3]; float peak; };   // peak: the disc colour's largest channel, how bright the star looks
Star g_stars[kMaxStars];
unsigned g_starCount = 0;
bool g_haveTint = false;                      // g_starCount > 0
float g_tint[3] = {1, 1, 1};                  // the last one used (the window line)

// The strength applied to g_tint: the setting, or with kEqualVisibleColour the setting scaled per star.
float strengthNow() {
    const float setting = g_strength / 100.f;
    return kEqualVisibleColour ? starlight::equalStrength(g_tint, setting) : std::fmin(std::fmax(setting, 0.f), 1.f);
}
bool g_havePick = false;                      // a confident choice was made: g_tint is its tint
int g_lastLogged = -1;

// The system's own tint, learned on arrival. Right after a jump the game's light is its star's full, unwhitened tint (every arrival
// flown on 2026-11-15, at 1.7 to 8.7 Ls), and the game picks it by class: a late F star with a G star's disc colour was lit with
// the F tint. So the most saturated light of the first seconds after a jump is the tint used in that system; the prediction from
// the disc colour is the fallback, for a session that starts away from an arrival (at a station).
constexpr ULONGLONG kArrivalMs = 12000;
bool g_arriving = false;                      // a jump was seen (the light went to zero); learning until g_arrivalEnd
ULONGLONG g_arrivalEnd = 0;                   // 0: the first light after the jump has not come yet
bool g_learned = false;
float g_learnedTint[3] = {1, 1, 1};
float g_learnedSat = 0.f;                     // its distance from the game's white (red 1)
// A jump the light does not go dark for (Taygeta from a K star, 2026-11-16: the light went from the K star's straight to Taygeta's, and the
// K tint held there turned the system yellow). The held tint is dropped when the game's light stops fitting it (its colour off the line
// from that tint to white, starlight::misfit) for this many writes in a row; the tint is then predicted from the star in view.
constexpr float kForeignMisfit = 0.15f;
constexpr unsigned kForeignWrites = 60;
unsigned g_foreignWrites = 0;
constexpr ULONGLONG kDarkMs = 2000;             // a light dark this long is a jump (or no star), not a shadow's flicker
ULONGLONG g_darkSince = 0;                     // the first of the current run of zero-light writes (0: lit)
bool g_darkReset = false;                      // that run has reset the tint
bool g_heldValid = false;                      // the learned tint before the dark, kept aside
float g_heldTint[3] = {1, 1, 1};

ComPtr<ID3D11Buffer> g_staging[kMaxStars];    // one read's copies in flight: the star quads of one frame
unsigned g_stagingCount = 0;                  // copies queued this read
unsigned g_stagingAge = 0;
bool g_stagingPending = false;
bool g_readingFrame = false;                  // this frame's star quads are being copied
unsigned g_framesSinceRead = kReadEveryFrames;

uint64_t g_writes = 0, g_tinted = 0;

// The light buffers (flat_star_light.h). Learned from PS t1/t2 of the pixel shaders that read them in the scans of 2026-11-16
// (the ring at Taygeta, an atmospheric planet at 4000 Ls); a write is re-tinted only where a light's colour (byte 0 of each 48 bytes) has
// the colour of the game's light at the last sun write.
constexpr uint64_t kLightReaderPs[] = {
    0x15D1067AC3DBE44Cull, 0x4E4FF61E8A08FC7Eull, 0x6B8C26FAC5558C6Cull, 0x702C3974A260DE14ull, 0x80D2471DFF02654Full,
    0x8717694A527EC745ull, 0x9343961582C81D86ull, 0xD0B9213C1F248335ull, 0xED91F94EC94FA5C2ull,
};
constexpr unsigned kLightStride = 48, kLightMaxBytes = 1024, kLightLookupsPerFrame = 8;
struct LightBuffer { ComPtr<ID3D11Buffer> buffer; uint32_t bytes = 0; void* mapped = nullptr; uint64_t lastUse = 0; uint64_t ps = 0; };
LightBuffer g_light[kStarLightLightBuffers];
unsigned g_lightLookups = 0;
uint64_t g_frameCounter = 0;
bool g_factorValid = false;                   // the last sun write was re-tinted: g_factor took its light to the tinted one
float g_factor[3] = {1, 1, 1};
float g_factorLight[3] = {0, 0, 0};           // that write's light before the fix
uint64_t g_lightMaps = 0, g_lightUpdates = 0, g_lightTinted = 0, g_lightRefused = 0;

void noteFactor(const float* row, const float after[3]) {
    for (int k = 0; k < 3; ++k) {
        if (!(row[k] > 0.f)) { g_factorValid = false; return; }
        g_factor[k] = after[k] / row[k];
        g_factorLight[k] = row[k];
    }
    g_factorValid = true;
}
ULONGLONG g_windowStart = 0;

void setSunBuffer(ID3D11Buffer* b, uint32_t offset) {
    if (g_sunBuffer.Get() != b) {
        g_sunBuffer = b;
        g_mapped = nullptr;
        g_starLightSunBuffer.store(b, std::memory_order_relaxed);
    }
    g_rowOffset = offset;
}

void tint(void* data, uint32_t bytesFromStart, uint32_t windowStart) {
    // `data` holds the buffer's bytes from `windowStart` on; the row sits at g_rowOffset from the buffer's start.
    if (!data || g_rowOffset < windowStart) return;
    float* row = reinterpret_cast<float*>(static_cast<uint8_t*>(data) + (g_rowOffset - windowStart));
    (void)bytesFromStart;
    ++g_writes;
    float light[3];
    std::memcpy(light, row, sizeof(light));
    std::memcpy(g_starLightGameLight, light, sizeof(light));
    if (light[0] == 0.f && light[1] == 0.f && light[2] == 0.f) {
        // No light. A jump keeps it dark for seconds; a planet's shadow (2026-11-16, the Taygeta ring) gives some of the sun writes zero and
        // others the light, so only a light that stays dark for kDarkMs is read as a jump. Until then nothing is reset, and the last lit
        // write's factor stays valid: the ring dust and the light buffers drawn after a zero write keep the tint (2026-11-16: clearing it
        // here flickered the ring dust between white and blue 1-2 times a second in the shadow).
        const ULONGLONG now = GetTickCount64();
        if (!g_darkSince) g_darkSince = now;
        if (!g_darkReset && now - g_darkSince >= kDarkMs) {
            // The jump, or no star: the next system's star must be seen before it tints anything, and its arrival is learned. The tint
            // held so far is kept aside: a light that comes back fitting it (a long shadow, the same system) takes it back.
            g_darkReset = true;
            g_factorValid = false;
            g_heldValid = g_learned;
            std::memcpy(g_heldTint, g_learnedTint, sizeof(g_heldTint));
            g_haveTint = false;
            g_havePick = false;
            g_starCount = 0;
            g_learned = false;
            g_learnedSat = 0.f;
            g_arriving = true;
            g_arrivalEnd = 0;
        }
        return;
    }
    g_darkSince = 0;
    if (g_darkReset) {
        g_darkReset = false;
        if (g_heldValid && starlight::misfit(light, g_heldTint) <= kForeignMisfit) {
            std::memcpy(g_learnedTint, g_heldTint, sizeof(g_learnedTint));
            g_learned = true;
            g_arriving = false;
            Log::get().note("star light: the light came back fitting the tint held before the dark (%.3f,%.3f,%.3f): the same system, kept",
                            g_heldTint[0], g_heldTint[1], g_heldTint[2]);
        }
        g_heldValid = false;
    }
    if (g_arriving && light[0] > 0.f) {
        const ULONGLONG now = GetTickCount64();
        if (!g_arrivalEnd) g_arrivalEnd = now + kArrivalMs;
        const float c[3] = {1.f, light[1] / light[0], light[2] / light[0]};
        const float dg = c[1] - starlight::kWhite[1], db = c[2] - starlight::kWhite[2];
        const float sat = std::sqrt(dg * dg + db * db);
        if (sat > g_learnedSat) { g_learnedSat = sat; std::memcpy(g_learnedTint, c, sizeof(c)); g_learned = true; }
        if (now >= g_arrivalEnd) {
            g_arriving = false;
            if (g_learned)
                Log::get().note("star light: arrival: the game's own tint here is (%.3f,%.3f,%.3f); it is used in this system (the disc colour's prediction is the fallback)",
                                g_learnedTint[0], g_learnedTint[1], g_learnedTint[2]);
        }
    }
    g_factorValid = false;
    if (g_learned && !g_arriving) {
        if (starlight::misfit(light, g_learnedTint) > kForeignMisfit) {
            if (++g_foreignWrites >= kForeignWrites) {
                Log::get().note("star light: the game's light (%.3f,%.3f,%.3f, red 1) no longer fits the tint learned on arrival (%.3f,%.3f,%.3f): "
                                "a jump the light did not go dark for; the tint is predicted from the star in view until the next arrival",
                                1.f, light[1] / light[0], light[2] / light[0], g_learnedTint[0], g_learnedTint[1], g_learnedTint[2]);
                g_learned = false;
                g_learnedSat = 0.f;
                g_havePick = false;
                g_starCount = 0;
                g_haveTint = false;
                g_foreignWrites = 0;
            }
        } else {
            g_foreignWrites = 0;
        }
    }
    if (g_strength <= 0) return;
    if (g_learned) {
        std::memcpy(g_tint, g_learnedTint, sizeof(g_tint));
        starlight::apply(light, g_tint, strengthNow());
        noteFactor(row, light);
        std::memcpy(row, light, sizeof(light));
        ++g_tinted;
        return;
    }
    if (!g_haveTint) return;
    int best = 0;
    float bestFit = 1e30f, second = 1e30f;
    for (unsigned i = 0; i < g_starCount; ++i) {
        const float fit = starlight::misfit(light, g_stars[i].tint);
        if (fit < bestFit) { second = bestFit; bestFit = fit; best = static_cast<int>(i); }
        else if (fit < second) second = fit;
    }
    // A light that fits two stars about equally (a white one, far out, fits every star) keeps the last confident choice: the light is
    // tinted on arrival, so the source is chosen there and held.
    const bool confident = g_starCount < 2 || second - bestFit >= 0.005f;
    if (!confident && g_havePick) {
        // the star whose tint is the held one's (the list is read again every half second, in the frame's draw order)
        float nearest = 1e30f;
        for (unsigned i = 0; i < g_starCount; ++i) {
            const float d = std::fabs(g_stars[i].tint[1] - g_tint[1]) + std::fabs(g_stars[i].tint[2] - g_tint[2]);
            if (d < nearest) { nearest = d; best = static_cast<int>(i); }
        }
    } else if (!confident) {
        // No tinted light has chosen yet (a flight that starts far out, at a station): the star that looks brightest, the system's
        // own (Kpelidoog from Hipparchus Terminal: the K star's disc peaks at 51.9, its M companion's at 0.6).
        float brightest = -1.f;
        for (unsigned i = 0; i < g_starCount; ++i)
            if (g_stars[i].peak > brightest) { brightest = g_stars[i].peak; best = static_cast<int>(i); }
    }
    std::memcpy(g_tint, g_stars[best].tint, sizeof(g_tint));
    if (confident) g_havePick = true;
    if (best != g_lastLogged && g_starCount > 1) {
        g_lastLogged = best;
        Log::get().note("star light: %u stars in view; the light (%.0f,%.0f,%.0f) fits star %d's tint (%.3f,%.3f,%.3f) best (misfit %.3f)",
                        g_starCount, light[0], light[1], light[2], best, g_tint[0], g_tint[1], g_tint[2], bestFit);
    }
    starlight::apply(light, g_tint, strengthNow());
    noteFactor(row, light);
    std::memcpy(row, light, sizeof(light));
    ++g_tinted;
}

// A light buffer write: `data` holds bytes [start, end) of the buffer. Each light's colour that has the game's light colour takes the factor.
void tintLights(void* data, uint32_t start, uint32_t end) {
    if (!data || !g_factorValid || g_strength <= 0) return;
    const float lp = std::fmax(g_factorLight[0], std::fmax(g_factorLight[1], g_factorLight[2]));
    if (!(lp > 0.f)) return;
    bool any = false, refused = false;
    for (uint32_t at = 0; at + 12u <= kLightMaxBytes; at += kLightStride) {
        if (at < start || at + 12u > end) continue;
        float* c = reinterpret_cast<float*>(static_cast<uint8_t*>(data) + (at - start));
        float v[3];
        std::memcpy(v, c, sizeof(v));
        bool ok = true;
        for (int k = 0; k < 3 && ok; ++k) ok = std::isfinite(v[k]) && v[k] > 0.f;
        const float vp = ok ? std::fmax(v[0], std::fmax(v[1], v[2])) : 0.f;
        for (int k = 0; k < 3 && ok; ++k) ok = std::fabs(v[k] / vp - g_factorLight[k] / lp) < 0.02f;
        if (!ok) { refused = true; continue; }
        for (int k = 0; k < 3; ++k) v[k] *= g_factor[k];
        std::memcpy(c, v, sizeof(v));
        any = true;
    }
    if (any) ++g_lightTinted;
    else if (refused) ++g_lightRefused;
}

int lightIndex(const void* res) {
    if (!res) return -1;
    for (unsigned i = 0; i < kStarLightLightBuffers; ++i) if (g_light[i].buffer.Get() == res) return static_cast<int>(i);
    return -1;
}

void learnLightBuffers(ID3D11DeviceContext* ctx, uint64_t ps) {
    if (g_lightLookups >= kLightLookupsPerFrame) return;
    if (std::find(std::begin(kLightReaderPs), std::end(kLightReaderPs), ps) == std::end(kLightReaderPs)) return;
    ++g_lightLookups;
    ID3D11ShaderResourceView* views[2] = {};
    ctx->PSGetShaderResources(1, 2, views);
    for (unsigned s = 0; s < 2; ++s) {
        ID3D11ShaderResourceView* v = views[s];
        if (!v) continue;
        D3D11_SHADER_RESOURCE_VIEW_DESC vd{};
        v->GetDesc(&vd);
        ComPtr<ID3D11Resource> res;
        v->GetResource(&res);
        ComPtr<ID3D11Buffer> b;
        D3D11_BUFFER_DESC d{};
        if ((vd.ViewDimension == D3D11_SRV_DIMENSION_BUFFER || vd.ViewDimension == D3D11_SRV_DIMENSION_BUFFEREX) && res && SUCCEEDED(res.As(&b)))
            b->GetDesc(&d);
        if (b && d.ByteWidth >= 12u && d.ByteWidth <= kLightMaxBytes) {
            const int known = lightIndex(b.Get());
            if (known >= 0) g_light[known].lastUse = g_frameCounter;
            else {
                unsigned slot = 0;   // an empty slot, else the one unused longest
                for (unsigned i = 0; i < kStarLightLightBuffers; ++i) {
                    if (!g_light[i].buffer) { slot = i; break; }
                    if (g_light[i].lastUse < g_light[slot].lastUse) slot = i;
                }
                LightBuffer& lb = g_light[slot];
                lb = LightBuffer{};
                lb.buffer = b;
                lb.bytes = d.ByteWidth;
                lb.lastUse = g_frameCounter;
                lb.ps = ps;
                g_starLightLightBuffer[slot].store(b.Get(), std::memory_order_relaxed);
                Log::get().note("star light: light buffer %u watched (PS t%u of ps %016llX, %u bytes, usage %u, cpu access %u, misc %u)", slot, s + 1,
                                static_cast<unsigned long long>(ps), d.ByteWidth, static_cast<unsigned>(d.Usage), d.CPUAccessFlags, d.MiscFlags);
            }
        }
        v->Release();
    }
}

void dropLightBuffers() {
    for (unsigned i = 0; i < kStarLightLightBuffers; ++i) {
        g_starLightLightBuffer[i].store(nullptr, std::memory_order_relaxed);
        g_light[i] = LightBuffer{};
    }
    g_factorValid = false;
}

void readStar(ID3D11DeviceContext* ctx) {
    if (!g_readingFrame) {
        if (g_stagingPending || g_framesSinceRead < kReadEveryFrames) return;
        g_readingFrame = true;   // this frame's star quads, all of them (up to kMaxStars), make the read
        g_stagingCount = 0;
    }
    if (g_stagingCount >= kMaxStars) return;
    ComPtr<ID3D11DeviceContext1> c1;
    ctx->QueryInterface(IID_PPV_ARGS(&c1));
    ID3D11Buffer* b = nullptr;
    UINT first = 0, num = 0;
    if (c1) c1->PSGetConstantBuffers1(2, 1, &b, &first, &num);
    else ctx->PSGetConstantBuffers(2, 1, &b);
    if (!b) return;
    D3D11_BUFFER_DESC d{};
    b->GetDesc(&d);
    const uint32_t offset = first * 16u;
    if (offset + 16u <= d.ByteWidth) {
        ComPtr<ID3D11Buffer>& slot = g_staging[g_stagingCount];
        if (!slot) {
            ComPtr<ID3D11Device> dev;
            ctx->GetDevice(&dev);
            D3D11_BUFFER_DESC sd{};
            sd.ByteWidth = 16;
            sd.Usage = D3D11_USAGE_STAGING;
            sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            if (dev) dev->CreateBuffer(&sd, nullptr, &slot);
        }
        if (slot) {
            FlatComputeInternalScope internal;
            const D3D11_BOX box{offset, 0, 0, offset + 16u, 1, 1};
            ctx->CopySubresourceRegion(slot.Get(), 0, 0, 0, 0, b, 0, &box);
            ++g_stagingCount;
        }
    }
    b->Release();
}

void finishStar(ID3D11DeviceContext* ctx) {
    if (g_readingFrame) {   // the read frame just ended: its copies are in flight
        g_readingFrame = false;
        g_stagingPending = g_stagingCount > 0;
        g_stagingAge = 0;
        g_framesSinceRead = 0;
        return;
    }
    if (!g_stagingPending || ++g_stagingAge < kWaitFrames) return;
    FlatComputeInternalScope internal;
    Star got[kMaxStars];
    unsigned n = 0;
    for (unsigned i = 0; i < g_stagingCount; ++i) {
        D3D11_MAPPED_SUBRESOURCE m{};
        const HRESULT hr = ctx->Map(g_staging[i].Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING) return;   // all of them next frame
        if (FAILED(hr) || !m.pData) continue;
        float row[4];
        std::memcpy(row, m.pData, sizeof(row));
        ctx->Unmap(g_staging[i].Get(), 0);
        Star st{{row[1], row[2], row[3]}, {0, 0, 0}, std::fmax(row[1], std::fmax(row[2], row[3]))};
        if (!starlight::tintFor(st.disc, st.tint)) continue;
        bool dup = false;   // the same star drawn twice in the frame
        for (unsigned j = 0; j < n && !dup; ++j)
            dup = std::fabs(got[j].disc[0] - st.disc[0]) + std::fabs(got[j].disc[1] - st.disc[1]) + std::fabs(got[j].disc[2] - st.disc[2]) <
                  1e-3f * (st.disc[0] + st.disc[1] + st.disc[2]);
        if (!dup) got[n++] = st;
    }
    g_stagingPending = false;
    if (!n) return;
    bool changed = n != g_starCount;
    for (unsigned i = 0; i < n && !changed; ++i)
        changed = std::fabs(got[i].tint[1] - g_stars[i].tint[1]) + std::fabs(got[i].tint[2] - g_stars[i].tint[2]) > 1e-3f;
    for (unsigned i = 0; i < n; ++i) g_stars[i] = got[i];
    g_starCount = n;
    g_haveTint = true;
    if (changed) {
        g_lastLogged = -1;
        for (unsigned i = 0; i < n; ++i) {
            const float* d = got[i].disc;
            const float peak = std::fmax(d[0], std::fmax(d[1], d[2]));
            Log::get().note("star light: star %u of %u in view: colour (%.3f,%.3f,%.3f) (blue/red %.3f) gives the light tint (%.3f,%.3f,%.3f); strength %d%%",
                            i, n, d[0] / peak, d[1] / peak, d[2] / peak, d[2] / d[0], got[i].tint[0], got[i].tint[1], got[i].tint[2], g_strength);
        }
    }
}

}  // namespace

namespace {

// ---- The ring dust's light (flat_star_light.h) ----
// The ring's dust is drawn by the volume pair 203DF517/EEAAC839 and the ribbon pair B12F7A61/42AC0CAC. The probe showed its light colour is
// row 293 of the shared constants it reads at b1 (made red, the dust went red; rows 26 and 159 did nothing; blanking its ambient cube did
// not change its colour). b1 is rewritten by the game for nearly every draw, so its bytes are kept from each write (the Map hooks), and for
// those two draws only, a copy with row 293 times the sun write's per-channel factor (g_factor) is bound at VS and PS b1. Everywhere
// since 2026-12-02 (in flight only until then, from where the probe was run): on foot at an asteroid-field outpost the asteroids took
// the star's colour through the concourse windows and the dust did not. The row is checked against the game's light colour on every
// draw (within 2%), so a b1 whose row 293 is something else is left as the game's and counted.
constexpr uint64_t kHazeVolumeVs = 0x203DF51758AADC4Dull, kHazeVolumePs = 0xEEAAC839A9F09448ull;
constexpr uint64_t kHazeRibbonVs = 0xB12F7A618E1BDE98ull, kHazeRibbonPs = 0x42AC0CACC9CDF72Bull;
// The asteroid-field dust (2026-12-02): a ray-marched volume, seen through the windows of an asteroid-field outpost. Found by hiding
// shaders by halves at the window (ps alone hidden, the dust went), and its light by making each row of the game's light colour in its
// constant buffers red in turn: PS b1 row 293 turned it red (VS b1 26, 159, 293 and PS b1 26, 159 did nothing). The same row as the ring's.
constexpr uint64_t kHazeFieldVs = 0x4AEC439CEC7FFDCEull, kHazeFieldPs = 0x94106BE6A6ADBF21ull;
constexpr unsigned kHazeRow = 293;
bool g_inFlight = false;
}  // namespace
std::atomic<bool> g_dustRedTest{false};
std::atomic<uint64_t> g_dustTargetPs{0};
namespace {
uint64_t g_hazeBound = 0, g_hazeSkipped = 0, g_hazeRefused = 0;
ComPtr<ID3D11Buffer> g_hazeB1, g_hazeCopy;          // the game's b1 (watched), and the copy bound for the dust
std::vector<uint8_t> g_hazeShadow;                   // b1's bytes at its last write
bool g_hazeShadowOk = false;
void* g_hazeMapped = nullptr;

void hazeWatchB1(ID3D11DeviceContext* ctx) {
    if (g_hazeB1) return;
    ID3D11Buffer* b = nullptr;
    ctx->PSGetConstantBuffers(1, 1, &b);
    if (!b) return;
    D3D11_BUFFER_DESC d{};
    b->GetDesc(&d);
    if (d.ByteWidth >= (kHazeRow + 1u) * 16u) {
        g_hazeB1 = b;
        g_starLightDustBuffer.store(b, std::memory_order_relaxed);
        Log::get().note("star light: ring dust: b1 %p watched (%u bytes, usage %u); its row %u is the dust's light", static_cast<void*>(b), d.ByteWidth,
                        static_cast<unsigned>(d.Usage), kHazeRow);
    }
    b->Release();
}

void hazeDropB1() {
    g_starLightDustBuffer.store(nullptr, std::memory_order_relaxed);
    g_hazeB1.Reset();
    g_hazeShadowOk = false;
    g_hazeMapped = nullptr;
}

// b1 with `edit` applied to the shadow, bound at VS and PS b1 through `copy` (made on first use). False: nothing bound.
template <class Edit>
bool hazeBindCopy(ID3D11DeviceContext* ctx, ComPtr<ID3D11Buffer>& copy, StarLightHazeRestore* r, Edit edit) {
    if (!g_hazeB1 || !g_hazeShadowOk) return false;
    ID3D11Buffer* curPs = nullptr;
    ctx->PSGetConstantBuffers(1, 1, &curPs);
    if (curPs != g_hazeB1.Get()) { if (curPs) curPs->Release(); return false; }   // bound with another buffer (or an offset view): leave it
    if (!copy) {
        ComPtr<ID3D11Device> dev;
        ctx->GetDevice(&dev);
        D3D11_BUFFER_DESC d{};
        d.ByteWidth = static_cast<UINT>((g_hazeShadow.size() + 15u) & ~size_t(15));
        d.Usage = D3D11_USAGE_DYNAMIC;
        d.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (!dev || FAILED(dev->CreateBuffer(&d, nullptr, &copy))) { curPs->Release(); return false; }
    }
    {
        FlatComputeInternalScope internal;
        D3D11_MAPPED_SUBRESOURCE m{};
        if (FAILED(ctx->Map(copy.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m)) || !m.pData) { curPs->Release(); return false; }
        std::memcpy(m.pData, g_hazeShadow.data(), g_hazeShadow.size());
        if (!edit(static_cast<uint8_t*>(m.pData))) { ctx->Unmap(copy.Get(), 0); curPs->Release(); return false; }
        ctx->Unmap(copy.Get(), 0);
    }
    ID3D11Buffer* curVs = nullptr;
    ctx->VSGetConstantBuffers(1, 1, &curVs);
    ID3D11Buffer* mine = copy.Get();
    ctx->PSSetConstantBuffers(1, 1, &mine);
    ctx->VSSetConstantBuffers(1, 1, &mine);
    r->bound = true; r->ps = curPs; r->vs = curVs;
    return true;
}

// ---- TEMPORARY (diag.dust_light_probe, 2026-12-02): where the asteroid-field dust takes its light colour ----
// The dust seen through an asteroid-field outpost's windows is a ray-marched volume, ps 94106BE6A6ADBF21 / vs 4AEC439CEC7FFDCE (the dust
// hunt, 10:16), not the ring dust: its light is not b1 row 293. Scan: at its first draw, every constant buffer bound to its VS and PS (slots
// 0..13, with the bound view's offset) is copied and read back; every row whose colour is the game's light colour (the sun write's, before
// the fix; within 0.6%, else within 3%) is a candidate. Probe: half of the candidates are made pure red on that draw only (copies bound for
// the draw, the game's buffers put back after): Ctrl+F9 the dust went red, Ctrl+F11 it did not; halving to one. Ctrl+F12 scans again.
namespace lp {
constexpr uint64_t kPs = 0x94106BE6A6ADBF21ull;   // the dust volume: the probe's target unless the hunt hands it another
uint64_t g_ps = kPs;
uint64_t g_handed = 0;           // the hunt's hand-over taken
bool g_blank = false;            // the blank test: the target's PS views blanked one at a time (the hunt found the dust volume itself)
std::vector<UINT> g_views;       // the PS view slots bound at its draw
size_t g_view = 0;
bool g_viewsNow = false;
constexpr int kSlots = 14;
struct Slot {
    ID3D11Buffer* src = nullptr;   // identity only (not held): the buffer bound when copied
    UINT first = 0, num = 0;       // the bound view (num 0: the whole buffer)
    ComPtr<ID3D11Buffer> staging, probe;
    UINT size = 0;
    std::vector<uint8_t> bytes;
    bool copied = false, have = false;
};
Slot g_slot[2][kSlots];   // 0 VS, 1 PS
struct Cand { int stage, slot; unsigned row; float v[4]; bool tight; };
std::vector<Cand> g_cand;
enum class Phase { Off, Scan, Probe, Done, Blank };
Phase g_phase = Phase::Off;
bool g_on = false, g_copyNow = false;
unsigned g_wait = 0, g_frame = 0;
size_t g_lo = 0, g_hi = 0;
unsigned g_step = 0;
Hotkey g_yes, g_no, g_restart;
bool g_keys = false;
uint64_t g_lastMs = 0;
uint64_t g_draws = 0;

void copySlots(ID3D11DeviceContext* ctx) {
    ComPtr<ID3D11DeviceContext1> c1;
    ctx->QueryInterface(IID_PPV_ARGS(&c1));
    ComPtr<ID3D11Device> dev;
    ctx->GetDevice(&dev);
    if (!c1 || !dev) return;
    for (int st = 0; st < 2; ++st) {
        ID3D11Buffer* b[kSlots] = {};
        UINT first[kSlots] = {}, num[kSlots] = {};
        if (st == 0) c1->VSGetConstantBuffers1(0, kSlots, b, first, num);
        else c1->PSGetConstantBuffers1(0, kSlots, b, first, num);
        for (int i = 0; i < kSlots; ++i) {
            Slot& s = g_slot[st][i];
            if (!b[i]) { s.src = nullptr; continue; }
            D3D11_BUFFER_DESC d{};
            b[i]->GetDesc(&d);
            if (!s.staging || s.size != d.ByteWidth) {
                D3D11_BUFFER_DESC sd{};
                sd.ByteWidth = d.ByteWidth;
                sd.Usage = D3D11_USAGE_STAGING;
                sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                s.staging.Reset();
                s.probe.Reset();
                s.have = false;
                if (FAILED(dev->CreateBuffer(&sd, nullptr, &s.staging))) { b[i]->Release(); continue; }
                s.size = d.ByteWidth;
            }
            {
                FlatComputeInternalScope internal;
                ctx->CopyResource(s.staging.Get(), b[i]);
            }
            s.src = b[i];
            s.first = first[i];
            s.num = num[i];
            s.copied = true;
            b[i]->Release();
        }
    }
}

void readSlots(ID3D11DeviceContext* ctx) {
    for (int st = 0; st < 2; ++st)
        for (int i = 0; i < kSlots; ++i) {
            Slot& s = g_slot[st][i];
            if (!s.copied) continue;
            s.copied = false;
            FlatComputeInternalScope internal;
            D3D11_MAPPED_SUBRESOURCE m{};
            if (FAILED(ctx->Map(s.staging.Get(), 0, D3D11_MAP_READ, 0, &m)) || !m.pData) continue;
            s.bytes.assign(static_cast<const uint8_t*>(m.pData), static_cast<const uint8_t*>(m.pData) + s.size);
            ctx->Unmap(s.staging.Get(), 0);
            s.have = true;
        }
}

void scan() {
    g_cand.clear();
    const float* L = g_factorLight;
    const float lm = std::fmax(L[0], std::fmax(L[1], L[2]));
    if (!(lm > 0.f)) {
        Log::get().note("dust light probe: no game light colour known yet (no sun write seen); scanning again");
        return;
    }
    for (int pass = 0; pass < 2 && g_cand.empty(); ++pass) {
        const float tol = pass == 0 ? 0.006f : 0.03f;
        for (int st = 0; st < 2; ++st)
            for (int i = 0; i < kSlots; ++i) {
                const Slot& s = g_slot[st][i];
                if (!s.have || !s.src) continue;
                const unsigned base = s.num ? s.first : 0u;
                const unsigned rows = s.num ? std::min<unsigned>(s.num, s.size / 16u - std::min<unsigned>(base, s.size / 16u)) : s.size / 16u;
                for (unsigned r = 0; r < rows && g_cand.size() < 64; ++r) {
                    const float* v = reinterpret_cast<const float*>(s.bytes.data() + (base + r) * 16u);
                    bool ok = true;
                    for (int k = 0; k < 3 && ok; ++k) ok = std::isfinite(v[k]) && v[k] > 0.f;
                    if (!ok) continue;
                    const float vm = std::fmax(v[0], std::fmax(v[1], v[2]));
                    for (int k = 0; k < 3 && ok; ++k) ok = std::fabs(v[k] / vm - L[k] / lm) < tol;
                    if (!ok) continue;
                    g_cand.push_back({st, i, r, {v[0], v[1], v[2], v[3]}, pass == 0});
                }
            }
    }
    Log::get().note("dust light probe: scan: game light (%.3f, %.3f, %.3f); %zu row(s) of its colour in the dust's constant buffers%s",
                    L[0], L[1], L[2], g_cand.size(), g_cand.empty() ? "" : (g_cand[0].tight ? " (within 0.6%)" : " (within 3%: none within 0.6%)"));
    for (size_t i = 0; i < g_cand.size(); ++i) {
        const Cand& c = g_cand[i];
        Log::get().note("dust light probe: candidate %zu: %s b%d row %u: (%.4f, %.4f, %.4f, %.4f)", i, c.stage ? "PS" : "VS", c.slot, c.row, c.v[0],
                        c.v[1], c.v[2], c.v[3]);
    }
}

void announce() {
    const size_t mid = g_hi - g_lo > 1 ? (g_lo + g_hi) / 2 : g_hi;
    Log::get().note("dust light probe: step %u: candidates %zu..%zu are red now (of %zu..%zu). Did the dust go red? Ctrl+F9 red, Ctrl+F11 not",
                    g_step, g_lo, mid - 1, g_lo, g_hi - 1);
}

bool isRed(size_t i) {
    const size_t mid = g_hi - g_lo > 1 ? (g_lo + g_hi) / 2 : g_hi;
    return i >= g_lo && i < mid;
}
}  // namespace lp

// The dust volume's draw: copy its buffers for the scan, or bind the red copies for the probe.
void lpDraw(ID3D11DeviceContext* ctx, StarLightHazeRestore* r) {
    ++lp::g_draws;
    if (lp::g_blank) {
        ID3D11ShaderResourceView* v[16] = {};
        ctx->PSGetShaderResources(0, 16, v);
        if (lp::g_viewsNow) {
            lp::g_viewsNow = false;
            lp::g_views.clear();
            for (UINT i = 0; i < 16; ++i) if (v[i]) lp::g_views.push_back(i);
            std::string list;
            for (UINT i : lp::g_views) list += " t" + std::to_string(i);
            Log::get().note("dust blank test: ps %016llX reads views%s; each is blanked in turn", static_cast<unsigned long long>(lp::g_ps),
                            list.empty() ? " (none)" : list.c_str());
            lp::g_view = 0;
            lp::g_phase = lp::g_views.empty() ? lp::Phase::Done : lp::Phase::Blank;
            if (!lp::g_views.empty())
                Log::get().note("dust blank test: t%u blanked. Is the crazing gone? Ctrl+F9 gone, Ctrl+F11 still there", lp::g_views[0]);
        }
        if (lp::g_phase == lp::Phase::Blank && lp::g_view < lp::g_views.size() && r->srvSlot < 0) {
            const UINT slot = lp::g_views[lp::g_view];
            r->srvSlot = static_cast<int>(slot);
            r->srvOld = v[slot];
            v[slot] = nullptr;
            ID3D11ShaderResourceView* none = nullptr;
            ctx->PSSetShaderResources(slot, 1, &none);
        }
        for (UINT i = 0; i < 16; ++i) if (v[i]) v[i]->Release();
        return;
    }
    if (lp::g_copyNow) {
        lp::g_copyNow = false;
        lp::copySlots(ctx);
        lp::g_wait = 3;
    }
    if (lp::g_phase != lp::Phase::Probe) return;
    ComPtr<ID3D11DeviceContext1> c1;
    ctx->QueryInterface(IID_PPV_ARGS(&c1));
    ComPtr<ID3D11Device> dev;
    ctx->GetDevice(&dev);
    if (!c1 || !dev) return;
    for (int st = 0; st < 2; ++st)
        for (int i = 0; i < lp::kSlots && r->lpCount < StarLightHazeRestore::kLp; ++i) {
            bool any = false;
            for (size_t c = 0; c < lp::g_cand.size(); ++c) any = any || (lp::isRed(c) && lp::g_cand[c].stage == st && lp::g_cand[c].slot == i);
            if (!any) continue;
            lp::Slot& s = lp::g_slot[st][i];
            ID3D11Buffer* cur = nullptr;
            UINT first = 0, num = 0;
            if (st == 0) c1->VSGetConstantBuffers1(i, 1, &cur, &first, &num);
            else c1->PSGetConstantBuffers1(i, 1, &cur, &first, &num);
            if (!cur || cur != s.src || !s.have) { if (cur) cur->Release(); continue; }
            const bool exact = cur == g_hazeB1.Get() && g_hazeShadowOk && g_hazeShadow.size() == s.size;
            std::vector<uint8_t> data = exact ? g_hazeShadow : s.bytes;
            const unsigned base = num ? first : 0u;
            for (size_t c = 0; c < lp::g_cand.size(); ++c) {
                const lp::Cand& k = lp::g_cand[c];
                if (!lp::isRed(c) || k.stage != st || k.slot != i) continue;
                float* v = reinterpret_cast<float*>(data.data() + (base + k.row) * 16u);
                const float m = std::fmax(std::fabs(v[0]), std::fmax(std::fabs(v[1]), std::fabs(v[2])));
                v[0] = m > 0.f ? m : 1.f;
                v[1] = v[2] = 0.f;
            }
            if (!s.probe) {
                D3D11_BUFFER_DESC d{};
                d.ByteWidth = s.size;
                d.Usage = D3D11_USAGE_DYNAMIC;
                d.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
                d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
                if (FAILED(dev->CreateBuffer(&d, nullptr, &s.probe))) { cur->Release(); continue; }
            }
            {
                FlatComputeInternalScope internal;
                D3D11_MAPPED_SUBRESOURCE m{};
                if (FAILED(ctx->Map(s.probe.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m)) || !m.pData) { cur->Release(); continue; }
                std::memcpy(m.pData, data.data(), s.size);
                ctx->Unmap(s.probe.Get(), 0);
            }
            ID3D11Buffer* mine = s.probe.Get();
            if (st == 0) { if (num) c1->VSSetConstantBuffers1(i, 1, &mine, &first, &num); else ctx->VSSetConstantBuffers(i, 1, &mine); }
            else { if (num) c1->PSSetConstantBuffers1(i, 1, &mine, &first, &num); else ctx->PSSetConstantBuffers(i, 1, &mine); }
            StarLightHazeRestore::Lp& e = r->lp[r->lpCount++];
            e.stage = st; e.slot = static_cast<UINT>(i); e.first = first; e.num = num; e.old = cur;
        }
}

// Once a frame (starLightFrameBoundary).
void lpFrame(ID3D11DeviceContext* ctx) {
    using namespace lp;
    const uint64_t handed = g_dustTargetPs.load(std::memory_order_relaxed);
    if (handed != 0 && handed != g_handed) {   // the hunt's result: a new target, the run starts again on it
        g_handed = handed;
        g_ps = handed;
        g_blank = handed == kPs;
        g_phase = Phase::Off;
        g_on = true;
        Log::get().note(g_blank ? "dust light probe: the hunt found the dust volume itself (ps %016llX): the blank test runs on its views"
                                : "dust light probe: the hunt found ps %016llX: its light rows are probed", static_cast<unsigned long long>(handed));
    }
    if (handed != 0) g_on = true;
    if (!g_on) {
        g_handed = 0;
        g_ps = kPs;
        g_blank = false;
        if (g_phase != Phase::Off) Log::get().note("dust light probe: off");
        g_phase = Phase::Off;
        return;
    }
    if (!g_keys) {
        g_keys = true;
        g_yes.setKey(VK_F9, kHotkeyCtrl);
        g_no.setKey(VK_F11, kHotkeyCtrl);
        g_restart.setKey(VK_F12, kHotkeyCtrl);
    }
    ++g_frame;
    if (g_phase == Phase::Off && g_blank) {
        g_phase = Phase::Scan;   // the views are read at its next draw (lpDraw)
        g_viewsNow = true;
        Log::get().note("dust blank test: waiting for ps %016llX to draw", static_cast<unsigned long long>(g_ps));
    }
    if (g_phase == Phase::Off) {
        g_phase = Phase::Scan;
        g_copyNow = true;
        g_draws = 0;
        Log::get().note("dust light probe: on: waiting for ps %016llX to draw (keep it in view; Star light colour above 0)", static_cast<unsigned long long>(g_ps));
    }
    if (g_wait > 0 && --g_wait == 0 && ctx) {
        readSlots(ctx);
        if (g_phase == Phase::Scan) {
            scan();
            if (g_cand.empty()) {
                g_copyNow = true;   // again at its next draw
            } else {
                g_phase = Phase::Probe;
                g_lo = 0;
                g_hi = g_cand.size();
                g_step = 1;
                announce();
            }
        }
    }
    if (g_phase == Phase::Probe && (g_frame % 4) == 0) g_copyNow = true;   // the copies stay a few frames fresh
    bool yes = g_yes.pressed(), no = g_no.pressed(), restart = g_restart.pressed();
    const uint64_t now = GetTickCount64();
    if (yes || no || restart) {
        if (now - g_lastMs < 600) yes = no = restart = false;
        else g_lastMs = now;
    }
    if (restart) {
        g_phase = Phase::Scan;
        if (g_blank) g_viewsNow = true; else g_copyNow = true;
        Log::get().note("dust light probe: again from the start");
        return;
    }
    if (g_blank) {
        if (g_phase != Phase::Blank || (!yes && !no) || g_view >= g_views.size()) return;
        Log::get().note("dust blank test: with t%u blanked the crazing is %s", g_views[g_view], yes ? "GONE" : "still there");
        if (++g_view < g_views.size()) {
            Log::get().note("dust blank test: t%u blanked. Is the crazing gone? Ctrl+F9 gone, Ctrl+F11 still there", g_views[g_view]);
        } else {
            g_phase = Phase::Done;
            Log::get().note("dust blank test: done; every view tried (nothing blanked now)");
        }
        return;
    }
    if (g_phase == Phase::Done) {
        if (yes || no) Log::get().note("dust light probe: confirmation: with candidate %zu alone red the dust %s", g_lo, yes ? "is RED" : "is not red");
        return;
    }
    if (g_phase != Phase::Probe || (!yes && !no)) return;
    const size_t mid = g_hi - g_lo > 1 ? (g_lo + g_hi) / 2 : g_hi;
    Log::get().note("dust light probe: step %u answer: %s", g_step, yes ? "red" : "not red");
    if (g_hi - g_lo <= 1) {
        g_phase = Phase::Done;
        Log::get().note(yes ? "dust light probe: RESULT: candidate %zu is the dust's light" : "dust light probe: candidate %zu was not it either: none of the "
                              "candidates is the dust's light (Ctrl+F12 scans again)", g_lo);
        return;
    }
    if (yes) g_hi = mid; else g_lo = mid;
    ++g_step;
    if (g_hi - g_lo == 1) {
        const Cand& c = g_cand[g_lo];
        Log::get().note("dust light probe: candidate %zu (%s b%d row %u) alone is red now: Ctrl+F9 red, Ctrl+F11 not", g_lo, c.stage ? "PS" : "VS", c.slot, c.row);
        return;
    }
    announce();
}

}  // namespace

void starLightHazeBind(ID3D11DeviceContext* ctx, uint64_t vs, uint64_t ps, StarLightHazeRestore* r) {
    if (ps == lp::g_ps && lp::g_phase != lp::Phase::Off) {   // TEMPORARY (diag.dust_light_probe, the hunt's hand-over)
        lpDraw(ctx, r);
        if (!lp::g_blank) return;   // the blank test keeps the tint: what it looks for shows against the tinted dust
    }
    if (!(vs == kHazeVolumeVs && ps == kHazeVolumePs) && !(vs == kHazeRibbonVs && ps == kHazeRibbonPs) &&
        !(vs == kHazeFieldVs && ps == kHazeFieldPs)) return;
    hazeWatchB1(ctx);
    const bool red = g_dustRedTest.load(std::memory_order_relaxed);
    if (!red && (!g_factorValid || g_strength <= 0)) { ++g_hazeSkipped; return; }
    const float lp = std::fmax(g_factorLight[0], std::fmax(g_factorLight[1], g_factorLight[2]));
    const bool bound = hazeBindCopy(ctx, g_hazeCopy, r, [lp, red](uint8_t* data) {
        float* v = reinterpret_cast<float*>(data + kHazeRow * 16u);
        if (red) {   // TEMPORARY (diag.dust_hunt): pure red at the row's own brightness
            float m = 0.f;
            for (int k = 0; k < 3; ++k) if (std::isfinite(v[k])) m = std::fmax(m, std::fabs(v[k]));
            v[0] = m > 0.f ? m : 1.f;
            v[1] = v[2] = 0.f;
            return true;
        }
        bool ok = lp > 0.f;
        for (int k = 0; k < 3 && ok; ++k) ok = std::isfinite(v[k]) && v[k] > 0.f;
        const float vp = ok ? std::fmax(v[0], std::fmax(v[1], v[2])) : 0.f;
        for (int k = 0; k < 3 && ok; ++k) ok = std::fabs(v[k] / vp - g_factorLight[k] / lp) < 0.02f;   // the row has the game's light colour
        if (!ok) { ++g_hazeRefused; return false; }
        for (int k = 0; k < 3; ++k) v[k] *= g_factor[k];
        return true;
    });
    if (bound) ++g_hazeBound; else ++g_hazeSkipped;
}

namespace {
void hazeMapped(void* data) { g_hazeMapped = data; }
void hazeUnmap() {
    if (!g_hazeMapped || !g_hazeB1) return;
    D3D11_BUFFER_DESC d{};
    g_hazeB1->GetDesc(&d);
    g_hazeShadow.assign(static_cast<const uint8_t*>(g_hazeMapped), static_cast<const uint8_t*>(g_hazeMapped) + d.ByteWidth);
    g_hazeShadowOk = true;
    g_hazeMapped = nullptr;
}
void hazeUpdate(const void* data, uint32_t left, uint32_t right, bool boxed) {
    if (!data || !g_hazeB1) return;
    D3D11_BUFFER_DESC d{};
    g_hazeB1->GetDesc(&d);
    if (g_hazeShadow.size() != d.ByteWidth) { g_hazeShadow.assign(d.ByteWidth, 0); if (boxed) return; }
    const uint32_t a = boxed ? left : 0u, e = boxed ? std::min(right, d.ByteWidth) : d.ByteWidth;
    if (e > a) std::memcpy(g_hazeShadow.data() + a, data, e - a);
    if (!boxed) g_hazeShadowOk = true;
}
}  // namespace

void starLightHazeRestore(ID3D11DeviceContext* ctx, StarLightHazeRestore* r) {
    if (r->bound) {
        ctx->PSSetConstantBuffers(1, 1, &r->ps);
        ctx->VSSetConstantBuffers(1, 1, &r->vs);
        if (r->ps) r->ps->Release();
        if (r->vs) r->vs->Release();
        r->bound = false;
    }
    if (r->srvSlot >= 0) {   // TEMPORARY (the blank test)
        const UINT slot = static_cast<UINT>(r->srvSlot);
        ctx->PSSetShaderResources(slot, 1, &r->srvOld);
        if (r->srvOld) r->srvOld->Release();
        r->srvOld = nullptr;
        r->srvSlot = -1;
    }
    if (r->lpCount > 0) {   // TEMPORARY (diag.dust_light_probe): the game's buffers, with their views, back
        ComPtr<ID3D11DeviceContext1> c1;
        ctx->QueryInterface(IID_PPV_ARGS(&c1));
        for (int i = 0; i < r->lpCount; ++i) {
            StarLightHazeRestore::Lp& e = r->lp[i];
            if (e.num && c1) {
                if (e.stage == 0) c1->VSSetConstantBuffers1(e.slot, 1, &e.old, &e.first, &e.num);
                else c1->PSSetConstantBuffers1(e.slot, 1, &e.old, &e.first, &e.num);
            } else {
                if (e.stage == 0) ctx->VSSetConstantBuffers(e.slot, 1, &e.old);
                else ctx->PSSetConstantBuffers(e.slot, 1, &e.old);
            }
            if (e.old) e.old->Release();
        }
        r->lpCount = 0;
    }
}

void starLightDraw(ID3D11DeviceContext* ctx, uint64_t vs, uint64_t ps) {
    if (!ctx) return;
    if (vs == kFlatDeferredHdrVs && ps == kFlatDeferredHdrPs) {
        ComPtr<ID3D11DeviceContext1> c1;
        ctx->QueryInterface(IID_PPV_ARGS(&c1));
        ID3D11Buffer* b = nullptr;
        UINT first = 0, num = 0;
        if (c1) c1->PSGetConstantBuffers1(2, 1, &b, &first, &num);
        else ctx->PSGetConstantBuffers(2, 1, &b);
        if (!b) return;
        D3D11_BUFFER_DESC d{};
        b->GetDesc(&d);
        const uint32_t offset = first * 16u + kRow * 16u;
        if (offset + 12u <= d.ByteWidth) setSunBuffer(b, offset);
        b->Release();
    } else if (vs == kFlatStarQuadBVs && ps == kFlatStarQuadBPs) {
        readStar(ctx);
    } else {
        learnLightBuffers(ctx, ps);
    }
}

void starLightMapped(ID3D11Resource* res, void* data) {
    if (res == g_sunBuffer.Get()) { g_mapped = data; return; }
    if (g_hazeB1 && res == g_hazeB1.Get()) { hazeMapped(data); return; }
    const int i = lightIndex(res);
    if (i >= 0) g_light[i].mapped = data;
}

void starLightUnmap(ID3D11Resource* res) {
    if (g_hazeB1 && res == g_hazeB1.Get()) { hazeUnmap(); return; }
    if (res == g_sunBuffer.Get()) {
        if (!g_mapped) return;
        tint(g_mapped, 0, 0);
        g_mapped = nullptr;
        return;
    }
    const int i = lightIndex(res);
    if (i < 0 || !g_light[i].mapped) return;
    ++g_lightMaps;
    tintLights(g_light[i].mapped, 0, g_light[i].bytes);
    g_light[i].mapped = nullptr;
}

const void* starLightUpdate(ID3D11Resource* res, const void* data, uint32_t left, uint32_t right, bool boxed) {
    if (!data) return data;
    if (g_hazeB1 && res == g_hazeB1.Get()) { hazeUpdate(data, left, right, boxed); return data; }
    const int li = lightIndex(res);
    if (li >= 0) {
        ++g_lightUpdates;
        const uint32_t start = boxed ? left : 0u, end = boxed ? std::min(right, g_light[li].bytes) : g_light[li].bytes;
        if (end <= start) return data;
        static std::vector<uint8_t> lightCopy;
        lightCopy.assign(static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(data) + (end - start));
        tintLights(lightCopy.data(), start, end);
        return lightCopy.data();
    }
    if (res != g_sunBuffer.Get()) return data;
    const uint32_t start = boxed ? left : 0u;
    if (boxed && (g_rowOffset < left || g_rowOffset + 12u > right)) return data;   // the write does not cover the row
    static std::vector<uint8_t> copy;
    D3D11_BUFFER_DESC d{};
    g_sunBuffer->GetDesc(&d);
    const uint32_t bytes = boxed ? right - left : d.ByteWidth;
    copy.assign(static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(data) + bytes);
    tint(copy.data(), bytes, start);
    return copy.data();
}

void starLightFrameBoundary(ID3D11DeviceContext* ctx) {
    const uint32_t gen = Config::get().generation();
    if (!g_genRead || gen != g_gen) {
        g_genRead = true;
        g_gen = gen;
        const int v = runtimeFlatProfile() ? Config::get().getIntInRange("visual.star_light_colour", 100, 0, 100) : 0;
        if (v != g_strength) {
            Log::get().note("star light: visual.star_light_colour = %d%%%s", v, v ? "" : " (off: the game's light as it ships)");
            g_strength = v;
        }
        lp::g_on = runtimeFlatProfile() && Config::get().getBool("diag.dust_light_probe", false);   // TEMPORARY
        g_starLightLive.store(v > 0, std::memory_order_relaxed);
        if (v <= 0) {
            setSunBuffer(nullptr, kRow * 16u);
            dropLightBuffers();
            hazeDropB1();
            g_haveTint = false;
            g_havePick = false;
            g_starCount = 0;
        }
    }
    lpFrame(ctx);   // TEMPORARY (diag.dust_light_probe)
    if (!ctx || g_strength <= 0) return;
    ++g_framesSinceRead;
    ++g_frameCounter;
    g_lightLookups = 0;
    // In flight: in a ship, a fighter or an SRV, not docked, not on foot (Status.json). Unknown is not in flight. For the log only.
    g_inFlight = journalStatusSeatedKnown() && journalStatusDockedKnown() && !journalStatusDocked() &&
                 (journalStatusFlags() & kStatusFlagsSeated) != 0 && (journalStatusFlags2() & 1u) == 0;

    finishStar(ctx);
    const ULONGLONG now = GetTickCount64();
    if (!g_windowStart) g_windowStart = now;
    if (now - g_windowStart >= 30000) {
        Log::get().note("star light: this window: sun buffer writes %llu, tinted %llu; tint %s (%.3f,%.3f,%.3f), setting %d%%, this star's strength %.0f%% "
                        "(equal visible colour %s)",
                        static_cast<unsigned long long>(g_writes), static_cast<unsigned long long>(g_tinted),
                        g_learned ? "learned on arrival" : g_haveTint ? "predicted from the star's colour" : "none yet (no arrival seen, the star not seen)", g_tint[0], g_tint[1], g_tint[2], g_strength,
                        100.f * strengthNow(), kEqualVisibleColour ? "on" : "off: the setting as it is");
        Log::get().note("star light: this window: dust, ring and asteroid field (in flight %s): draws re-tinted %llu, left as the game's %llu (of which row %u not the game's light colour %llu)",
                        g_inFlight ? "yes" : "no", static_cast<unsigned long long>(g_hazeBound), static_cast<unsigned long long>(g_hazeSkipped), kHazeRow,
                        static_cast<unsigned long long>(g_hazeRefused));
        g_hazeBound = g_hazeSkipped = g_hazeRefused = 0;
        unsigned watched = 0;
        for (const LightBuffer& lb : g_light) watched += lb.buffer ? 1u : 0u;
        Log::get().note("star light: this window: light buffers watched %u; writes by Map %llu, by UpdateSubresource %llu; tinted %llu, left alone %llu "
                        "(no light of the game's light colour). Watched with no writes: the game fills them some other way (a copy), which the fix does not see",
                        watched, static_cast<unsigned long long>(g_lightMaps), static_cast<unsigned long long>(g_lightUpdates),
                        static_cast<unsigned long long>(g_lightTinted), static_cast<unsigned long long>(g_lightRefused));
        g_writes = g_tinted = 0;
        g_lightMaps = g_lightUpdates = g_lightTinted = g_lightRefused = 0;
        g_windowStart = now;
    }
}

}  // namespace edvr
