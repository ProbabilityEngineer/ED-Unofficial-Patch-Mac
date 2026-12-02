// The game's haze and light cones, each on or off everywhere (visual.haze, visual.light_cones, 2026-12-02), and their count by place
// (advanced.haze_count). The two effects are the ones the concourse cull leaves out (concourse_cull_core.h kWithheldPs: "scatter" and
// "light cones"); here they are named the same way, by pixel shader, and left out on any draw while their row is off. Pure logic only:
// concourse_pane.cpp does the per-draw check and the 30 s line.
#pragma once

#include <cstdint>

namespace edvr::haze {

constexpr uint64_t kScatterPs = 0x41152F82C6E8BE1Full;      // fullscreen, additive, no depth test, reads only the depth (VS AFFEF018)
constexpr uint64_t kLightConesPs = 0x2519C9050946D545ull;   // additive, depth-tested volumes around lamps, n=384 (VS 1C506222)

// The bits the draw check reads. 0: nothing to do, and the draw pays for one load.
constexpr uint32_t kHazeOff = 1u << 0;
constexpr uint32_t kConesOff = 1u << 1;
constexpr uint32_t kCount = 1u << 2;
constexpr uint32_t kHunt = 1u << 3;   // TEMPORARY (diag.dust_hunt, 2026-12-02): the dust hunt's halving (concourse_pane.cpp)

constexpr uint32_t bitsOf(bool hazeOn, bool conesOn, bool count) noexcept {
    return (hazeOn ? 0u : kHazeOff) | (conesOn ? 0u : kConesOff) | (count ? kCount : 0u);
}

// Which of the two a pixel shader is: 0 scatter, 1 light cones, -1 neither.
constexpr int effectOf(uint64_t ps) noexcept { return ps == kScatterPs ? 0 : ps == kLightConesPs ? 1 : -1; }

// Whether a draw of that effect is left out under these bits.
constexpr bool leftOut(int effect, uint32_t bits) noexcept {
    return (effect == 0 && (bits & kHazeOff) != 0) || (effect == 1 && (bits & kConesOff) != 0);
}

// Where the commander is, from Status.json's Flags and Flags2 (journal documentation), for the count line. known: Status.json has been read.
constexpr uint32_t kFlagsDocked = 1u << 0, kFlagsLanded = 1u << 1, kFlagsSupercruise = 1u << 4, kFlagsHasLatLong = 1u << 21, kFlagsInSrv = 1u << 26;
constexpr uint32_t kFlags2OnFoot = 1u << 0, kFlags2InStation = 1u << 3, kFlags2OnPlanet = 1u << 4, kFlags2InHangar = 1u << 13, kFlags2Social = 1u << 14,
                   kFlags2Exterior = 1u << 15;
constexpr const char* placeOf(bool known, uint32_t flags, uint32_t flags2) noexcept {
    if (!known) return "unknown (no Status.json yet)";
    if (flags2 & kFlags2OnFoot) {
        if (flags2 & kFlags2InHangar) return "on foot, hangar";
        if (flags2 & kFlags2Social) return "on foot, concourse";
        if (flags2 & kFlags2InStation) return "on foot, station";
        if (flags2 & kFlags2OnPlanet) return (flags2 & kFlags2Exterior) ? "on foot, planet outside" : "on foot, planet inside";
        return "on foot";
    }
    if (flags & kFlagsInSrv) return "SRV";
    if (flags & kFlagsDocked) return "docked";
    if (flags & kFlagsLanded) return "landed";
    if (flags & kFlagsSupercruise) return "supercruise";
    if (flags & kFlagsHasLatLong) return "flying near a planet";
    if (flags == 0 && flags2 == 0) return "menu or loading";
    return "space";
}

}  // namespace edvr::haze
