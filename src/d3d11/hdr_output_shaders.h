#pragma once

// THE HDR SHADERS, AS EDHDR PROVED THEM.
//
// fix.hdr runs the four shaders the separate EDHDR proxy ran, and this header
// retains their HDR display transform. The tone entry now also supports the
// captured no-bloom variant and corrects the exposure-bias subtraction. Their
// constants were fitted against RenoDX's installed Elite preset as an oracle
// (edelite-hdr/docs/FP16-INTERNAL-RESOURCE-SPEC.md) and the comment in the
// tone shader says plainly not to retune them by eye. A rewrite here would
// throw away the only validation they have, so when EDHDR's copy changes the
// way to update this one is to compare the changes while preserving EDVR's
// verified variant/input and exposure corrections.
//
// Provenance, ~/GitHub/edelite-hdr/src, sha256 of each file as copied:
//   tone_hdr_ps.hlsl   c807279f5abfaf8f4416ebd58fe9aba44383ae2de2679a073d38702a68b81056
//   copyscale_ps.hlsl  6ca9396b77c006a909f958f1e33bb1e358b578e11430c6ca75b8f59c4530c07a
//   outdecode_ps.hlsl  0b57034cc3c7031c92b62b71d412a38b9e9f70687991a62216f97b9488cbf6c0
//   outdecode_vs.hlsl  5f32b67d8272764475eba0eefb8d03fc3696aebc87180e107a16b52d64f31ccc
//
// Entry point is "m" in all four, which is EDHDR's convention and not this
// repository's "main": the compile calls in
// hdr_output.cpp name "m".
//
// These are compiled by d3dcompiler_47 when the device attaches, not built
// into the DLL by tools/temporal_shader_build the way every other fixed
// shader here is (shader_swap.h, "Fixed HLSL belongs in the build"). That is
// a deliberate exception for the first cut of fix.hdr and it is written down
// in docs/edvr-unified-hdr-2026-11-01.md: the fixed variants at device attach
// are not the first-Present storm that rule was made for. Moving them into
// the build tool is one Variant entry each.

namespace edvr {

// tone_hdr_ps.hlsl
// Elite's HDR-to-display tonemap, replaced. Display-referred gamma-2.2 BT.709
// with 1.0 = 261 content nits and a ceiling near 2.27 encoded, which is why the
// target it writes has to be wider than 8 bits (hdrOutputWidenTexture).
inline constexpr char kHdrToneReplacementPs[] = R"HLSL(
// tone_hdr_ps.hlsl - HDR tone replacement for Elite Dangerous, transcribed from
// the public RenoDX Elite addon (github.com/clshortfuse/renodx, MIT).
//
// Substituted at h_CreatePS for the engine's real tone pixel shader, matched on
// canonical CRC32 identity (comparable to the RenoDX identity space):
//     len   3192
//     CRC32 D7E646E3
//     FNV   75028D69C8E1B8E9
//
// RenoDX replaces this exact shader too. From
// src/games/elitedangerous/addon.cpp:
//     UpgradeRTVReplaceShader(0xD7E646E3),  // tonemap
//     UpgradeRTVReplaceShader(0x6BE69EF3),  // tonemap, no bloom
//     UpgradeRTVReplaceShader(0xEBD83636),  // tonemap, no bloom, no lut
// with the replacement source at
// src/games/elitedangerous/tonemap/tonemap_0xD7E646E3.ps_5_0.hlsl.
//
// That file is a 3DMigoto transpile of the vanilla shader: it reproduces the
// vanilla scene-referred chain EXACTLY (which our own bytecode decode also
// found) and then replaces the display-referred stages. We match it, up to the
// one deliberate difference documented under ADAPTATION below.
//
// ENTRYPOINT CONTRACT: the runtime D3DCompile call in src/edhdr.cpp (see
// toneReplacementFor) passes the entry-point name "m". This function name must
// stay "m": if it does not, D3DCompile fails with X3501 'entrypoint not found,
// and the proxy silently falls back to Elite's original SDR bytecode.
// tools/check_tone_contract.py and test/run_stage8_tone_replace_test.sh enforce it.
//
// ===========================================================================
// ADAPTATION TO DXMT LINEAR scRGB
// ===========================================================================
// RenoDX presents R10G10B10A2_UNORM as HDR10: swapchain_v1.hpp SetUseHDR10()
// sets target_color_space = hdr10_st2084 and the swap chain is told
// DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020, and its swap-chain proxy shader
// finishes with renodx::color::pq::EncodeSafe(color, graphics_white_nits).
//
// We present R16G16B16A16_FLOAT, which macOS consumes as LINEAR scRGB where 1.0
// is SDR white. Two consequences, and they are different things:
//
//   1. We DROP the PQ encode and the BT.709 -> BT.2020 gamut conversion. scRGB
//      is linear; writing PQ code values into a linear target would be doubly
//      wrong.
//   2. We KEEP the trailing gamma encode, because that is not part of the HDR
//      target's encoding - it is the domain Elite's ENTIRE backbuffer is already
//      in. See the comment at the encode below. The matching decode happens
//      exactly once, at Present, in the OUTDECODE pass. That is RenoDX's
//      FinalizeOutput slot, and it is also what covers the video shader, the UI
//      overlay and the 1AD30D44 composite, none of which we replace.
//
// The nits ratio transfers with no fudge: RenoDX's peak/diffuse is a ratio of
// two nit values, and in scRGB 1.0 IS the 203 nit diffuse-white reference, so
// 1589/261 = 6.0881 is already expressed in the units our target expects.
//
// ===========================================================================
// THE TRANSFORM (RenoDX tone_map_type == 1, "RenoDX (Vanilla+)")
// ===========================================================================
// RenoDX's own default is type 2 ("Custom", a large ICtCp/LMS psychov mapper in
// tonemap/psychov/customtest31.hlsli). We implement type 1 instead: it is small,
// self-contained, entirely available in source, and it is the stage that answers
// the specific failure we hit - the vanilla curve compresses everything above
// ~0.03 into a 1% band, which is why preserving it produced an SDR-looking image.
//
//   y0(x)          vanilla rational curve, tokens 481-583 of our dump.
//                  Same coefficients RenoDX keeps in ApplyVanillaTonemap.
//   Vanilla+       Compute y0 with N4 = 0, which removes vanilla's black clip,
//                  gamma-decode it to linear, then RELEASE it onto a tangent
//                  line with the curve's own inflection slope. The release
//                  weight decays as exp2(-k / d^2), so below the inflection the
//                  vanilla response is untouched and above it the response
//                  becomes LINEAR instead of asymptotic. That is the entire
//                  reason the RenoDX image reads as HDR: at x = 1 vanilla yields
//                  0.91 while this yields ~1.85.
//   shoulder       ApplyAnchoredCInfinityShoulder toward peak_white_nits /
//                  diffuse_white_nits, anchored at MID_GRAY_OUT.
//
// ===========================================================================
// NOT INCLUDED (and why)
// ===========================================================================
//   * RenoDX's t0 3D LUT and its cb2[11].x residual mix. RenoDX samples it in
//     gamma space with a max-channel scale that depends on the tonemap type; at
//     the captured cb2[11].x = 0.044 the effect is ~4%. It changes colour
//     slightly, not image formation, so it stays out of this iteration.
//   * RenoDX's display-gamma stage SignPow(y, cb2[9].z * 2.2). Our output domain
//     is linear, so applying a gamma would double-encode. Elite's own cb2[9].z
//     was 1/2.2 (exponent 1.0) in the captured frame anyway.
//   * cb2[10].z saturation. Identity at the captured value of 1.0, and it is a
//     colour op we have not validated in this domain.
//   * bloom tap t2/s2. This one we DO keep, and it is the proven vanilla term.
//
// ===========================================================================
// SCENE-REFERRED CHAIN (vanilla, byte-for-byte)
// ===========================================================================
//   s = clamp(t1.Sample(s1,uv) * cb2[2].x, 0, 64500*cb2[2].x)   tokens 47-73
//   b = clamp(t2.Sample(s2,uv) * cb2[2].x, 0, 64500*cb2[2].x)   tokens 91-109
//   f = autoExposure(v0.z)                                       tokens 116-267
//   x = f * (bloom*b + scene*s) via the cb2[1].w blend          tokens 414-446
//   x = clamp(x, 0, 64500*cb2[2].x) * cb2[6].y                  tokens 456-473
//
// Alpha is written as 1.0: the original wrote t1's alpha scaled by exposure,
// which is not a valid coverage value, and downstream consumers discard on
// alpha ~= 0. This pass has no HDR effect on alpha.
SamplerState      s1 : register(s1);
// 1: the highlight shoulder compresses the brightest channel and scales all
// three by the same factor, so a bright coloured reflection keeps its hue. 0:
// RenoDX's per-channel shoulder, under which a saturated highlight drifts to
// white as it nears the peak. advanced.hdr_highlights (hue | channel).
#ifndef HDR_TONE_HUE_PRESERVE
#define HDR_TONE_HUE_PRESERVE 1
#endif
// 1 (2026-12-05): the shop preview's tone, ps 2427BEBC2082175D (len 1936, CRC32 90FF3672; Pioneer Supplies and, by the 2026-11-05
// trace, Holo-Me): the world's tone with the same LUT, scene and bloom slots, but a fixed exposure (cb2[7].x, no auto exposure from
// the vertex shader), a gamma step of a fixed 2.2 where the world's has cb2[9].z x 2.2, and no fade. Read from its dumped bytecode.
#ifndef HDR_TONE_FIXED_EXPOSURE
#define HDR_TONE_FIXED_EXPOSURE 0
#endif
#if HDR_TONE_FIXED_EXPOSURE
#define HDR_TONE_GAMMA_EXP 2.2
#else
#define HDR_TONE_GAMMA_EXP (cb2[9].z * 2.2)
#endif
#ifndef HDR_TONE_NO_BLOOM
#define HDR_TONE_NO_BLOOM 0
#endif
// 1 (ED-UP for Mac, 2026-11-29): the highlights roll off from a knee at KNEE_FRACTION of the peak; below it the scene is drawn
// as it is, so scene white and the peak no longer move each other. 0: RenoDX's anchored shoulder, which starts compressing at
// mid grey (ANCHOR, 16% of scene white) and nears its peak only far above it: with a 450-nit peak a highlight at twice scene
// white (406 nits at 203) came out at 276. advanced.hdr_rolloff (knee | renodx).
#ifndef HDR_TONE_KNEE
#define HDR_TONE_KNEE 1
#endif
#define KNEE_FRACTION 0.75
// 1: run the game's own display grading after the tone curve, in the game's
// order (RenoDX tonemap_*.ps_5_0.hlsl): the gamma setting (cb2[9].z), the
// colour LUT (t0/s0, strength cb2[11].x, texel cb2[0].x), contrast and black
// lift (cb2[10].y, cb2[9].y) and saturation (cb2[10].z). The highlight shoulder
// then runs on the graded image, as RenoDX's post-LUT tone map does. 0: none of
// it, the imported EDHDR form. advanced.hdr_grading (game | off).
#ifndef HDR_TONE_GRADING
#define HDR_TONE_GRADING 1
#endif
#if HDR_TONE_GRADING || defined(EDVR_LIVE_NITS)
Texture3D<float4> t0 : register(t0);
SamplerState      s0 : register(s0);
#endif
#if !HDR_TONE_NO_BLOOM
SamplerState      s2 : register(s2);
Texture2D<float4> t2 : register(t2);
#endif
Texture2D<float4> t1 : register(t1);
cbuffer           cb2 : register(b2) { float4 cb2[16]; };
// EDVR's live nits (2026-11-16, hdr_output.cpp): x scene white, y UI white, z peak. EDVR binds it for its own shaders' draws only;
// unbound it reads 0 and the nits macros fall back to the values compiled in.
#ifdef EDVR_LIVE_NITS
// edvrRelease (2026-12-02, advanced.hdr_release = auto): x the release in scene x, y its output, z the power above it (hdr_output_rules.h
// autoRelease), set from the display's live headroom.
cbuffer edvrHdrNits : register(b13) { float4 edvrNits; float4 edvrRelease; };
// The scene-light measurement (advanced.hdr_scene_log, 2026-12-02): bound beside the tone target only while it is on (live flag 64).
// [0] the brightest channel seen, x mid grey, as float bits (positive floats order as uints); [1..6] pixels above 10, 30, 100,
// 300, 1000 and 3000 x mid grey. Only pixels above 10 x mid grey touch it.
RWStructuredBuffer<uint> edvrSceneMax : register(u1);   // a plain Metal buffer under DXMT, null-safe when unbound. Not
// RWByteAddressBuffer: Wine's HLSL compiler (vkd3d-shader) has no Interlocked* methods on it (E5005), and since Elite build 337337
// took its own d3dcompiler_47.dll out of the game folder, Wine's is the compiler these shaders meet. The intrinsics on an element
// compile on both.
#endif

// --- Working-oracle values from ED_RENO's installed ReShade preset ---
// ReShade.ini [renodx-preset1]: ToneMapPeakNits=1589, ToneMapGameNits=261,
// ToneMapUINits=500, ToneMapType=2. NOT the public-source defaults
// (1000/203/203). Ratio 1589/261 = 6.0881226. Algorithm below is unchanged;
// only these two constants move to the installed configuration.
// EDVR passes both as macros (advanced.hdr_peak_nits, advanced.hdr_scene_nits;
// hdrrules::resolveNits); these are the fallbacks for a compile without them.
#ifndef PEAK_WHITE_NITS
#define PEAK_WHITE_NITS     1589.0
#endif
#ifndef DIFFUSE_WHITE_NITS
#define DIFFUSE_WHITE_NITS  261.0
#endif
// peak expressed in units where 1.0 == diffuse white == scRGB SDR white
#define PEAK_RATIO          (PEAK_WHITE_NITS / DIFFUSE_WHITE_NITS)

// --- RenoDX tonemap.hlsli inflection / release constants ---
#define INFLECTION_X                0.119121851127f   // == MID_GRAY_IN
#define INFLECTION_Y                0.163979921774f   // == MID_GRAY_OUT
#define INFLECTION_SLOPE            1.95752308422f
#define NATURAL_RELEASE_EXP2_NUM    0.0386582117104f
#define SHOULDER_COMPRESSION        1.5f
#define ANCHOR                      INFLECTION_Y
// Scene light, no curve (advanced.hdr_release = scene, 2026-12-02): y = SCENE_GAIN x, the line through 0 and Elite's mid grey
// (INFLECTION_X -> INFLECTION_Y), so mid grey is as bright as in SDR and every other value is in proportion to the scene's light.
#define SCENE_GAIN                  (INFLECTION_Y / INFLECTION_X)

// Elite's display transfer exponent. RenoDX's gamma::EncodeSafe/DecodeSafe are
// called with 2.2 throughout its tone chain, GameScaleAndGrain and
// FinalizeOutput, and Elite's own SDR output is on the same 2.2 convention.
// Must equal the exponent the OUTDECODE pass uses (src/outdecode_ps.hlsl); the
// coupling is asserted by test/run_stage10_out_domain_test.sh.
#define DISPLAY_GAMMA               2.2

// vanilla rational curve literals, tokens 481-583 (== RenoDX N*/D*)
#define N0  8.46800041f
#define N1  1.0f
#define N2 -0.00295699993f
#define N3  0.000100400001f
#define N4  0.0f                 // RenoDX passes 0 here to remove the black clip
#define D0  8.3604002f
#define D1  1.82270002f
#define D2  0.218899995f
#define D3 -0.00211700005f
#define D4  3.67300017e-5f

#define FP16_HEADROOM 64500.0

)HLSL"
// MSVC caps one string literal at 16380 bytes (C2026), so the source is split
// into adjacent literals here; the compiler joins them into one string.
R"HLSL(
// RenoDX auto-exposure scalar, tokens 116-267. The v0.z guard is ours: the
// original has none, but it feeds log2() and a divide, so a zero would poison
// the frame. Clamped far outside any plausible engine value.
float autoExposure(float v0z) {
    float vz = clamp(v0z, 1e-4, 1e4);
    float r = (cb2[8].z != 0.0) ? 1.4 : 0.0;   // 116
    r += cb2[8].x;                             // 132
    // Both the captured 6BE69EF3 no-bloom DXBC and the D7E646E3
    // transpilation subtract the bias from log2(8*vz), not add it.
    r = log2(vz * 8.0) - r;                    // 140-152
    r -= 3.0;                                  // 160
    float g = cb2[7].w + cb2[7].w;             // 167
    r *= cb2[8].y;                             // 176
    r  = exp2(r);                              // 184
    r += 1.0;                                  // 189
    r  = log2(r);                              // 196
    r  = r * 0.30103 + g;                      // 201
    r  = g / r;                                // 210
    r  = log2(r);                              // 217
    r *= cb2[7].w;                             // 222
    r  = exp2(r);                              // 230
    r  = cb2[7].z * 1.03 - r;                  // 235
    r /= vz;                                   // 246
    r  = log2(r);                              // 253
    r -= cb2[7].y;                             // 258
    return exp2(r);                            // 267
}

// RenoDX ApplyVanillaTonemap with N4 = 0.
float3 eliteCurveNoClip(float3 x) {
    float3 num = (((x * N0 + N1) * x + N2) * x + N3) * x + N4;
    float3 den = (((x * D0 + D1) * x + D2) * x + D3) * x + D4;
    return max(num / den, 0.0);
}

// RenoDX ApplyExtendedVanillaTonemap: gamma-decode the vanilla curve to linear,
// then release it onto the tangent at the curve's own inflection point. The
// exp2(-k/d^2) weight is ~1 for large d, so above the inflection the response
// is the straight line, not the curve. Returns LINEAR values.
// The release point (advanced.hdr_release, 2026-12-01): RenoDX's at the curve's inflection (mid grey), or later, where Elite's
// curve reaches 60% of SDR white (x 0.450302, slope 0.734137 there), so everything the game shows below that is SDR's own and
// only what SDR's shoulder squeezes extends. Both rise monotonically (checked numerically to x = 16).
float3 vanillaPlusAt(float3 x, float rx, float ry, float slope) {
    float3 vanilla_gamma = eliteCurveNoClip(x);
    float3 vanilla_linear = pow(vanilla_gamma, 2.2);
    float3 d = max(x - rx, 0.0);
    float3 tangent_linear = slope * d + ry;
    float3 release_weight = exp2(-NATURAL_RELEASE_EXP2_NUM / max(d * d, 1e-30));
    return max(vanilla_linear + (tangent_linear - vanilla_linear) * release_weight, 0.0);
}
float3 vanillaPlus(float3 x) { return vanillaPlusAt(x, INFLECTION_X, INFLECTION_Y, INFLECTION_SLOPE); }
float3 vanillaPlusLate(float3 x) { return vanillaPlusAt(x, 0.450302, 0.6, 0.734137); }
#ifdef EDVR_LIVE_NITS
// advanced.hdr_release = auto: Elite's curve up to the release, then yr (x / xr)^k, which meets it with the same slope and reaches the
// display's peak at 100 x mid grey.
// hue (advanced.hdr_highlights, the default, since 2026-12-09): Vivid's curve -- Elite's to mid grey, then its tangent, per channel --
// so colours are Vivid's; the fit to the display is the brightest channel's roll-off after the grading (autoHueRolloff). Elite's own
// curve, per channel, desaturates everything from mid grey to its shoulder (a red lamp drifts to pink and white), which is the SDR
// look and where most lights sit; the earlier hue form kept that range and only changed what lay above the release.
// channel: per channel, Elite's curve to the release, then the power (as before 2026-12-09, whatever the setting).
float3 autoReleaseCurve(float3 x, bool hue) {
    const float xr = max(edvrRelease.x, 1e-6);
    const float3 vanilla = pow(max(eliteCurveNoClip(x), 0.0), 2.2);
    if (hue) return vanillaPlus(x);
    const float3 power = edvrRelease.y * pow(max(x / xr, 1e-6), edvrRelease.z);
    return x > edvrRelease.x ? power : vanilla;
}
// ST 2084 PQ helpers for perceptual highlight roll-off (autoHueRolloff).
float hdrPqFromNits(float nits) {
    const float y = pow(max(nits, 0.0) / 10000.0, 0.1593017578125);
    return pow((0.8359375 + 18.8515625 * y) / (1.0 + 18.6875 * y), 78.84375);
}
float hdrNitsFromPq(float e) {
    const float ep = pow(max(e, 0.0), 1.0 / 78.84375);
    const float num = max(ep - 0.8359375, 0.0);
    return 10000.0 * pow(num / max(18.8515625 - 18.6875 * ep, 1e-9), 1.0 / 0.1593017578125);
}
// Auto, hue: perceptual PQ-space highlight roll-off. Identity up to K (SDR white, or 80% of peak on a display with less than 1.25x
// headroom), then rising with slope 1 in PQ at K, monotonically, to peak P at 100 x mid grey (AUTO_HUE_LEVEL); clamped at P above.
#define AUTO_HUE_LEVEL (INFLECTION_SLOPE * 99.0 * INFLECTION_X + INFLECTION_Y)
float autoHueRolloff(float m, float P, float sceneNits) {
    const float K = min(1.0, 0.8 * P);
    if (!(m > K)) return m;
    const float S = max(sceneNits, 1.0);
    const float ek = hdrPqFromNits(K * S);
    const float ep = hdrPqFromNits(P * S);
    const float emax = hdrPqFromNits(AUTO_HUE_LEVEL * S);
    const float em = hdrPqFromNits(m * S);
    const float s = (emax - ek) / max(ep - ek, 1e-6);
    if (s <= 1.0) return min(m, P);
    const float a = 1.0 / (s - 1.0);
    const float T = (em - ek) / max(emax - ek, 1e-6);
    const float eout = ek + (ep - ek) * T * (1.0 + a) / (T + a);
    return min(hdrNitsFromPq(eout) / S, P);
}
float3 autoHueRolloff3(float3 v, float P, float sceneNits) {
    const float K = min(1.0, 0.8 * P);
    if (!(max(max(v.r, v.g), v.b) > K)) return v;
    const float S = max(sceneNits, 1.0);
    const float ek = hdrPqFromNits(K * S);
    const float ep = hdrPqFromNits(P * S);
    const float emax = hdrPqFromNits(AUTO_HUE_LEVEL * S);
    const float s = (emax - ek) / max(ep - ek, 1e-6);
    if (s <= 1.0) return min(v, P);
    const float a = 1.0 / (s - 1.0);
    const float invSpan = 1.0 / max(emax - ek, 1e-6);
    const float epSpan = ep - ek;
    float3 r = v;
    if (v.r > K) { const float T = (hdrPqFromNits(v.r * S) - ek) * invSpan; r.r = min(hdrNitsFromPq(ek + epSpan * T * (1.0 + a) / (T + a)) / S, P); }
    if (v.g > K) { const float T = (hdrPqFromNits(v.g * S) - ek) * invSpan; r.g = min(hdrNitsFromPq(ek + epSpan * T * (1.0 + a) / (T + a)) / S, P); }
    if (v.b > K) { const float T = (hdrPqFromNits(v.b * S) - ek) * invSpan; r.b = min(hdrNitsFromPq(ek + epSpan * T * (1.0 + a) / (T + a)) / S, P); }
    return r;
}
#endif
)HLSL"
R"HLSL(
// RenoDX ApplyAnchoredCInfinityShoulder from common.hlsli: identity through the
// anchor and its derivative, then approaching peak monotonically and concave
// down. Per channel, so hue is preserved.
float3 anchoredShoulder(float3 color, float peak, float anchor, float strength) {
    float3 shoulder_range = peak - anchor;
    float3 dist = max(color - anchor, 0.0);
    float3 flat_weight = exp2(-shoulder_range / (strength * dist));
    float3 denom = mad(dist, flat_weight, shoulder_range);
    return mad(shoulder_range, dist / denom, color - dist);
}

// The knee roll-off (advanced.hdr_rolloff = knee). Scene units (1.0 = scene white). The identity up to k = KNEE_FRACTION x peak;
// above it k + r d / (d + r), with r = peak - k and d = x - k: slope 1 at the knee (no visible kink), rising monotonically and
// approaching the peak, which no input reaches. A peak at or below the knee's input leaves k at the peak's 75%, so the floor of
// resolveNits (peak >= 1.25 x scene white) keeps scene white just under the knee.
float3 kneeRolloff(float3 x, float peak) {
    const float k = KNEE_FRACTION * peak;
    const float r = peak - k;
    float3 d = max(x - k, 0.0);
    return min(x, k) + r * d / (d + r);
}
)HLSL"
R"HLSL(
#ifdef EDVR_LIVE_NITS
// Baked-in AgX highlight path-to-white above scene white (SDR <= 1.0 is bit-exact identity).
// Stage 1 shapes highlight colour in display-independent headroom (agxCeil >= 3.0) so low-headroom displays (DisplayHDR 400)
// and lowered peak caps do not wash moderate highlights out to white; Stage 2 fits the peak channel to peakRatio in PQ/knee space.
float3 applyAgxHighlights(float3 preY, float peakRatio, float sceneNits, bool autoRel, bool doKnee) {
    const float prePeak = max(max(preY.r, preY.g), preY.b);
    if (!(prePeak > 1.0)) return preY;
    static const float3x3 kAgxInset = float3x3(
        0.8424790623, 0.0784336000, 0.0792237451,
        0.0423282423, 0.8784686365, 0.0791661275,
        0.0423756549, 0.0784336000, 0.8791429738);
    static const float3x3 kAgxOutset = float3x3(
         1.1968790051, -0.0980208811, -0.0990297441,
        -0.0528968518,  1.1519031299, -0.0989611768,
        -0.0529716355, -0.0980434501,  1.1510736726);
    const float agxCeil = max(peakRatio, 3.0);
    float3 v = mul(kAgxInset, max(preY, 0.0));
    if (autoRel) {
        v = autoHueRolloff3(v, agxCeil, sceneNits);
    } else {
        v = doKnee ? kneeRolloff(v, agxCeil) : anchoredShoulder(v, agxCeil, ANCHOR, SHOULDER_COMPRESSION);
    }
    const float vMax = max(max(v.r, v.g), v.b);
    const float tOut = saturate((vMax - 1.0) / max(agxCeil - 1.0, 0.25));
    float3 outRgb = lerp(max(mul(kAgxOutset, v), 0.0), v, tOut);
    const float outMax0 = max(max(outRgb.r, outRgb.g), outRgb.b);
    const float gWhite = 1.0 - 1.0 / (0.08 * max(prePeak - outMax0, 0.0) + 1.0);
    outRgb = lerp(outRgb, outMax0.xxx, gWhite);
    const float targetPeak = autoRel ? autoHueRolloff(prePeak, peakRatio, sceneNits)
                           : doKnee ? kneeRolloff(prePeak.xxx, peakRatio).x
                                    : anchoredShoulder(prePeak.xxx, peakRatio, ANCHOR, SHOULDER_COMPRESSION).x;
    const float outMax = max(max(outRgb.r, outRgb.g), outRgb.b);
    if (outMax > 0.0) outRgb *= targetPeak / outMax;
    return outRgb;
}
#endif

#if HDR_TONE_GRADING || defined(EDVR_LIVE_NITS)
float3 signPow(float3 x, float e) { return sign(x) * pow(abs(x), e); }

// RenoDX ApplyLUT for Vanilla+: compress the brightest channel to 1.0 with the
// shoulder (anchored at mid grey) so the LUT sees its 0..1 domain, sample it as
// the game does, blend by strength, then undo the compression. Gamma in and out.
float3 gameLut(float3 g) {
    const float strength = cb2[11].x;
    if (strength == 0.0) return g;
    float3 lin = signPow(g, DISPLAY_GAMMA);
    float m = max(max(lin.r, lin.g), lin.b);
    float scale = (m > ANCHOR) ? anchoredShoulder(m.xxx, 1.0, ANCHOR, SHOULDER_COMPRESSION).x / m : 1.0;
    float3 inG = signPow(lin * scale, 1.0 / DISPLAY_GAMMA);
    const float texel = cb2[0].x;
    float3 outG = t0.Sample(s0, saturate(inG) * (1.0 - texel) + 0.5 * texel).rgb;
    outG = lerp(inG, outG, strength);
    return signPow(signPow(outG, DISPLAY_GAMMA) / scale, 1.0 / DISPLAY_GAMMA);
}

// The game's display grading, in gamma space, in the game's order.
float3 gameGrading(float3 g) {
    g = signPow(g, HDR_TONE_GAMMA_EXP);                  // the game's gamma setting (the shop's: 2.2)
    g = gameLut(g);                                      // colour LUT
    g = g * cb2[10].y + cb2[9].y;                        // contrast and black lift
    float l = dot(g, float3(0.308600008, 0.609399974, 0.0820000023));
    return cb2[10].z * (g - l) + l;                      // saturation
}
#endif

#if HDR_TONE_FIXED_EXPOSURE
float4 m(float2 v0 : TEXCOORD1) : SV_Target {            // the shop's reads only xy, as the game's does
#else
float4 m(float3 v0 : TEXCOORD1) : SV_Target {
#endif
    float E = cb2[2].x;                                  // engine exposure

    float3 s = t1.Sample(s1, v0.xy).rgb;                 // full-res scene
    s = clamp(s * E, 0.0, FP16_HEADROOM * E);            // tokens 47-73
#if HDR_TONE_FIXED_EXPOSURE
    float f = cb2[7].x;                                  // the shop's fixed exposure
#else
    float f = autoExposure(v0.z);                        // tokens 116-267
#endif

#if HDR_TONE_NO_BLOOM
    // CRC 6BE69EF3: t1/s1 and b2 only for the scene-referred chain.
    // No bloom blend and no post-blend clamp before channel gain.
    float3 sceneLin = f * s;
#else
    float3 b = t2.Sample(s2, v0.xy).rgb;
    b = clamp(b * E, 0.0, FP16_HEADROOM * E);
    // Bloom / scene blend, tokens 414-446.
    float w  = cb2[1].w;
    float bw = (w >= 0.0) ? w        : 1.0;
    float sw = (w >= 0.0) ? (1.0 - w) : 1.0;
    float3 sceneLin = f * (bw * b + sw * s);

    sceneLin  = clamp(sceneLin, 0.0, FP16_HEADROOM * E); // tokens 456-466
#endif
    sceneLin *= cb2[6].y;                                // token 473, channel gain

    // ---- RenoDX display transform, keeping its gamma encode ----
#ifdef EDVR_LIVE_NITS
    // edvrNits.w (2026-11-16): 0 (unbound) = the switches compiled in; otherwise 1 + 2 x hue + 4 x grading + 8 x knee + 16 x late
    // release, from advanced.hdr_highlights, hdr_grading, hdr_rolloff and hdr_release, live. Uniform across the draw, so the branches
    // cost nothing per pixel.
    const uint liveFlags = (uint)(edvrNits.w + 0.5);
    if ((liveFlags & 64) != 0) {
        const float hot = max(max(sceneLin.r, sceneLin.g), sceneLin.b) / INFLECTION_X;   // x mid grey
        if (hot > 10.0) {
            uint prev;
            InterlockedMax(edvrSceneMax[0], asuint(hot), prev);
            InterlockedAdd(edvrSceneMax[1], 1u, prev);
            if (hot > 30.0) InterlockedAdd(edvrSceneMax[2], 1u, prev);
            if (hot > 100.0) InterlockedAdd(edvrSceneMax[3], 1u, prev);
            if (hot > 300.0) InterlockedAdd(edvrSceneMax[4], 1u, prev);
            if (hot > 1000.0) InterlockedAdd(edvrSceneMax[5], 1u, prev);
            if (hot > 3000.0) InterlockedAdd(edvrSceneMax[6], 1u, prev);
        }
    }
    const bool sceneLight = (liveFlags & 32) != 0;
    const bool autoRel = (liveFlags & 128) != 0;
    float3 y = autoRel ? autoReleaseCurve(sceneLin, (liveFlags & 2) != 0)   // the hue setting, as doHue below reads it
             : sceneLight ? sceneLin * SCENE_GAIN : (liveFlags & 16) != 0 ? vanillaPlusLate(sceneLin) : vanillaPlus(sceneLin);
#else
    float3 y = vanillaPlus(sceneLin);
#endif
#ifdef EDVR_LIVE_NITS
    // Scene light leaves the game's grading out: it is made for the curve's output, 0 to 1.
    const bool doGrading = liveFlags != 0 ? (liveFlags & 4) != 0 && !sceneLight : HDR_TONE_GRADING != 0;
    const bool doHue = liveFlags != 0 ? (liveFlags & 2) != 0 : HDR_TONE_HUE_PRESERVE != 0;
    const bool doKnee = liveFlags != 0 ? (liveFlags & 8) != 0 : HDR_TONE_KNEE != 0;
#else
    const bool doGrading = HDR_TONE_GRADING != 0;
    const bool doHue = HDR_TONE_HUE_PRESERVE != 0;
    const bool doKnee = HDR_TONE_KNEE != 0;
#endif
#if HDR_TONE_GRADING || defined(EDVR_LIVE_NITS)
    if (doGrading)
        y = max(signPow(gameGrading(signPow(y, 1.0 / DISPLAY_GAMMA)), DISPLAY_GAMMA), 0.0);
#endif
#ifdef EDVR_LIVE_NITS
    const float3 preY = y;
    const float liveSceneNits = edvrNits.x > 0.0 ? edvrNits.x : DIFFUSE_WHITE_NITS;
    if (autoRel) {
        // Auto fits the display itself. channel: its curve reaches the peak at the level it keeps, so only the clip is left, per
        // channel. hue: Vivid's curve came through, rolled off in PQ space with AgX highlight path-to-white (HUD re-issue stays pure hue).
        if (doHue) {
            if (edvrRelease.w <= 0.0) {
                y = applyAgxHighlights(preY, PEAK_RATIO, liveSceneNits, true, doKnee);
            } else {
                const float peakChannel = max(max(y.r, y.g), y.b);
                const float rolled = autoHueRolloff(peakChannel, PEAK_RATIO, liveSceneNits);
                y *= peakChannel > 0.0 ? rolled / peakChannel : 1.0;
            }
        } else {
            y = min(y, PEAK_RATIO);
        }
    } else
#endif
    if (doHue) {
        // Below ANCHOR the shoulder is the identity, so only highlights change.
#ifdef EDVR_LIVE_NITS
        if (edvrRelease.w <= 0.0) {
            y = applyAgxHighlights(preY, PEAK_RATIO, liveSceneNits, false, doKnee);
        } else
#endif
        {
            float peakChannel = max(max(y.r, y.g), y.b);
            if (doKnee) {
                float rolledPeak = kneeRolloff(peakChannel.xxx, PEAK_RATIO).x;
                y *= (peakChannel > KNEE_FRACTION * PEAK_RATIO) ? rolledPeak / peakChannel : 1.0;
            } else {
                float shoulderedPeak = anchoredShoulder(peakChannel.xxx, PEAK_RATIO, ANCHOR,
                                                        SHOULDER_COMPRESSION).x;
                y *= (peakChannel > ANCHOR) ? shoulderedPeak / peakChannel : 1.0;
            }
        }
    } else {
        y = doKnee ? kneeRolloff(y, PEAK_RATIO) : anchoredShoulder(y, PEAK_RATIO, ANCHOR, SHOULDER_COMPRESSION);
    }

#ifdef EDVR_LIVE_NITS
    // The cockpit HUD's own re-issue (advanced.hdr_hud_peak, 2026-12-02; edvrRelease.w, 0 for the scene): its brightest channel rolled
    // off by the knee towards the cap, in scene whites, and the colour scaled with it, so hologram edges keep their hue instead of
    // reaching the display's peak. Identity below 75% of the cap.
    if (edvrRelease.w > 0.0) {
        const float hudChannel = max(max(y.r, y.g), y.b);
        const float hudKnee = KNEE_FRACTION * edvrRelease.w;
        y *= hudChannel > hudKnee ? kneeRolloff(hudChannel.xxx, edvrRelease.w).x / hudChannel : 1.0;
    }
#endif

    y *= cb2[10].x;                                      // token 712, output scale
#ifdef EDVR_LIVE_NITS
    // The cockpit HUD's re-issue (edvrRelease.w > 0) tonemaps the HUD layer: premultiplied light, transmittance in alpha, cleared to
    // (0, 0, 0, 1). The game's grading lifts black (cb2[9].y, and its colour table), so an empty pixel came out as that lift, and the
    // door composite (colour + picture x transmittance) added it to the whole picture: UI quality on measured +0.002..0.003 of SDR
    // white everywhere, 2026-12-09 (hdr probe, concourse wall, AA on). The tone of black, weighted by how much of the picture shows
    // through, is taken back out: an empty pixel gives 0, an opaque HUD pixel keeps the lift the game's own draw would give it.
    if (edvrRelease.w > 0.0) {
        const float3 black = doGrading ? max(signPow(gameGrading(float3(0.0, 0.0, 0.0)), DISPLAY_GAMMA), 0.0) * cb2[10].x : float3(0.0, 0.0, 0.0);
        const float transmit = saturate(t1.Sample(s1, v0.xy).a);
        y = max(y - black * transmit, 0.0);
    }
#endif

#if !HDR_TONE_FIXED_EXPOSURE
    if (cb2[15].y != 0.0) y = 0.0;                       // token 740, fade out (the shop's has none; its buffer ends at cb2[11])
#endif

    // Gamma ENCODE, exactly as RenoDX's tonemap.hlsli ends
    // ApplyPostLUTToneMap:  return gamma::EncodeSafe(tonemapped, 2.2f);
    //
    // This is NOT cosmetic, it is the domain contract. Everything else in
    // Elite's backbuffer is display-referred (gamma 2.2):
    //   - the vanilla tone pass wrote a viewFmt=28 UNORM view, so the ROP
    //     clamped to [0,1] and stored display-referred values; its own
    //     cb2[9].z*2.2 stage is 0.454545*2.2 = 1.0, i.e. a no-op, because the
    //     y0 quartic is already a display-referred curve;
    //   - 2F04633E (video) ends in an exp2/gamma encode;
    //   - the menu/UI arrives as a separate BC1 overlay (t0, fmt70) that the
    //     1AD30D44 composite writes out unchanged.
    // Emitting scene-linear from this one writer while every other writer
    // emits display-referred values puts two domains in one buffer, and macOS
    // reads R16G16B16A16_FLOAT as LINEAR scRGB where 1.0 is SDR white, so a
    // mid-grey that Elite meant as 0.21 of white arrives as 0.5 of white.
    // The single decode to linear happens once, at Present, in the OUTDECODE
    // pass (OUTPUT_DECODE in src/edhdr.cpp) - RenoDX's FinalizeOutput slot.
    y = pow(max(y, 0.0), 1.0 / DISPLAY_GAMMA);
    return float4(y, 1.0);
})HLSL";

// map_tone_hdr_ps (ED-UP for Mac, 2026-12-05)
// The System and Galaxy maps' own tone pass, replaced: vs CFA91824129ECBBC with ps 9270C355389DA302 (len 1568, CRC32 7D1FB0C5,
// FNV-1a 753C024E1CF240D4), full screen into a 16-bit float target, then the game's final copy (which ED-UP's copy replacement scales
// as it does the world's). Read from the bytecode the capture build dumped (local only); the game's shader is a filmic curve with
// its own constants, not the world's tone, and it ended in a saturate, so the maps reached the display as SDR. Here it is the same
// curve up to a release, then the straight line it was heading along, then the knee to the display's peak; below the release the
// picture is the game's own. The bytecode, written out:
//     s = t0(uv) * E, b = clamp(t1(uv) * E, 0, 64500 E)                         E = cb2[2].x
//     x = cb2[1].w >= 0 ? s + cb2[1].w (b - s) : s + b;  x = clamp(x, 0, 64500 E) * cb2[7].x
//     h = ((x (A x + C B) + D E') / (x (A x + B) + D F) - E'/F) / W              A..D = cb2[3], E' F W = cb2[4].xyz
//     g = saturate(h^cb2[9].z * cb2[10].y + cb2[9].y)                             the game's gamma, contrast and lift
//     g = l + cb2[10].z (g - l), l = dot(g, (0.3086, 0.6094, 0.082));  rgb = g cb2[10].x;  a = clamp(t0(uv).a E, 0, 64500 E)
inline constexpr char kHdrMapToneReplacementPs[] = R"HLSL(
Texture2D<float4> t0 : register(t0);
SamplerState      s0 : register(s0);
Texture2D<float4> t1 : register(t1);
SamplerState      s1 : register(s1);
cbuffer           cb2 : register(b2) { float4 cb2[11]; };
#ifdef EDVR_LIVE_NITS
// The same nits buffer as the world's tone (hdr_output.cpp); unbound it reads 0 and the values compiled in stand.
cbuffer edvrHdrNits : register(b13) { float4 edvrNits; float4 edvrRelease; };
#endif
#ifndef PEAK_WHITE_NITS
#define PEAK_WHITE_NITS 1000.0
#endif
#ifndef DIFFUSE_WHITE_NITS
#define DIFFUSE_WHITE_NITS 203.0
#endif
#ifndef HDR_TONE_HUE_PRESERVE
#define HDR_TONE_HUE_PRESERVE 1
#endif
#ifndef HDR_TONE_KNEE
#define HDR_TONE_KNEE 1
#endif
#define PEAK_RATIO (PEAK_WHITE_NITS / DIFFUSE_WHITE_NITS)
#define KNEE_FRACTION 0.75
#define ANCHOR 0.163979921774
#define SHOULDER_COMPRESSION 1.5
#define DISPLAY_GAMMA 2.2
#define FP16_HEADROOM 64500.0
// Where the straight line takes over, following F8 HDR highlights (advanced.hdr_release): Auto at 30% of white (below); late at
// the curve's output at 60% of white, so everything the map shows below that is SDR's own and only what the curve squeezes towards its ceiling extends;
// Vivid (midgrey) at mid grey, as the world's tone releases there, so more of the map rises above SDR.
#define MAP_RELEASE_LATE 0.6
#define MAP_RELEASE_MIDGREY 0.163979921774
// Auto (2026-12-11): mid grey (0.164), matching flight's Auto release so System Map stars stretch further into HDR;
// map peak can be capped independently with advanced.hdr_map_peak_nits.
#define MAP_RELEASE_AUTO MAP_RELEASE_MIDGREY
#ifndef MAP_RELEASE_Y
#define MAP_RELEASE_Y MAP_RELEASE_LATE
#endif

float3 mapCurve(float3 x) {
    const float A = cb2[3].x, B = cb2[3].y, C = cb2[3].z, D = cb2[3].w, E = cb2[4].x, F = cb2[4].y;
    return ((x * (A * x + C * B) + D * E) / (x * (A * x + B) + D * F) - E / F) / cb2[4].z;
}
float mapCurveSlope(float x) {
    const float A = cb2[3].x, B = cb2[3].y, C = cb2[3].z, D = cb2[3].w, E = cb2[4].x, F = cb2[4].y;
    const float num = x * (A * x + C * B) + D * E, den = x * (A * x + B) + D * F;
    return ((2.0 * A * x + C * B) * den - num * (2.0 * A * x + B)) / (den * den * cb2[4].z);
}
// The input at which the curve reaches MAP_RELEASE_Y: the larger root of A(1-g)x^2 + B(C-g)x + D(E-gF) = 0, g = y W + E/F. 0 when
// the curve never gets there (its ceiling is lower) or the constants make no rising curve: then the curve stands alone, unclipped.
float mapRelease(float releaseY) {
    const float A = cb2[3].x, B = cb2[3].y, C = cb2[3].z, D = cb2[3].w, E = cb2[4].x, F = cb2[4].y;
    if (!(F != 0.0) || !(cb2[4].z > 0.0)) return 0.0;
    const float g = releaseY * cb2[4].z + E / F;
    const float a = A * (1.0 - g), b = B * (C - g), c = D * (E - g * F);
    const float disc = b * b - 4.0 * a * c;
    if (!(a > 1e-8) || !(disc >= 0.0)) return 0.0;
    const float x = (-b + sqrt(disc)) / (2.0 * a);
    return x > 0.0 && mapCurveSlope(x) > 0.0 ? x : 0.0;
}
float3 kneeRolloff(float3 x, float peak) {
    const float k = KNEE_FRACTION * peak;
    const float r = peak - k;
    float3 d = max(x - k, 0.0);
    return min(x, k) + r * d / (d + r);
}
float3 anchoredShoulder(float3 color, float peak, float anchor, float strength) {
    float3 shoulder_range = peak - anchor;
    float3 dist = max(color - anchor, 0.0);
    float3 flat_weight = exp2(-shoulder_range / (strength * dist));
    float3 denom = mad(dist, flat_weight, shoulder_range);
    return mad(shoulder_range, dist / denom, color - dist);
}
)HLSL"
R"HLSL(
#ifdef EDVR_LIVE_NITS
float mapPqFromNits(float nits) {
    const float y = pow(max(nits, 0.0) / 10000.0, 0.1593017578125);
    return pow((0.8359375 + 18.8515625 * y) / (1.0 + 18.6875 * y), 78.84375);
}
float mapNitsFromPq(float e) {
    const float ep = pow(max(e, 0.0), 1.0 / 78.84375);
    const float num = max(ep - 0.8359375, 0.0);
    return 10000.0 * pow(num / max(18.8515625 - 18.6875 * ep, 1e-9), 1.0 / 0.1593017578125);
}
#define MAP_AUTO_HUE_LEVEL 14.0
float mapAutoHueRolloff(float m, float P, float sceneNits) {
    const float K = min(1.0, 0.8 * P);
    if (!(m > K)) return m;
    const float S = max(sceneNits, 1.0);
    const float ek = mapPqFromNits(K * S);
    const float ep = mapPqFromNits(P * S);
    const float emax = mapPqFromNits(MAP_AUTO_HUE_LEVEL * S);
    const float em = mapPqFromNits(m * S);
    const float s = (emax - ek) / max(ep - ek, 1e-6);
    if (s <= 1.0) return min(m, P);
    const float a = 1.0 / (s - 1.0);
    const float T = (em - ek) / max(emax - ek, 1e-6);
    const float eout = ek + (ep - ek) * T * (1.0 + a) / (T + a);
    return min(mapNitsFromPq(eout) / S, P);
}
float3 mapAutoHueRolloff3(float3 v, float P, float sceneNits) {
    const float K = min(1.0, 0.8 * P);
    if (!(max(max(v.r, v.g), v.b) > K)) return v;
    const float S = max(sceneNits, 1.0);
    const float ek = mapPqFromNits(K * S);
    const float ep = mapPqFromNits(P * S);
    const float emax = mapPqFromNits(MAP_AUTO_HUE_LEVEL * S);
    const float s = (emax - ek) / max(ep - ek, 1e-6);
    if (s <= 1.0) return min(v, P);
    const float a = 1.0 / (s - 1.0);
    const float invSpan = 1.0 / max(emax - ek, 1e-6);
    const float epSpan = ep - ek;
    float3 r = v;
    if (v.r > K) { const float T = (mapPqFromNits(v.r * S) - ek) * invSpan; r.r = min(mapNitsFromPq(ek + epSpan * T * (1.0 + a) / (T + a)) / S, P); }
    if (v.g > K) { const float T = (mapPqFromNits(v.g * S) - ek) * invSpan; r.g = min(mapNitsFromPq(ek + epSpan * T * (1.0 + a) / (T + a)) / S, P); }
    if (v.b > K) { const float T = (mapPqFromNits(v.b * S) - ek) * invSpan; r.b = min(mapNitsFromPq(ek + epSpan * T * (1.0 + a) / (T + a)) / S, P); }
    return r;
}
float3 mapApplyAgxHighlights(float3 preY, float peakRatio, float sceneNits, bool autoRel, bool doKnee) {
    const float prePeak = max(max(preY.r, preY.g), preY.b);
    if (!(prePeak > 1.0)) return preY;
    static const float3x3 kAgxInset = float3x3(
        0.8424790623, 0.0784336000, 0.0792237451,
        0.0423282423, 0.8784686365, 0.0791661275,
        0.0423756549, 0.0784336000, 0.8791429738);
    static const float3x3 kAgxOutset = float3x3(
         1.1968790051, -0.0980208811, -0.0990297441,
        -0.0528968518,  1.1519031299, -0.0989611768,
        -0.0529716355, -0.0980434501,  1.1510736726);
    const float agxCeil = max(peakRatio, 3.0);
    float3 v = mul(kAgxInset, max(preY, 0.0));
    if (autoRel) {
        v = mapAutoHueRolloff3(v, agxCeil, sceneNits);
    } else {
        v = doKnee ? kneeRolloff(v, agxCeil) : anchoredShoulder(v, agxCeil, ANCHOR, SHOULDER_COMPRESSION);
    }
    const float vMax = max(max(v.r, v.g), v.b);
    const float tOut = saturate((vMax - 1.0) / max(agxCeil - 1.0, 0.25));
    float3 outRgb = lerp(max(mul(kAgxOutset, v), 0.0), v, tOut);
    const float outMax0 = max(max(outRgb.r, outRgb.g), outRgb.b);
    const float gWhite = 1.0 - 1.0 / (0.08 * max(prePeak - outMax0, 0.0) + 1.0);
    outRgb = lerp(outRgb, outMax0.xxx, gWhite);
    const float targetPeak = autoRel ? mapAutoHueRolloff(prePeak, peakRatio, sceneNits)
                           : doKnee ? kneeRolloff(prePeak.xxx, peakRatio).x
                                    : anchoredShoulder(prePeak.xxx, peakRatio, ANCHOR, SHOULDER_COMPRESSION).x;
    const float outMax = max(max(outRgb.r, outRgb.g), outRgb.b);
    if (outMax > 0.0) outRgb *= targetPeak / outMax;
    return outRgb;
}
#endif
// The whole pass on one pixel's samples: scene (t0, with its alpha) and bloom (t1).
float4 mapTone(float4 scene, float3 bloom) {
    const float E = cb2[2].x;
    const float cap = FP16_HEADROOM * E;
    const float4 s = scene * E;
    const float3 b = clamp(bloom * E, 0.0, cap);
    float3 x = cb2[1].w >= 0.0 ? s.rgb + cb2[1].w * (b - s.rgb) : s.rgb + b;
    x = clamp(x, 0.0, cap) * cb2[7].x;
    const float alpha = clamp(s.a, 0.0, cap);

#ifdef EDVR_LIVE_NITS
    // Non-map screens that share ps 9270C355389DA302 (the loading screen's spinning ship/SRV/character hologram, census 2026-12-11
    // 21:04:54) bind nitsMapSdrCb with edvrRelease.w = -2.0; System Map in sdr mode binds -1.0. Both run the game's vanilla SDR
    // curve and saturate. For the loading hologram (-2.0), when the output decode is gamma 2.2, pre-compensate sRGB -> 2.2 so the
    // hologram always decodes with the sRGB curve and keeps its intended brightness.
    if (edvrRelease.w < 0.0) {
        float3 hSdr = max(mapCurve(x), 0.0);
        float3 gSdr = saturate(pow(hSdr, cb2[9].z) * cb2[10].y + cb2[9].y);
        const float lSdr = dot(gSdr, float3(0.308600008, 0.609399974, 0.0820000023));
        gSdr = max(cb2[10].z * (gSdr - lSdr) + lSdr, 0.0) * cb2[10].x;
        if (edvrRelease.w < -1.5) {
            const uint f = (uint)(edvrNits.w + 0.5);
            if (((f >> 11u) & 7u) == 0u) {
                float3 s = saturate(gSdr);
                float3 lin = s <= 0.04045 ? s / 12.92 : pow((s + 0.055) / 1.055, 2.4);
                gSdr = pow(max(lin, 0.0), 1.0 / DISPLAY_GAMMA);
            }
        }
        return float4(min(gSdr, FP16_HEADROOM), alpha);
    }
#endif

    // The curve to the release, then its tangent there: same value, same slope, rising without a ceiling. edvrNits.w (live flags, as
    // the world's tone reads them): 16 late, 128 auto fitted.
#ifdef EDVR_LIVE_NITS
    const uint releaseFlags = (uint)(edvrNits.w + 0.5);
    const float releaseY = releaseFlags == 0u ? MAP_RELEASE_Y
                         : (releaseFlags & 128u) != 0u ? MAP_RELEASE_AUTO
                         : (releaseFlags & 16u) != 0u ? MAP_RELEASE_LATE : MAP_RELEASE_MIDGREY;
#else
    const float releaseY = MAP_RELEASE_Y;
#endif
    const float xr = mapRelease(releaseY);
    float3 h = mapCurve(x);
    if (xr > 0.0) h = x > xr ? releaseY + mapCurveSlope(xr) * (x - xr) : h;
    h = max(h, 0.0);

    // The game's gamma, contrast, lift and saturation, as it ran them, less the saturate.
    float3 g = max(pow(h, cb2[9].z) * cb2[10].y + cb2[9].y, 0.0);
    const float l = dot(g, float3(0.308600008, 0.609399974, 0.0820000023));
    g = max(cb2[10].z * (g - l) + l, 0.0);

    // Highlights to the display's peak, in scene whites, as the world's tone does (advanced.hdr_highlights, hdr_rolloff).
#ifdef EDVR_LIVE_NITS
    const uint liveFlags = releaseFlags;
    const bool doHue = liveFlags != 0u ? (liveFlags & 2u) != 0u : HDR_TONE_HUE_PRESERVE != 0;
    const bool doKnee = liveFlags != 0u ? (liveFlags & 8u) != 0u : HDR_TONE_KNEE != 0;
#else
    const bool doHue = HDR_TONE_HUE_PRESERVE != 0;
    const bool doKnee = HDR_TONE_KNEE != 0;
#endif
    // Decode SDR [0..1] with gamma 2.2, then continue on its C1 tangent (slope 2.2) above 1.0 so
    // map highlights grow linearly instead of exploding by g^2.2 (which made a single solar flare
    // ~6.4x brighter than the rest of the star body).
    float3 y = g <= 1.0 ? pow(g, DISPLAY_GAMMA) : 1.0 + DISPLAY_GAMMA * (g - 1.0);
#ifdef EDVR_LIVE_NITS
    // advanced.hdr_system_map_mode = expand (bit 14 = 16384): smooth C1 highlight expansion above 0.35
    // so System Map star bodies (~0.70-0.90) lift into HDR while AgX rolls off the additive flare.
    if ((liveFlags & 16384u) != 0u) {
        const float m = max(max(y.r, y.g), y.b);
        if (m > 0.35) {
            const float d = m - 0.35;
            const float mNew = 0.35 + d + 2.5 * d * d / (d + 0.5);
            y *= mNew / m;
        }
    }
#endif
    if (doHue) {
#ifdef EDVR_LIVE_NITS
        const bool autoRel = (liveFlags & 128u) != 0u;
        y = mapApplyAgxHighlights(y, PEAK_RATIO, DIFFUSE_WHITE_NITS, autoRel, doKnee);
#else
        const float peakChannel = max(max(y.r, y.g), y.b);
        if (doKnee) {
            y *= peakChannel > KNEE_FRACTION * PEAK_RATIO ? kneeRolloff(peakChannel.xxx, PEAK_RATIO).x / peakChannel : 1.0;
        } else {
            y *= peakChannel > ANCHOR ? anchoredShoulder(peakChannel.xxx, PEAK_RATIO, ANCHOR, SHOULDER_COMPRESSION).x / peakChannel : 1.0;
        }
#endif
    } else {
        y = doKnee ? kneeRolloff(y, PEAK_RATIO) : anchoredShoulder(y, PEAK_RATIO, ANCHOR, SHOULDER_COMPRESSION);
    }
    // Back to the game's display encoding, where the world's tone replacement leaves its image too, and its output scale.
    g = pow(max(y, 0.0), 1.0 / DISPLAY_GAMMA) * cb2[10].x;
    return float4(min(g, FP16_HEADROOM), alpha);
}

float4 m(float2 v0 : TEXCOORD1) : SV_Target {
    return mapTone(t0.Sample(s0, v0), t1.Sample(s1, v0).rgb);
}
)HLSL";

// copyscale_ps.hlsl
// The game's final-copy passthrough, replaced: it rescales the tone shader's
// 261-nit diffuse-white unit into the 500-nit graphics-white unit the output
// stage encodes from. Alpha is carried through unchanged.
inline constexpr char kHdrCopyScalePs[] = R"HLSL(
// copyscale_ps.hlsl - RenoDX-equivalent GameScale for the D6A846C8 copy path.
//
// Substituted at h_CreatePS for Elite's scene-copy pixel shader, matched on
// runtime-proven identity (from our own capture, vanillaplus-ed071ae-run1.log):
//     len   268
//     CRC32 D6A846C8
//     FNV   3C4D865B7031B44C
// The vanilla shader is a pure passthrough (sample t0; ret), confirmed by
// disassembly and by BACKWRITE srv=[27,-2,-2,-2] (it samples the fmt27 tone
// target and writes the backbuffer).
//
// RenoDX replaces this exact shader at runtime (ReShade.log PipelineShaderDetails
// "Replacing pipeline for 0xd6a846c8") with copy_0xD6A846C8.ps_5_0.hlsl, which is
// the vanilla passthrough plus one call:
//
//     o0.rgb = GameScaleAndGrain(o0.rgb, v0.xy);
//
// This file is that call, transcribed. RenoDX's GameScaleAndGrain
// (src/games/elitedangerous/common.hlsli) is:
//
//     color = gamma::DecodeSafe(color, 2.2f);
//     color = ApplyFilmGrain(...);                    // strength 0 here: omitted
//     if (type != 0) { BT2020 round-trip clamp at PEAK/DIFFUSE }
//     color *= DIFFUSE_WHITE_NITS / GRAPHICS_WHITE_NITS;
//     color = gamma::EncodeSafe(color, 2.2f);
//
// Omitted pieces, and why:
//   * Film grain: installed FxGrainStrength=0, so RenoDX multiplies by
//     CUSTOM_GRAIN_STRENGTH * 0.03 = 0. Do not invent grain.
//   * The BT2020 round-trip peak clamp: it clamps at PEAK/DIFFUSE = 6.0889,
//     far above anything the copy path carries in practice, and it exists to
//     bound the tonemap output, not to shape the copy. The tone shoulder
//     already bounds our output below it. Left out deliberately; the clamp
//     value is asserted by test, not applied here, so a future need is visible.
//
// WHAT THIS IS FOR. The tone shader emits display-referred values in
// diffuse-white units (1.0 = game diffuse white = 261 nits). The final output
// transform (OUTDECODE, RenoDX's FinalizeOutput slot) interprets the buffer in
// graphics-white units (1.0 = UI white = 500 nits). Without this scale the two
// ends disagree by 261/500 and every scene pixel arrives ~2x too bright in
// display-referred terms (~4x after the decode). This scale is the unit
// conversion between them. It MUST happen in linear light - DecodeSafe, scale,
// EncodeSafe - exactly as RenoDX orders it, with the curve the output decodes
// with (OUTDECODE_SRGB below). Scaling the gamma-encoded value
// directly would be a different (wrong) operation.
//
// Alpha passes through untouched, exactly as RenoDX's copy does.
//
// ENTRYPOINT CONTRACT: compiled by copyReplacementFor() in src/edhdr.cpp with
// entry "m" and profile ps_5_0. The name must stay "m".
// test/run_stage11_gamescale_test.sh enforces it.
Texture2D<float4> t0 : register(t0);
SamplerState      s0_s : register(s0);
// EDVR's live nits (2026-11-16, hdr_output.cpp): x scene white, y UI white, z peak. EDVR binds it for its own shaders' draws only;
// unbound it reads 0 and the nits macros fall back to the values compiled in.
#ifdef EDVR_LIVE_NITS
cbuffer edvrHdrNits : register(b13) { float4 edvrNits; };
#endif

// Working-oracle values from ED_RENO's installed ReShade.ini [renodx-preset1].
// NOT the public-source defaults (1000/203/203). EDVR passes both as macros
// (advanced.hdr_scene_nits, advanced.hdr_ui_nits); these are the fallbacks.
#ifndef DIFFUSE_WHITE_NITS
#define DIFFUSE_WHITE_NITS   261.0
#endif
#ifndef GRAPHICS_WHITE_NITS
#define GRAPHICS_WHITE_NITS  500.0
#endif
#define DISPLAY_GAMMA        2.2
// The curve the output transform decodes with (outdecode_ps.hlsl decodeDisplay, advanced.hdr_gamma). The scale must decode and
// encode with that same curve, or scene/UI stops being a pure gain: RenoDX uses 2.2 at both ends, and this port's default output
// decode is sRGB. With 2.2 here against an sRGB output (2026-11-24), the UI white leaked into the scene: at scene 203 the shadows
// came out 37% too bright with UI white 500, 87% with 1000, and exact only where the two whites were equal.
#ifndef OUTDECODE_SRGB
#define OUTDECODE_SRGB 1
#endif

// Output decode mode in edvrNits.w bits 11..13: 0 = gamma 2.2, 1 = sRGB, 2 = gamma 2.0, 3 = gamma 1.8, 4 = gamma 2.4 (all continue at 2.2 above 1.0).
uint gammaModeLive() {
#ifdef EDVR_LIVE_NITS
    const uint lf = (uint)(edvrNits.w + 0.5);
    return lf != 0u ? ((lf >> 11u) & 7u) : (OUTDECODE_SRGB != 0 ? 1u : 0u);
#else
    return OUTDECODE_SRGB != 0 ? 1u : 0u;
#endif
}

float3 decodeOut(float3 e) {
    const uint gm = gammaModeLive();
    if (gm == 1u) {
        float3 srgb = (e <= 0.04045) ? e / 12.92 : pow(max((e + 0.055) / 1.055, 1e-12), 2.4);
        return (e <= 1.0) ? srgb : pow(e, DISPLAY_GAMMA);
    }
    if (gm == 2u) return (e <= 1.0) ? pow(e, 2.0) : pow(e, DISPLAY_GAMMA);
    if (gm == 3u) return (e <= 1.0) ? pow(e, 1.8) : pow(e, DISPLAY_GAMMA);
    if (gm == 4u) return (e <= 1.0) ? pow(e, 2.4) : pow(e, DISPLAY_GAMMA);
    return pow(e, DISPLAY_GAMMA);
}

float3 encodeOut(float3 l) {
    const uint gm = gammaModeLive();
    if (gm == 1u) {
        float3 srgb = (l <= 0.0031308) ? l * 12.92 : 1.055 * pow(max(l, 1e-12), 1.0 / 2.4) - 0.055;
        return (l <= 1.0) ? srgb : pow(l, 1.0 / DISPLAY_GAMMA);
    }
    if (gm == 2u) return (l <= 1.0) ? pow(l, 1.0 / 2.0) : pow(l, 1.0 / DISPLAY_GAMMA);
    if (gm == 3u) return (l <= 1.0) ? pow(l, 1.0 / 1.8) : pow(l, 1.0 / DISPLAY_GAMMA);
    if (gm == 4u) return (l <= 1.0) ? pow(l, 1.0 / 2.4) : pow(l, 1.0 / DISPLAY_GAMMA);
    return pow(l, 1.0 / DISPLAY_GAMMA);
}

float4 m(float2 v0 : TEXCOORD0) : SV_Target {
    float4 c = t0.Sample(s0_s, v0.xy);

    // RenoDX GameScaleAndGrain, grain omitted (installed strength 0), on the output's curve:
    float3 lin = decodeOut(max(c.rgb, 0.0));            // DecodeSafe
    lin *= DIFFUSE_WHITE_NITS / GRAPHICS_WHITE_NITS;    // scene units -> UI units
    float3 enc = encodeOut(max(lin, 0.0));              // EncodeSafe

    return float4(enc, c.a);
}
)HLSL";

// outdecode_ps.hlsl
// The output stage's transform. OUTDECODE_PQ=1 gives ST 2084 / BT.2020 with
// 1.0 in = GRAPHICS_WHITE_NITS; OUTDECODE_PQ=0 gives linear scRGB with OUTDECODE_GAIN.
inline constexpr char kHdrOutDecodePs[] = R"HLSL(
// Final output only. The scratch remains Elite's gamma-2.2 encoded BT.709
// image; D7E/D6 and their FP16 resource chain are unchanged.
// Legacy mode: decode -> linear BT.709/scRGB, with optional presentation gain.
// PQ experiment: Reno FinalizeOutput semantics -> ST 2084 / BT.2020.
// PQ code values REQUIRE DXGI RGB_FULL_G2084_NONE_P2020; format FP16 alone
// does not establish the transfer function. Production enables this branch
// only alongside a successful SetColorSpace1. See output-domain audit.
Texture2D<float4> t0 : register(t0);
SamplerState      s0 : register(s0);
#define DISPLAY_GAMMA 2.2
// EDVR's live nits (2026-11-16, hdr_output.cpp): x scene white, y UI white, z peak. EDVR binds it for its own shaders' draws only;
// unbound it reads 0 and the nits macros fall back to the values compiled in.
#ifdef EDVR_LIVE_NITS
cbuffer edvrHdrNits : register(b13) { float4 edvrNits; };
#endif
#ifndef OUTDECODE_GAIN
#define OUTDECODE_GAIN 1.0
#endif
#ifndef OUTDECODE_PQ
#define OUTDECODE_PQ 0
#endif
#ifndef GRAPHICS_WHITE_NITS
#define GRAPHICS_WHITE_NITS 500.0
#endif
// How the game's display-encoded image becomes light. 1: the sRGB curve up to
// 1.0 (white), which is how macOS shows the SDR game through DXMT's sRGB layer
// and how Windows shows SDR content in HDR mode; its linear toe is far brighter
// near black than a pure power. Above 1.0 (HDR highlights) it continues as the
// 2.2 power: both curves are 1.0 at 1.0. 0: the 2.2 power throughout, as RenoDX
// does for a gamma-2.2 Windows monitor. advanced.hdr_gamma.
#ifndef OUTDECODE_SRGB
#define OUTDECODE_SRGB 1
#endif

float3 decodeDisplay(float3 encoded) {
    float3 a = abs(encoded);
#ifdef EDVR_LIVE_NITS
    const uint lf = (uint)(edvrNits.w + 0.5);
    const uint gm = lf != 0u ? ((lf >> 11u) & 7u) : (OUTDECODE_SRGB != 0 ? 1u : 0u);
#else
    const uint gm = OUTDECODE_SRGB != 0 ? 1u : 0u;
#endif
    float3 lin;
    if (gm == 1u) {
        float3 srgb = (a <= 0.04045) ? a / 12.92 : pow(max((a + 0.055) / 1.055, 1e-12), 2.4);
        lin = (a <= 1.0) ? srgb : pow(a, DISPLAY_GAMMA);
    } else if (gm == 2u) {
        lin = (a <= 1.0) ? pow(a, 2.0) : pow(a, DISPLAY_GAMMA);
    } else if (gm == 3u) {
        lin = (a <= 1.0) ? pow(a, 1.8) : pow(a, DISPLAY_GAMMA);
    } else if (gm == 4u) {
        lin = (a <= 1.0) ? pow(a, 2.4) : pow(a, DISPLAY_GAMMA);
    } else {
        lin = pow(a, DISPLAY_GAMMA);
    }
    return sign(encoded) * lin;
}

#if OUTDECODE_PQ
// D65 linear BT.709 -> D65 linear BT.2020. Product of Reno's
// XYZ_TO_BT2020_MAT and BT709_TO_XYZ_MAT (pinned source in audit).
static const float3x3 TO_2020 = float3x3(
    0.627403896, 0.329283038, 0.043313066,
    0.069097289, 0.919540395, 0.011362316,
    0.016391439, 0.088013308, 0.895595253);
float3 outputPQ(float3 encoded709) {
    // Reno DecodeSafe is sign-preserving. Clamp after conversion, as in
    // PQ EncodeSafe; clamping before the matrix changes mixed-sign colors.
    float3 linear709 = decodeDisplay(encoded709);
    float3 linear2020 = mul(TO_2020, linear709);
    // Absolute CONTENT nits enter here: pre-PQ 1 == UI (graphics) white.
    // No scRGB gain or H/P compensation in this branch. DXMT handles PQ.
    float3 nits = max(linear2020, 0.0) * GRAPHICS_WHITE_NITS;
#ifdef EDVR_LIVE_NITS
    // Nothing leaves brighter than the content peak ED-UP gives DXMT (edvrNits.z, the HDR10 metadata), and what would is scaled down
    // all three channels alike, so it keeps its colour. Above that peak DXMT's mapping and the display clip each channel on its own,
    // and a bright colour turns white: in Auto the peak is the display's own, so the cockpit HUD laid over bright parts of the picture
    // after the tone pass (2,049 / 3,453 / 1,310 nits on a green hologram's edge against a 1,600-nit peak, 2026-12-10) came out
    // white. Identity at and below the peak.
    if (edvrNits.z > 0.0) {
        const float hot = max(max(nits.r, nits.g), nits.b);
        if (hot > edvrNits.z) nits *= edvrNits.z / hot;
    }
#endif
    float3 p = pow(nits / 10000.0, 2610.0 / 16384.0);
    return pow((3424.0 / 4096.0 + (2413.0 / 128.0) * p) /
               (1.0 + (2392.0 / 128.0) * p), 2523.0 / 32.0);
}
#endif

float4 m(float4 pos : SV_Position) : SV_Target {
    // Identical-size point load; Boundary F state/routing/write masks retained.
    float4 c = t0.Load(int3(int2(pos.xy), 0));
#if OUTDECODE_PQ
    return float4(outputPQ(c.rgb), 1.0);
#else
    float3 lin = decodeDisplay(max(c.rgb, 0.0));
    return float4(lin * OUTDECODE_GAIN, 1.0);
#endif
}
)HLSL";

// outdecode_vs.hlsl
// The output stage's fullscreen triangle, from SV_VertexID, so the pass needs no
// input layout and no vertex buffer.
inline constexpr char kHdrOutDecodeVs[] = R"HLSL(
// outdecode_vs.hlsl - fullscreen triangle for the OUTDECODE pass. No vertex
// buffer: positions come from SV_VertexID, so the pass needs no input layout
// object and no per-draw vertex state from the caller.
//
// Covers clip space with one oversized triangle (-1,-1) (3,-1) (-1,3). Texel
// coordinates come from SV_Position in the pixel shader, so no interpolation is needed
// and the pass is exact at any backbuffer size.
//
// ENTRYPOINT CONTRACT: compiled with entry "m" and profile vs_5_0 by
// outputDecodeShaders() in src/edhdr.cpp. The name must stay "m".
// test/run_stage10_out_domain_test.sh enforces it.
// ===========================================================================
static const float2 kFullscreen[3] = {
    float2(-1.0, -1.0),
    float2( 3.0, -1.0),
    float2(-1.0,  3.0),
};

float4 m(uint vid : SV_VertexID) : SV_Position {
    return float4(kFullscreen[vid], 0.0, 1.0);
}
)HLSL";


// HDR calibration patterns (ED-UP for Mac, 2026-11-29; advanced.hdr_calibration). Drawn into the backbuffer after the output
// transform, so every patch is an absolute brightness whatever scene white, UI white and the peak say: PQ (ST 2084) code values,
// or linear scRGB (1.0 = 80 nits) when the swapchain is linear. Only the rectangle c2 names is written; the rest of the frame (the
// game, and the F8 card at the upper left) is left as it is. c0 = mode (1 peak, 2 SDR comparison), scene white, UI
// white, macOS's SDR white (scene white when there is no reading); c1 = PQ (1) or linear (0), the peak in effect, the highlight
// curve to undo for the SDR side (0 none, 1 knee on the brightest channel, 2 knee per channel), 0; c2 = the
// rectangle x, y, w, h.
//   peak:  twelve boxes at the F8 peak row's values (250..2000 nits), each inside a ring at 10000 (the most PQ can say). A box the
//          display shows brighter than anything it can show is lost in its ring; the brightest box still told apart from its ring
//          is the display's real peak. The box nearest the peak in effect has a marker under its label.
//   sdr:   the rectangle is the whole screen: its left half shown as the game would look in SDR (each pixel's light relative to
//          scene white, clipped at 1, at macOS's SDR white), the right half left HDR; a line marks the split and each half is
//          labelled SDR or HDR at the top. Scene white matches SDR where the midtones match.
inline constexpr char kHdrCalibrationCs[] = R"HLSL(
RWTexture2D<float4> target : register(u0);
// The probe's samples (advanced.hdr_calibration = probe): one float4 a pixel of the centre box, read back and logged.
RWStructuredBuffer<float4> probeOut : register(u1);
cbuffer calib : register(b0) { float4 c0; float4 c1; float4 c2; float4 c3; float4 c4; };   // c4: the auto release (xr, yr, k)

float pqEncode(float nits) {
    float y = saturate(nits / 10000.0);
    float ym = pow(y, 0.1593017578125);
    return pow((0.8359375 + 18.8515625 * ym) / (1.0 + 18.6875 * ym), 78.84375);
}
// Elite's own SDR curve (RenoDX ApplyVanillaTonemap, gamma out) and ED-UP's extension of it (vanillaPlus: released onto the tangent at
// the inflection), as the tone shader has them (the constants are its N0..D4 and INFLECTION_*). Per channel.
float sdrCurveGamma(float x) {
    const float num = (((x * 8.46800041 + 1.0) * x - 0.00295699993) * x + 0.000100400001) * x;
    const float den = (((x * 8.3604002 + 1.82270002) * x + 0.218899995) * x - 0.00211700005) * x + 3.67300017e-5;
    return max(num / den, 0.0);
}
// rel: advanced.hdr_release, 0 mid grey, 1 late, 2 scene light (no curve: a line through 0 and mid grey).
float extendedLinear(float x, int rel) {
    if (rel == 2) return max(x, 0.0) * (0.163979921774 / 0.119121851127);
    if (rel == 3) return x > c4.x ? c4.y * pow(max(x / max(c4.x, 1e-6), 1e-6), c4.z) : pow(max(sdrCurveGamma(x), 0.0), 2.2);
    const bool late = rel == 1;
    const float vanilla = pow(sdrCurveGamma(x), 2.2);
    const float d = max(x - (late ? 0.450302 : 0.119121851127), 0.0);
    const float tangent = late ? 0.734137 * d + 0.6 : 1.95752308422 * d + 0.163979921774;
    const float w = exp2(-0.0386582117104 / max(d * d, 1e-30));
    return max(vanilla + (tangent - vanilla) * w, 0.0);
}
// The game's SDR light for ED-UP's extended light y (scene-white units): the scene value x with extendedLinear(x) = y (it rises
// monotonically), then Elite's curve on x. Below the inflection the two curves agree, so y is returned as it is.
// The scene value x with extendedLinear(x, late) = y (it rises monotonically).
float sceneFromExtended(float y, int rel) {
    if (rel == 2) return max(y, 0.0) * (0.119121851127 / 0.163979921774);
    float lo = 0.0, hi = y + 1.0;
    [loop] for (int i = 0; i < 28; ++i) {
        const float mid = 0.5 * (lo + hi);
        if (extendedLinear(mid, rel) < y) lo = mid; else hi = mid;
    }
    return 0.5 * (lo + hi);
}
float sdrFromExtended(float y, int rel) {
    if (rel != 2 && y <= (rel == 3 ? 0.98 * c4.y : rel == 1 ? 0.59 : 0.16)) return y;   // below the release the two curves agree; scene light never does
    return min(pow(sdrCurveGamma(sceneFromExtended(y, rel)), 2.2), 1.0);
}
static const float3x3 kTo2020 = float3x3(0.627403896, 0.329283038, 0.043313066,
                                         0.069097289, 0.919540395, 0.011362316,
                                         0.016391439, 0.088013308, 0.895595253);
static const float3x3 kFrom2020 = float3x3(1.660491002, -0.587641138, -0.072849864,
                                           -0.124550474, 1.132899897, -0.008349423,
                                           -0.018150763, -0.100578898, 1.118729661);
float4 enc(float nits) { float v = c1.x > 0.5 ? pqEncode(nits) : nits / 80.0; return float4(v, v, v, 1.0); }
float3 pqDecodeNits(float3 e) {
    float3 ep = pow(saturate(e), 1.0 / 78.84375);
    return 10000.0 * pow(max(ep - 0.8359375, 0.0) / (18.8515625 - 18.6875 * ep), 1.0 / 0.1593017578125);
}
float3 pqEncode3(float3 nits) {
    float3 y = saturate(nits / 10000.0);
    float3 ym = pow(y, 0.1593017578125);
    return pow((0.8359375 + 18.8515625 * ym) / (1.0 + 18.6875 * ym), 78.84375);
}

// A 5 x 7 font: 0-9, the point, then S, D, R and H; seven rows of five bits a glyph, the top row first, bit 4 the left column.
static const uint kFont[105] = {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E, 0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E, 0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F, 0x1E, 0x01, 0x01, 0x0E, 0x01, 0x01, 0x1E, 0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02, 0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E, 0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E, 0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08, 0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E, 0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C, 0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E, 0x1E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x1E, 0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11, 0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11};
bool glyphLit(uint glyph, int2 cell) {
    if (cell.x < 0 || cell.x > 4 || cell.y < 0 || cell.y > 6) return false;
    return ((kFont[glyph * 7 + cell.y] >> (4 - cell.x)) & 1) != 0;
}
// The number `value` with `decimals` decimals, centred at `centre`, each glyph 5 x 7 cells of `scale` pixels and a cell apart.
bool numberLit(float2 p, float2 centre, float scale, float value, int decimals) {
    uint digits[8];
    int n = 0;
    uint whole = (uint)(value * (decimals == 2 ? 100.0 : decimals == 1 ? 10.0 : 1.0) + 0.5);
    int minDigits = decimals + 1;
    [loop] for (int i = 0; i < 6 && (whole > 0 || i < minDigits); ++i) { digits[n++] = whole % 10; whole /= 10; }
    int glyphs = n + (decimals > 0 ? 1 : 0);
    float width = (glyphs * 6 - 1) * scale;
    float2 o = p - float2(centre.x - 0.5 * width, centre.y - 3.5 * scale);
    if (o.y < 0 || o.y >= 7 * scale || o.x < 0 || o.x >= width) return false;
    int slot = (int)(o.x / (6 * scale));
    int2 cell = int2((int)((o.x - slot * 6 * scale) / scale), (int)(o.y / scale));
    // slot 0 is the leftmost glyph: the most significant digit; the point sits before the last `decimals` digits.
    int fromRight = glyphs - 1 - slot;
    uint glyph;
    if (decimals > 0 && fromRight == decimals) glyph = 10;
    else {
        int digit = (decimals > 0 && fromRight > decimals) ? fromRight - 1 : fromRight;
        glyph = digits[digit];
    }
    return glyphLit(glyph, cell);
}
// Three letters (glyphs a, b, c) centred at `centre`, cells of `scale` pixels.
bool wordLit(float2 p, float2 centre, float scale, uint a, uint b, uint c) {
    const float width = 17.0 * scale;
    float2 o = p - float2(centre.x - 0.5 * width, centre.y - 3.5 * scale);
    if (o.y < 0 || o.y >= 7 * scale || o.x < 0 || o.x >= width) return false;
    int slot = (int)(o.x / (6 * scale));
    int2 cell = int2((int)((o.x - slot * 6 * scale) / scale), (int)(o.y / scale));
    return glyphLit(slot == 0 ? a : slot == 1 ? b : c, cell);
}

// ED-UP's extended light, relative to scene white, for the BT.709 nits read back from the encoded picture: ED-UP's knee undone
// (c1.z: 0 none, 1 on the brightest channel, 2 per channel). Shared by the SDR comparison and the probe.
float3 extendedFromNits(float3 nits) {
    float3 x = max(nits, 0.0) / max(c0.y, 1.0);
    const float peakRatio = c1.y / max(c0.y, 1.0);
    const float k = 0.75 * peakRatio, r = peakRatio - k;
    if (c1.z > 1.5) {
        const float3 e = min(max(x - k, 0.0), 0.999 * r);
        x = x > k ? k + r * e / (r - e) : x;
    } else if (c1.z > 0.5) {
        const float m = max(max(x.r, x.g), x.b);
        if (m > k) {
            const float e = min(m - k, 0.999 * r);
            x *= (k + r * e / (r - e)) / m;
        }
    }
    return x;
}
float max3(float3 v) { return max(max(v.r, v.g), v.b); }
)HLSL" R"HLSL(
[numthreads(8, 8, 1)]
void m(uint3 id : SV_DispatchThreadID) {
    const float2 size = c2.zw;
    if (id.x >= (uint)size.x || id.y >= (uint)size.y) return;
    const uint2 px = uint2(c2.xy) + id.xy;
    const float2 p = float2(id.xy) + 0.5;
    const int mode = (int)(c0.x + 0.5);
    const float labelNits = c0.z;
    float4 colour = enc(0.0);
    if (mode == 1) {
        static const float kBox[12] = {250, 300, 350, 400, 450, 500, 600, 800, 1000, 1400, 1600, 2000};
        const float2 cell = size / float2(4, 3);
        const int2 ci = min(int2(p / cell), int2(3, 2));
        const int i = ci.y * 4 + ci.x;
        const float2 local = p - ci * cell;
        const float side = min(cell.x, cell.y * 0.6) * 0.8;
        const float2 boxCentre = float2(0.5 * cell.x, 0.36 * cell.y);
        const float2 d = abs(local - boxCentre);
        const float m = max(d.x, d.y);
        const float scale = max(2.0, floor(min(cell.x / 30.0, cell.y * 0.022)));
        const float labelY = boxCentre.y + 0.5 * side + 6.0 * scale;
        // The box nearest the peak in effect is marked: the peak is kept at least 1.25 x scene white, so a value below that runs as it.
        int nearest = 0;
        [unroll] for (int k = 1; k < 12; ++k) if (abs(kBox[k] - c1.y) < abs(kBox[nearest] - c1.y)) nearest = k;
        if (m < 0.25 * side) colour = enc(kBox[i]);
        else if (m < 0.5 * side) colour = enc(10000.0);
        else if (numberLit(local, float2(boxCentre.x, labelY), scale, kBox[i], 0)) colour = enc(labelNits);
        else if (i == nearest && abs(local.y - (labelY + 5.5 * scale)) < 0.5 * scale && abs(local.x - boxCentre.x) < 12.0 * scale)
            colour = enc(labelNits);
    } else if (mode == 2) {
        // The game's own picture, as SDR would show it, left of the middle: the HDR light relative to scene white, clipped at SDR
        // white, at macOS's SDR white. Two columns at the middle are the split line; each half is labelled at the top. The right
        // half is otherwise left as it is.
        const float half = floor(0.5 * size.x);
        const float scale = max(3.0, floor(size.y * 0.008));
        const float labelY = 8.0 * scale;
        const bool left = p.x < half - 1.0;
        if (abs(p.x - half) <= 1.0) {
            colour = enc(c0.w);
        } else if (wordLit(p, float2(left ? 0.5 * half : 1.5 * half, labelY), scale, left ? 11 : 14, 12, 13)) {
            colour = enc(c0.w);
        } else if (!left) {
            return;
        } else {
            const float4 hdr = target[px];
            float3 nits = c1.x > 0.5 ? pqDecodeNits(hdr.rgb) : max(hdr.rgb, 0.0) * 80.0;
            // PQ is BT.2020; the game, its SDR look and ED-UP's highlight curve are BT.709.
            if (c1.x > 0.5) nits = mul(kFrom2020, nits);
            // Relative to scene white, then ED-UP's knee undone (2026-12-01): it squeezed the brightest channel above 75% of the
            // peak, scaling the pixel with it (or each channel, c1.z = 2), so a bluish white's red and green came out of the SDR
            // half lower at a low peak than at a high one, and the peak setting showed on the SDR side. c1.z = 0: the shoulder
            // (renodx), not undone.
            const float3 x = extendedFromNits(nits);
            // The game's own SDR curve, channel by channel, where ED-UP's HDR had replaced its top with a straight line: cutting each
            // channel off at white instead turned a green hologram's rim white, which real SDR does not (2026-12-01). The game's
            // colour grading (applied after either curve) is not undone.
            const int rel = (int)(c1.w + 0.5);   // advanced.hdr_release: 0 midgrey, 1 late, 2 scene, 3 auto (fitted; c4)
            float3 sdr = float3(sdrFromExtended(x.r, rel), sdrFromExtended(x.g, rel), sdrFromExtended(x.b, rel)) * c0.w;
            if (c1.x > 0.5) sdr = mul(kTo2020, sdr);
            colour = float4(c1.x > 0.5 ? pqEncode3(sdr) : sdr / 80.0, hdr.a);
        }
    } else if (mode == 3) {
        // The probe (2026-12-01): a box of c3.x pixels a side at the centre, c3.y pixels in from the region's edge. Each pixel of it
        // is read, not drawn over: x the brightest BT.2020 channel in ED-UP's nits (what DXMT's EETF reads), y the game's SDR for it
        // relative to SDR white (Elite's curve, as the SDR comparison), z the brightest BT.2020 channel the other hdr_release
        // would give, in ED-UP's nits. Corner marks just outside the box show where it is.
        const float side = c3.x, margin = c3.y;
        const float2 q = p - margin;
        if (q.x >= 0.0 && q.y >= 0.0 && q.x < side && q.y < side) {
            const float4 hdr = target[px];
            const float3 n2020 = c1.x > 0.5 ? pqDecodeNits(hdr.rgb) : mul(kTo2020, max(hdr.rgb, 0.0) * 80.0);
            const float3 x = extendedFromNits(mul(kFrom2020, n2020));
            const int rel = (int)(c1.w + 0.5);
            const int otherRel = rel == 1 ? 0 : 1;   // late against mid grey; mid grey and scene light against late
            const float3 sdr = float3(sdrFromExtended(x.r, rel), sdrFromExtended(x.g, rel), sdrFromExtended(x.b, rel));
            const float3 other = float3(extendedLinear(sceneFromExtended(x.r, rel), otherRel),
                                        extendedLinear(sceneFromExtended(x.g, rel), otherRel),
                                        extendedLinear(sceneFromExtended(x.b, rel), otherRel)) * c0.y;
            probeOut[(uint)q.y * (uint)side + (uint)q.x] = float4(max3(n2020), max3(sdr), max3(mul(kTo2020, other)), 0.0);
            return;
        }
        const float thick = c3.z, arm = 0.25 * side;
        const float2 e = min(q + thick, side + thick - 1.0 - q);   // distance in from the marks' outer edge
        const float2 along = min(q, side - 1.0 - q);              // distance from the box's nearer corner, along each side
        const bool ring = min(e.x, e.y) >= 0.0 && min(e.x, e.y) < thick;
        if (!ring || along.x >= arm || along.y >= arm) return;
        colour = enc(c0.w);
    }
    target[px] = colour;
}
)HLSL";

}  // namespace edvr
