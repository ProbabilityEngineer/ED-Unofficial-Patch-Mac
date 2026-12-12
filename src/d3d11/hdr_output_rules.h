// fix.hdr's two decisions, as arithmetic.
//
// Which of the game's textures are created wide, and what format a view over a
// widened one gets, are the two places where being subtly wrong is invisible:
// a predicate that misses leaves the HDR clamped to SDR while every other log
// line still says the feature ran, and a view mapped wrongly shows up as a
// wrong-looking pass rather than as an error. Both are pure functions of a
// description, so they live here, in plain integers with no Windows headers,
// and a test can run them anywhere -- including on the machine the DLL is
// cross-built from.
//
// hdr_output.cpp holds the D3D11 side and does nothing with a desc that these
// functions do not decide.
#pragma once

#include <cmath>
#include <cstring>   // dxmtShownNits: PQ

namespace edvr {
namespace hdrrules {

// The DXGI format codes this feature cares about, by value, because a rule
// written in plain integers is a rule a test can reach without d3d11.h.
// Checked against dxgiformat.h.
// Plain unsigned, not an enum: hdr_output.cpp holds each of these to the real
// DXGI or D3D11 enumerator with a static_assert, and comparing two different
// enum types to do that is a warning in its own right.
constexpr unsigned kUnknown = 0;
constexpr unsigned kRgba16Typeless = 9;
constexpr unsigned kRgba16Float = 10;
constexpr unsigned kRgba8Typeless = 27;
constexpr unsigned kRgba8Unorm = 28;
constexpr unsigned kRgba8UnormSrgb = 29;
constexpr unsigned kRgba8Uint = 30;
constexpr unsigned kRgba8Snorm = 31;
constexpr unsigned kRgba8Sint = 32;
constexpr unsigned kBgra8Unorm = 87;
constexpr unsigned kBgrx8Unorm = 88;
constexpr unsigned kBgra8Typeless = 90;
constexpr unsigned kBgra8UnormSrgb = 91;

// D3D11_BIND_*, D3D11_RESOURCE_MISC_SHARED* and D3D11_USAGE_*, likewise by value.
constexpr unsigned kBindShaderResource = 0x8;
constexpr unsigned kBindRenderTarget = 0x20;
constexpr unsigned kBindUnorderedAccess = 0x80;
constexpr unsigned kMiscShared = 0x2;
constexpr unsigned kMiscSharedKeyedMutex = 0x100;
constexpr unsigned kMiscSharedNtHandle = 0x800;
constexpr unsigned kUsageDefault = 0;
constexpr unsigned kUsageStaging = 3;

// What a CreateTexture2D asks for, reduced to the fields the rule reads.
struct TextureAsk {
    unsigned format = kUnknown;
    unsigned bindFlags = 0;
    unsigned miscFlags = 0;
    unsigned usage = kUsageDefault;
    unsigned cpuAccessFlags = 0;
    unsigned sampleCount = 1;
    unsigned arraySize = 1;
};

// True when that texture is created R16G16B16A16_TYPELESS instead.
//
// The rule is the oracle's (RenoDX's Elite preset): an RGBA8-TYPELESS resource
// in the render-target class or the unordered-access class, upgraded with
// ignore_size. Format and bind flags only -- NO size test of any kind. Elite's
// real tone target is 2160x1396 against a 2336x1510 display, and an
// equality-with-the-backbuffer rule is exactly what used to miss it.
//
// The exclusions are this port's, not the oracle's, and each one is a case
// where widening would change a contract rather than a precision:
//   * multisample or array resources, which the post chain does not use and
//     whose wide forms are not covered by anything that has been tried;
//   * shared resources, whose format is part of the agreement with whoever
//     opens the handle;
//   * staging and CPU-visible resources, because somebody computes a row
//     pitch for those and widening doubles it.
inline bool widens(const TextureAsk& ask) {
    if (ask.format != kRgba8Typeless) return false;
    if (!(ask.bindFlags & (kBindRenderTarget | kBindUnorderedAccess))) return false;
    if (ask.sampleCount != 1 || ask.arraySize != 1) return false;
    if (ask.miscFlags & (kMiscShared | kMiscSharedKeyedMutex | kMiscSharedNtHandle))
        return false;
    if (ask.usage == kUsageStaging || ask.cpuAccessFlags != 0) return false;
    return true;
}

// An 8-bit RGBA or BGRA view format: the kind the game asks for over a target
// this feature widened, and over the FP16 backbuffer.
inline bool eightBitRgba(unsigned format) {
    switch (format) {
        case kRgba8Typeless: case kRgba8Unorm: case kRgba8UnormSrgb:
        case kRgba8Uint: case kRgba8Snorm: case kRgba8Sint:
        case kBgra8Typeless: case kBgra8Unorm: case kBgra8UnormSrgb: case kBgrx8Unorm:
            return true;
        default:
            return false;
    }
}

// Colour-compatible with R16G16B16A16_FLOAT: the UNORM forms, whose values
// mean the same thing in a wider container. A UINT, SNORM or SINT view is a
// reinterpretation of the bits and is NOT compatible.
inline bool exactlyCompatible(unsigned format) {
    switch (format) {
        case kRgba8Unorm: case kRgba8UnormSrgb:
        case kBgra8Unorm: case kBgra8UnormSrgb: case kBgrx8Unorm:
            return true;
        default:
            return false;
    }
}

inline bool wideResource(unsigned format) {
    return format == kRgba16Typeless || format == kRgba16Float;
}

// The format a view gets. `mapped` is written and true returned only when the
// view has to be rebuilt; false means pass the game's desc through untouched.
//
// `exact` says whether the mapping preserves what the view meant. False is not
// an error and must not refuse the create -- a refused create is fatal in
// Elite -- but it is worth a line in the log, because EDHDR's clone chain
// could serve such a view from the 8-bit original and this cannot.
inline bool viewFormat(unsigned resourceFormat, unsigned askedFormat, unsigned* mapped,
                       bool* exact) {
    if (!eightBitRgba(askedFormat)) return false;
    if (!wideResource(resourceFormat)) return false;
    if (mapped) *mapped = kRgba16Float;
    if (exact) *exact = exactlyCompatible(askedFormat);
    return true;
}

// ---- the display-mode retry ---------------------------------------------

// DXGI_ERROR_NOT_FOUND, by value, for the same reason the formats are.
constexpr unsigned kErrorNotFound = 0x887A0002u;

// Whether a failed FindClosestMatchingMode1 should be asked again in 8-bit.
//
// An FP16 swapchain has no FP16 DISPLAY mode, so the game's fullscreen path
// asks for one that cannot exist and is told so, over and over (940 times on
// the 2026-11-01 flight). The answer is to ask the same mode as
// R8G8B8A8_UNORM, which is the format the display actually scans out.
//
// Being too eager here is the quiet danger: a retry on a native validation
// failure would hide a real refusal behind a second call with different
// arguments, and a retry outside our own transaction would reach a chain this
// feature never upgraded. So all of it is required -- the one observed error
// code, our own format in the request, both buffers present, and no device
// filter (a request carrying one is a different question being asked).
inline bool retriesModeInEightBit(unsigned hr, bool insideOurTransaction,
                                  unsigned requestFormat, bool haveRequest, bool haveSelected,
                                  bool hasDeviceFilter) {
    if (!insideOurTransaction) return false;
    if (hr != kErrorNotFound) return false;
    if (!haveRequest || !haveSelected) return false;
    if (hasDeviceFilter) return false;
    return requestFormat == kRgba16Float;
}

// ---- which candidates widen (diagnostic) ----------------------------------

// advanced.hdr_widen: "all" (or empty) widens every candidate the rule above
// admits; otherwise a comma-separated list of candidate numbers, 1-based in
// creation order, as the "hdr: target #N" log lines number them. A number
// outside 1..64 or a word that is not a number is ignored. Returns true for
// "all"; otherwise *mask has bit (n-1) set for each listed n.
inline bool parseWidenList(const char* text, unsigned long long* mask) {
    *mask = 0;
    if (!text) return true;
    const char* p = text;
    while (*p == ' ' || *p == '\t') ++p;
    if (*p == 0) return true;
    if ((p[0] == 'a' || p[0] == 'A') && (p[1] == 'l' || p[1] == 'L') &&
        (p[2] == 'l' || p[2] == 'L') && (p[3] == 0 || p[3] == ' '))
        return true;
    while (*p) {
        unsigned n = 0;
        bool digits = false;
        while (*p >= '0' && *p <= '9') { n = n * 10 + unsigned(*p - '0'); digits = true; ++p; if (n > 1000) n = 1000; }
        if (digits && n >= 1 && n <= 64) *mask |= 1ull << (n - 1);
        while (*p && *p != ',') ++p;
        if (*p == ',') ++p;
        while (*p == ' ' || *p == '\t') ++p;
    }
    return false;
}

inline bool widenSelected(bool all, unsigned long long mask, unsigned candidate) {
    if (all) return true;
    return candidate >= 1 && candidate <= 64 && (mask >> (candidate - 1)) & 1ull;
}

// ---- the tone target, learned ---------------------------------------------
// Only the texture the tone shader draws into carries HDR values to the final
// copy (the 2026-11-11 census: every other candidate holds 8-bit content). Its
// creation order is not stable between sessions, so it is recognised by its
// shape instead: the census-proven tone target is learned at its first tone
// draw, saved, and from then on only creates of that shape are widened.

// advanced.hdr_widen.
enum class WidenMode { Auto, All, List };

// "auto" (or empty, or unset): learned shapes. "all": every candidate.
// Anything else: a candidate list (parseWidenList).
inline WidenMode parseWidenMode(const char* text, unsigned long long* mask) {
    *mask = 0;
    if (!text) return WidenMode::Auto;
    const char* p = text;
    while (*p == ' ' || *p == '\t') ++p;
    if (*p == 0) return WidenMode::Auto;
    auto word = [&](const char* w) {
        unsigned i = 0;
        for (; w[i]; ++i) {
            char c = p[i];
            if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
            if (c != w[i]) return false;
        }
        return p[i] == 0 || p[i] == ' ' || p[i] == '\t';
    };
    if (word("auto")) return WidenMode::Auto;
    if (word("all")) return WidenMode::All;
    parseWidenList(text, mask);
    return WidenMode::List;
}

// A texture's shape, everything a create asks for except the format.
struct TextureShape {
    unsigned width = 0, height = 0, bindFlags = 0, mipLevels = 0, miscFlags = 0;
    unsigned sampleCount = 1, arraySize = 1;
    bool operator==(const TextureShape& o) const {
        return width == o.width && height == o.height && bindFlags == o.bindFlags &&
               mipLevels == o.mipLevels && miscFlags == o.miscFlags &&
               sampleCount == o.sampleCount && arraySize == o.arraySize;
    }
};

constexpr unsigned kMaxToneShapes = 8;

// One line of the saved file: "tone W H bind mips misc samples array".
inline bool parseShapeLine(const char* line, TextureShape* out) {
    unsigned v[7] = {};
    const char* p = line;
    while (*p == ' ' || *p == '\t') ++p;
    if (!(p[0] == 't' && p[1] == 'o' && p[2] == 'n' && p[3] == 'e' && (p[4] == ' ' || p[4] == '\t')))
        return false;
    p += 4;
    for (int i = 0; i < 7; ++i) {
        while (*p == ' ' || *p == '\t') ++p;
        bool digits = false;
        unsigned long long n = 0;
        while (*p >= '0' && *p <= '9') { n = n * 10 + unsigned(*p - '0'); digits = true; ++p; if (n > 0xFFFFFFFFull) return false; }
        if (!digits) return false;
        v[i] = unsigned(n);
    }
    if (v[0] == 0 || v[1] == 0 || v[5] == 0 || v[6] == 0) return false;
    *out = TextureShape{v[0], v[1], v[2], v[3], v[4], v[5], v[6]};
    return true;
}

// Adds `shape` at the front (most recent first), dropping a duplicate and the
// oldest beyond kMaxToneShapes. Returns true when the list changed.
inline bool rememberShape(TextureShape* shapes, unsigned* count, const TextureShape& shape) {
    unsigned at = *count;
    for (unsigned i = 0; i < *count; ++i) if (shapes[i] == shape) { at = i; break; }
    if (at == 0 && *count > 0) return false;
    unsigned last = at < *count ? at : (*count < kMaxToneShapes ? *count : kMaxToneShapes - 1);
    for (unsigned i = last; i > 0; --i) shapes[i] = shapes[i - 1];
    shapes[0] = shape;
    if (at == *count && *count < kMaxToneShapes) ++*count;
    return true;
}

// How many of the learned shapes, newest first, are widened: the tone target's current shape and the one before it. The list
// keeps kMaxToneShapes, but widening every one of them cost memory for every size ever tried: ten resolution and Supersampling
// changes in one session (edvr_gfx_20261201_060843) took the widened textures alive from 27 (139 MB) to about 150 (400-560 MB),
// 1280x720 among them, which is also the size of the game's half-size effect targets at 2560x1440. A change to an older size is
// caught as it happens (a window resize or the game's Supersampling setter starts the learning), so it does not need widening
// in advance.
constexpr unsigned kWidenRecentShapes = 2;

// The tone target's shape predicted at launch (2026-12-02): Elite renders at floor(window x Supersampling), and every learned shape
// fits (1512x982 x 0.85 = 1285x834, x 0.75 = 1134x736). A launch at a size the file does not have, or no longer widens (only the
// newest kWidenRecentShapes are), had the game create its tone target 8-bit before ED-UP saw it, so HDR was clipped to SDR for the
// session (edvr_gfx_20261202_012112, 1285x834: every light one flat 605 nits). Nothing ED-UP could do in the session made the game
// re-create it (a WM_SIZE at the same size, and a 2 px window nudge, edvr_gfx_20261202_014800); a Supersampling change by hand did.
// `like` gives the fields other than the size (a learned shape's, or the tone target's usual RT|SRV, one mip). False when either
// input is unknown or out of the game's range.
inline bool predictToneShape(unsigned windowW, unsigned windowH, float supersampling, const TextureShape& like, TextureShape* out) {
    if (!out || windowW == 0 || windowH == 0 || !(supersampling >= 0.25f && supersampling <= 4.0f)) return false;
    TextureShape s = like;
    s.width = static_cast<unsigned>(std::floor(double(windowW) * double(supersampling) + 1e-3));
    s.height = static_cast<unsigned>(std::floor(double(windowH) * double(supersampling) + 1e-3));
    if (s.width == 0 || s.height == 0) return false;
    *out = s;
    return true;
}

// The display the HDR gate reads at launch (2026-12-02). The system's main display may be SDR and another HDR, or the reverse: the
// gate must read the one the game shows on. Under DXMT every DXGI output is one monitor with its own EDR state (dxgi_output.cpp:
// PQ BT.2020 when macOS gives it headroom). In order: the output the game's window is on, when the window exists at attach; else
// Elite's saved <Monitor> (DisplaySettings.xml, an output index: the one it opens borderless or fullscreen on); else the first.
// -1 is unknown for either input. why: 1 the window, 2 Elite's saved monitor, 3 the first output.
enum class LaunchDisplayWhy { Window = 1, SavedMonitor = 2, First = 3 };
inline int launchDisplayOutput(int windowOutput, int savedMonitor, int outputCount, LaunchDisplayWhy* why) {
    LaunchDisplayWhy w = LaunchDisplayWhy::First;
    int index = 0;
    if (windowOutput >= 0 && windowOutput < outputCount) {
        w = LaunchDisplayWhy::Window;
        index = windowOutput;
    } else if (savedMonitor >= 0 && savedMonitor < outputCount) {
        w = LaunchDisplayWhy::SavedMonitor;
        index = savedMonitor;
    }
    if (why) *why = w;
    return index;
}

// A small whole number from DisplaySettings.xml's text, as <Tag>N</Tag>. False when the tag is absent or holds no digits.
inline bool displaySettingsInt(const char* text, size_t n, const char* tag, int* out) {
    if (!text || !tag || !out) return false;
    const size_t len = std::strlen(tag);
    for (size_t i = 0; i + len < n; ++i) {
        if (std::memcmp(text + i, tag, len) != 0) continue;
        int v = 0, digits = 0;
        for (size_t j = i + len; j < n && digits < 6 && text[j] >= '0' && text[j] <= '9'; ++j, ++digits) v = v * 10 + (text[j] - '0');
        if (!digits) return false;
        *out = v;
        return true;
    }
    return false;
}

// The automatic release (advanced.hdr_release = auto, 2026-12-02). HDR fits the scene's highlights, from the release up to the
// brightest light it keeps (kAutoLevelMidGreys x mid grey), into the display's room above white (headroom = peak / scene white).
// The even share of that room gives every highlight the same compression in stops: k = ln(H / yr) / ln(X / xr). The release is
// the first point where Elite's curve compresses as much as that (its log-log slope falls to k): below it the game's curve keeps
// more contrast than the display could carry, and is left exactly as SDR; above it a power curve yr (x / xr)^k reaches the peak at
// X, with the curve's own slope at the join (no kink, by construction). The level: the brightest light measured that is part of the
// picture, 0.1% of it (2026-12-02, edvr_gfx_20261202_071853: a K star's glare 30-100, an O star's disc 50-100, a hangar floodlamp's
// glow ~25 x mid grey); sun glints reach ~300 but are an artefact of point lights (a reflection cannot be brighter than its
// source) and clip at the peak, as the stars' cores and lamps' emitters do. Scene units: 1 is scene white (SDR white).
constexpr float kAutoLevelMidGreys = 100.0f;
constexpr float kMidGreyIn = 0.119121851127f;   // INFLECTION_X: Elite's mid grey in, and out (0.164) below
constexpr float kMidGreyOut = 0.163979921774f;
inline double eliteCurveLinear(double x) {   // Elite's SDR curve (hdr_output_shaders.h sdrCurveGamma), to linear (2.2)
    const double num = (((x * 8.46800041 + 1.0) * x - 0.00295699993) * x + 0.000100400001) * x;
    const double den = (((x * 8.3604002 + 1.82270002) * x + 0.218899995) * x - 0.00211700005) * x + 3.67300017e-5;
    const double g = den != 0.0 ? num / den : 0.0;
    return g > 0.0 ? std::pow(g, 2.2) : 0.0;
}
inline double eliteCurveLogSlope(double x) {
    const double h = 1e-4, a = eliteCurveLinear(x * (1.0 + h)), b = eliteCurveLinear(x * (1.0 - h));
    return (a > 0.0 && b > 0.0) ? (std::log(a) - std::log(b)) / (std::log(1.0 + h) - std::log(1.0 - h)) : 0.0;
}
inline double eliteCurveInverse(double y) {   // the scene x with eliteCurveLinear(x) = y (rising)
    double lo = 1e-5, hi = 64.0;
    for (int i = 0; i < 80; ++i) {
        const double m = 0.5 * (lo + hi);
        if (eliteCurveLinear(m) < y) lo = m; else hi = m;
    }
    return 0.5 * (lo + hi);
}
struct AutoRelease {
    float xr = 0.450302f, yr = 0.6f, k = 0.0f;   // the release in scene x and in output (x scene white), and the power above it
    bool fitted = false;                        // false: no headroom reading (or none to speak of): 60% white is used
};
inline AutoRelease autoRelease(float headroom, float levelMidGreys = kAutoLevelMidGreys) {
    AutoRelease r;
    if (!(headroom > 1.02f) || !(levelMidGreys > 2.0f)) return r;
    const double H = headroom, X = double(levelMidGreys) * kMidGreyIn;
    // From mid grey up: the first y where the curve's slope is down to the even share. Never later than 98% of white or of the room.
    const double yMax = std::fmin(0.98, 0.98 * H);
    double y = kMidGreyOut;
    for (; y < yMax; y += 0.001) {
        const double x = eliteCurveInverse(y);
        if (x >= X) break;
        if (eliteCurveLogSlope(x) <= std::log(H / y) / std::log(X / x)) break;
    }
    if (y > yMax) y = yMax;
    const double x = eliteCurveInverse(y);
    if (!(x < X)) return r;
    r.xr = float(x);
    r.yr = float(y);
    r.k = float(std::log(H / y) / std::log(X / x));
    r.fitted = r.k > 0.0f;
    return r;
}
inline float autoReleaseOut(const AutoRelease& r, float x) {   // the curve auto gives, x scene white (the shader's, for tests)
    if (x <= r.xr) return float(eliteCurveLinear(x));
    return r.yr * std::pow(x / r.xr, r.k);
}

// Whether a candidate (one rules::widens admits) is widened in Auto mode.
// Learning -- nothing saved yet, or a miss this session -- widens everything.
inline bool widenInAuto(const TextureShape* shapes, unsigned count, const TextureShape& shape,
                        bool learning) {
    if (learning || count == 0) return true;
    for (unsigned i = 0; i < count && i < kWidenRecentShapes; ++i) if (shapes[i] == shape) return true;
    return false;
}

// ---- brightness ----------------------------------------------------------

// The three luminances the HDR shaders are built with, in nits.
//   scene: where the tone curve puts diffuse white (the "paper white").
//   ui:    where 1.0 of the game's 2D interface lands, and EDVR's menu with it.
//   peak:  where the tone curve's shoulder ends.
// PQ is absolute, and DXMT presents it at absolute luminance whatever the
// brightness slider says, so these are what the panel emits.
struct HdrNits {
    float scene = 0.0f;
    float ui = 0.0f;
    float peak = 0.0f;
    bool peakFromDisplay = false;  // peak came from the output's MaxLuminance
};

constexpr float kDefaultSceneNits = 261.0f;   // RenoDX Elite preset's diffuse white; unset now means auto, so this is auto's no-reading fallback
constexpr float kDefaultUiNits = 500.0f;      // RenoDX Elite preset's graphics white
constexpr float kFallbackPeakNits = 1000.0f;  // no usable display report, no ini value
constexpr float kMinWhiteNits = 80.0f;
constexpr float kMaxWhiteNits = 2000.0f;
constexpr float kMinPeakNits = 250.0f;   // 400 until 2026-11-29: a DisplayHDR 400 monitor that macOS clips near 418 needs room below it
constexpr float kMaxPeakNits = 10000.0f;
// The shoulder needs room above diffuse white; below this ratio it is a clip.
constexpr float kMinPeakOverScene = 1.25f;
constexpr float kMapAutoWhiteCapNits = 203.0f;

inline float clampNits(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }

// Auto map white caps at ITU-R BT.2408 reference white (203 nits) and leaves headroom below displayPeak.
inline float mapAutoWhiteNits(float sdrWhite, float displayPeak) {
    float w = clampNits(sdrWhite, kMinWhiteNits, kMaxWhiteNits);
    if (w > kMapAutoWhiteCapNits) w = kMapAutoWhiteCapNits;
    if (displayPeak > 0.0f && w * kMinPeakOverScene > displayPeak) w = displayPeak / kMinPeakOverScene;
    return clampNits(w, kMinWhiteNits, kMaxWhiteNits);
}

// The lowest peak that runs as chosen at this scene white (a lower one runs as this).
inline float peakFloorNits(float scene) { return scene * kMinPeakOverScene; }

// F8's peak bump (2026-11-30): a scene white raised past a fixed peak's floor moves the peak up with it, to the smallest of the row's
// choices (in nits, any order) that runs as chosen, or the floor rounded up when no choice is that high. 0 when the peak needs no bump:
// it is auto (0 or less) or already at or above the floor.
inline float peakBumpNits(float peak, float scene, const float* choices, int count) {
    const float floorNits = peakFloorNits(scene);
    if (peak <= 0.0f || peak + 0.5f >= floorNits) return 0.0f;
    float best = 0.0f;
    for (int i = 0; i < count; ++i)
        if (choices[i] + 0.5f >= floorNits && (best == 0.0f || choices[i] < best)) best = choices[i];
    if (best > 0.0f) return best;
    const float up = static_cast<float>(static_cast<int>(floorNits));
    return up < floorNits ? up + 1.0f : up;
}

// The peak F8 should hold at this scene white (2026-11-30): the peak the player picked, raised to the next choice that runs as chosen when
// the scene white needs it (peakBumpNits). So a raised scene white moves the peak up, a lowered one brings it back down, never below the
// pick. 0 when nothing is to be written: the pick is auto (0 or less), or the current peak (`current`, 0 for auto) is already that value.
inline float peakTrackNits(float picked, float current, float scene, const float* choices, int count) {
    if (picked <= 0.0f || current <= 0.0f) return 0.0f;
    const float bumped = peakBumpNits(picked, scene, choices, count);
    const float want = bumped > 0.0f ? bumped : picked;
    return want > current + 0.5f || want < current - 0.5f ? want : 0.0f;
}

// iniScene/iniUi/iniPeak are the configured values, 0 (or less) meaning
// "not set". displayPeak is DXGI_OUTPUT_DESC1::MaxLuminance, 0 when it could
// not be read. A configured peak wins; otherwise the display's report is used
// when it is plausible, else kFallbackPeakNits.
inline HdrNits resolveNits(float iniScene, float iniUi, float iniPeak, float displayPeak) {
    HdrNits n;
    n.scene = iniScene > 0.0f ? clampNits(iniScene, kMinWhiteNits, kMaxWhiteNits)
                              : kDefaultSceneNits;
    n.ui = iniUi > 0.0f ? clampNits(iniUi, kMinWhiteNits, kMaxWhiteNits) : kDefaultUiNits;
    if (iniPeak > 0.0f) {
        n.peak = clampNits(iniPeak, kMinPeakNits, kMaxPeakNits);
    } else if (displayPeak >= kMinPeakNits && displayPeak <= kMaxPeakNits) {
        n.peak = displayPeak;
        n.peakFromDisplay = true;
    } else {
        n.peak = kFallbackPeakNits;
    }
    if (n.peak < n.scene * kMinPeakOverScene) n.peak = n.scene * kMinPeakOverScene;
    return n;
}

// ---- display mapping by DXMT (advanced.hdr_rolloff = display, 2026-12-01) ----
// The tone curve stops fitting the picture to the display. It keeps the game's brightness up to a content ceiling (its knee at
// 75% of it), the swapchain's HDR10 metadata says that ceiling is the content's mastering peak, and DXMT's present shader maps
// the content to the display the window is on (BT.2408 EETF from the ceiling to macOS's potential EDR x 100, per display, at
// present time, composited or direct). hdr_peak_nits (no F8 row since 2026-12-01; an ini override) names the ceiling; auto is
// kContentPeakNits.
// What 4000 is: a content ceiling, HDR10's higher mastering level, chosen because it keeps highlight detail on both a 446-nit
// and a 1600-nit screen. It is not Elite's mastering level: Frontier graded Elite for SDR only, and the game's own light goes far
// above any ceiling (a sun's core), so the ceiling is how much of that range is kept and fitted. At 1000 a 446-nit display crushed
// everything above ~600 nits into 432-446 and a 1600-nit one stopped near 1000; at 4000 highlights stay apart on both (with DXMT's
// knee at the scene's or UI's white: 1500/2000/3000 -> 1356/1509/1593 on 1600).
// Why: fitting to a 446-nit display in the tone pass put everything above 335 nits into 110 (a neutron star's jet went flat,
// 2026-12-01), and nothing later could get it back.
// Not used with advanced.hdr_release = auto (the default since 2026-12-02): applyAutoRelease (hdr_output.cpp) then sets the peak to the
// display's own, 100 x potential EDR headroom, after this ceiling, so ED-UP's release curve does the fitting and DXMT's EETF passes through.
constexpr float kContentPeakNits = 4000.0f;
inline float displayMapPeakNits(float cfgPeak, float scene) {
    const float p = cfgPeak > 0.0f ? clampNits(cfgPeak, kMinPeakNits, kMaxPeakNits) : kContentPeakNits;
    return p < scene * kMinPeakOverScene ? scene * kMinPeakOverScene : p;
}

// What the elite-mac DXMT shows for content light `nits` (the brightest channel, BT.2020): its present shader's BT.2408 EETF in PQ
// from the content peak (the larger of the display's and the HDR10 metadata's) to the display's peak, with the knee raised to the
// reference white (capped at 90% of the display) and the rational roll-off above a raised knee (dxmt_command.metal EETF, the
// ProbabilityEngineer fork). For the probe (advanced.hdr_calibration = probe): it says what reached the screen, in the game's nits
// (before DXMT's current/potential EDR scale, which moves every value alike).
inline float pqFromNits(float nits) {
    const float y = std::pow((nits > 0.0f ? nits : 0.0f) / 10000.0f, 0.1593017578125f);
    return std::pow((0.8359375f + 18.8515625f * y) / (1.0f + 18.6875f * y), 78.84375f);
}
inline float nitsFromPq(float e) {
    const float ep = std::pow(e > 0.0f ? e : 0.0f, 1.0f / 78.84375f);
    const float num = ep - 0.8359375f;
    return 10000.0f * std::pow((num > 0.0f ? num : 0.0f) / (18.8515625f - 18.6875f * ep), 1.0f / 0.1593017578125f);
}
inline float dxmtShownNits(float nits, float contentPeak, float displayPeak, float refWhite) {
    if (!(nits > 0.0f)) return 0.0f;
    const float lw = contentPeak > displayPeak ? contentPeak : displayPeak;
    if (nits > lw) nits = lw;
    const float pw = pqFromNits(lw);
    const float maxLum = pqFromNits(displayPeak) / pw;
    float e = pqFromNits(nits) / pw;
    float ks = 1.5f * maxLum - 0.5f;
    bool raised = false;
    if (refWhite > 0.0f && maxLum < 1.0f) {
        const float ref = pqFromNits(refWhite < 0.9f * displayPeak ? refWhite : 0.9f * displayPeak) / pw;
        raised = ref > ks;
        if (raised) ks = ref;
    }
    if (e >= ks) {
        const float t = (e - ks) / (1.0f - ks);
        if (raised) {
            const float sl = (1.0f - ks) / ((maxLum - ks) > 1e-6f ? (maxLum - ks) : 1e-6f);
            e = sl <= 1.0f ? ks + (maxLum - ks) * t
                           : ks + (maxLum - ks) * t * (1.0f + 1.0f / (sl - 1.0f)) / (t + 1.0f / (sl - 1.0f));
        } else {
            const float t2 = t * t, t3 = t2 * t;
            e = (2 * t3 - 3 * t2 + 1) * ks + (t3 - 2 * t2 + t) * (1.0f - ks) + (-2 * t3 + 3 * t2) * maxLum;
        }
    }
    return nitsFromPq(e * pw);
}

// ---- automatic white from macOS EDR (2026-11-16) ----
// advanced.hdr_scene_nits / hdr_ui_nits = auto: the white follows macOS's SDR white, live, as the brightness slider and the
// display's ambient adaptation move it. The reading comes from DXMT's winemetal.dll (WMTGetDisplayDescription), which asks the
// window's NSScreen: current = maximumExtendedDynamicRangeColorComponentValue (the headroom over SDR white now), potential =
// maximumPotentialExtendedDynamicRangeColorComponentValue (the headroom at the lowest brightness; DXGI's MaxLuminance is this x 100),
// reference = maximumReferenceExtendedDynamicRangeColorComponentValue (non-zero only in a reference preset).
struct EdrReading {
    float current = 0.0f;
    float potential = 0.0f;
    float reference = 0.0f;
};

// A reading the white can follow. macOS reports current = 1 while no EDR content is on screen (the game's first frames, before the
// layer is tagged), which would read as "SDR white is the panel's peak": that is refused, not followed, when the panel has headroom.
inline bool edrUsable(const EdrReading& r) {
    const bool finite = r.current == r.current && r.potential == r.potential && r.current < 1e6f && r.potential < 1e6f;
    return finite && r.potential > 1.0f && r.potential <= 64.0f && r.current > 1.0f && r.current <= r.potential * 1.01f;
}

// The game's nits that land on macOS's SDR white. DXMT presents a PQ swapchain by decoding to nits, scaling by current/potential and
// encoding again (dxmt_presenter.cpp edr_scale, dxmt_command.metal fs_present_quad); macOS then shows PQ 100 nits at EDR 1.0, its
// SDR white (the step this does not read from source: the white-match test checks it). So SDR white = 100 x potential / current in
// the game's nits, and the brightest the panel shows is 100 x potential, at every brightness.
inline float edrSdrWhiteNits(const EdrReading& r) { return 100.0f * r.potential / r.current; }

// The brightest the panel shows, in the game's nits: 100 x potential EDR headroom (edrSdrWhiteNits above; DXMT reports the same as
// DXGI's MaxLuminance), clamped to the peak's range.
inline float edrPeakNits(const EdrReading& r) { return clampNits(100.0f * r.potential, kMinPeakNits, kMaxPeakNits); }

// The configured nits with the auto values put in (ED-UP for Mac, 2026-11-29: autoPeak, advanced.hdr_peak_nits = auto, follows the
// panel the reading is of). base is resolveNits' result (its values are the fallbacks while no usable reading exists); the peak
// keeps resolveNits' room-above-white rule.
inline HdrNits applyAutoNits(HdrNits base, bool autoScene, bool autoUi, bool autoPeak, const EdrReading& r) {
    if ((!autoScene && !autoUi && !autoPeak) || !edrUsable(r)) return base;
    const float white = clampNits(edrSdrWhiteNits(r), kMinWhiteNits, kMaxWhiteNits);
    if (autoScene) base.scene = white;
    if (autoUi) base.ui = white;
    if (autoPeak) {
        base.peak = edrPeakNits(r);
        base.peakFromDisplay = true;
    }
    if (base.peak < base.scene * kMinPeakOverScene) base.peak = base.scene * kMinPeakOverScene;
    return base;
}

// The auto whites alone (the peak as resolveNits left it).
inline HdrNits applyAutoWhite(HdrNits base, bool autoScene, bool autoUi, const EdrReading& r) {
    return applyAutoNits(base, autoScene, autoUi, false, r);
}

}  // namespace hdrrules
}  // namespace edvr
