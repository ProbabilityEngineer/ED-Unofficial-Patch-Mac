// The rows of the flat profile's F8 panel, in three tables: the Performance tab (kFlatPageRows, the panel's settings), the Visual tab
// (kFlatVisualRows, the [visual] options) and the Debug tab (kFlatDebugRows, two toggles every flat user may reach, labelled debug).
//
// menu.cpp builds the pages from them, and tools\flat_sharpen_test reads them to
// fail the build for any row whose key the flat profile's gate refuses
// (runtime_profile.h: runtimeProfileAllowsKey). A refused key raises no error:
// its getter answers 0 or "off", so the row shows a value that does nothing and
// the log says nothing. That is the failure this table exists to make loud.
//
// `read` says how the row's value reaches the panel and the code that acts on it:
//   Allowlist      through Config's getters, so the key must pass the gate;
//   RequestedMode  through Config::requestedTemporalMode(), which is the one
//                  read that bypasses it -- fix.temporal_aa, the mode itself.
//
// Order is the panel's: menu.cpp walks the generated schema (edvr.ini order) and
// keeps the rows that are named here, so a row is added by adding it here and
// giving it a `# ui:` line in edvr.ini.
#pragma once

#include <cstddef>
#include <cstdio>
#include <cstring>

namespace edvr {

enum class FlatRowRead { Allowlist, RequestedMode };

struct FlatPageRow {
    const char* section;
    const char* key;
    FlatRowRead read;
};

inline constexpr FlatPageRow kFlatPageRows[] = {
    {"fix", "temporal_aa",       FlatRowRead::RequestedMode},
    // AA on foot (2026-12-05): directly under AA in ship, as edup.ini orders it.
    {"fix", "temporal_aa_on_foot", FlatRowRead::Allowlist},
    {"fix", "render_sharpness",  FlatRowRead::Allowlist},
    {"fix", "ui_quality",        FlatRowRead::Allowlist},
    // HUD Anti-Aliasing (2026-10-24), directly under UI quality: flat only. Its `menu flat_performance` token (tools\gen_settings_schema.py) is a page VR's
    // menu builds none of, so the row is on this tab and not on VR's Performance page; the generator fails the build for a `flat_performance` row not listed here.
    {"fix", "hud_antialiasing",  FlatRowRead::Allowlist},
    {"fix", "optimized_stations", FlatRowRead::Allowlist},
    // Directly under Optimized stations, and dimmed while that is off (menu.cpp): `menu performance`, so VR's Performance page shows it too (VR culls a carrier only for now).
    {"fix", "station_window_distance", FlatRowRead::Allowlist},
    // Under it, and dimmed while Optimized stations is off (menu.cpp): the rooms behind a carrier's shut doors; also `menu performance`, on VR's page.
    {"fix", "skip_rooms_behind_doors", FlatRowRead::Allowlist},
    // Fast login (2026-12-02): fix.fast_login, the loading pumps keep their libcurl connection (net_keepalive.cpp). Takes a restart: the hooks go in once,
    // at start-up; the menu marks a change pending. After the [fix] rows above in edvr.ini, so it sits under Sharpening.
    {"fix", "fast_login", FlatRowRead::Allowlist},
    // The frame-rate readout and its copy in the menu card (2026-11-16): `menu performance`, so VR's page has them too (the yaw and pitch rows mean nothing on a
    // screen and stay VR's). They sit after the [fix] rows: the tab's order is edvr.ini's.
    {"menu", "fps_overlay", FlatRowRead::Allowlist},
    {"menu", "fps_overlay_lock", FlatRowRead::Allowlist},
};
inline constexpr size_t kFlatPageRowCount = sizeof(kFlatPageRows) / sizeof(kFlatPageRows[0]);

// The Visual tab (2026-10-22): the [visual] options that do something in flat, for every flat user (Fix tier). All are choices, all live:
//   intro_video  Intro movie  skip, or the game's own movie (flat, 2026-10-14). On the Performance tab until 2026-10-22, as fix.intro_video.
//                             Its `menu visual` token is the page VR's menu builds too (2026-10-27), so the row is on both Visual pages.
//   star_glow    Star glow    100 to 400 percent of the halo the game's own bloom draws around a star. Its `menu visual` token (2026-10-27) is the page
//                             VR's menu builds too: the headset reads the key since the VR port, so the row is on both Visual pages. A row only this tab
//                             should show would be `menu flat_visual`, a page VR builds none of, as `menu flat_performance` is for the Performance tab.
//   (particle_billboard, the Billboards row, was removed 2026-11-19: the flat profile always runs it steady; particle_fix.cpp.)
// The other `menu visual` rows (World scale, Intro background picture, Screen curve) are VR's: the flat gate (flat_profile_keys.h) refuses their keys, so a
// flat row for them would show a value that does nothing. They are not listed here.
// Order is the tab's: menu.cpp walks the generated schema (edvr.ini order) and keeps the rows named here, whatever page their token names.
// tools\gen_settings_schema.py fails the build for a row named here that the schema has no row for (no `menu` token, a key the code does not read).
inline constexpr FlatPageRow kFlatVisualRows[] = {
    {"visual", "intro_video", FlatRowRead::Allowlist},
    {"visual", "star_glow",   FlatRowRead::Allowlist},
    // Star light colour (2026-11-15): the sun's light keeps the star's colour far from it (flat_star_light.h). Live.
    {"visual", "star_light_colour", FlatRowRead::Allowlist},
    // Cockpit glass (2026-11-03): odyssey (the game's) or the Horizons 3.8 look, both profiles; its `menu visual` token is the page VR's menu builds too.
    {"visual", "cockpit_glass", FlatRowRead::Allowlist},
    // Legacy glass dirt (2026-11-05): how much dirt the legacy look draws, in percent. Dimmed unless cockpit_glass is legacy (menu.cpp cockpitGlassDirtRowDisabled).
    {"visual", "cockpit_glass_dirt", FlatRowRead::Allowlist},
    // Legacy glass lights (2026-11-06): which lights reach that dirt. Dimmed unless cockpit_glass is legacy, as the row above.
    {"visual", "cockpit_glass_lights", FlatRowRead::Allowlist},
    // Haze and Light cones (2026-12-02): the game's scatter and lamp cones, each left out everywhere when off (haze_toggle.h). Live.
    {"visual", "haze", FlatRowRead::Allowlist},
    {"visual", "light_cones", FlatRowRead::Allowlist},
    // Normal-space dust appearance (2026-12-02): gain adds additive copies, offset copy adds one small viewport-offset copy.
    // Beside the other scene effects, not after the HDR rows where a scroll hid them. Both live, menu visual, and affect flat/vscreen dust draws.
    {"fix", "normal_space_dust_gain", FlatRowRead::Allowlist},
    {"fix", "normal_space_dust_offset_copy", FlatRowRead::Allowlist},
    // Character motion (2026-11-14): on-foot characters' own motion for the temporal AA (the second skin, engine_velocity.cpp). Live.
    {"fix", "character_motion", FlatRowRead::Allowlist},
    // HDR output (2026-11-15): fix.hdr, takes a restart (the swapchain's format is settled when it is created); the menu marks a change pending.
    {"fix", "hdr", FlatRowRead::Allowlist},
    // HDR whites (2026-11-18): auto (macOS's SDR white, live) or a value in nits; advanced.hdr_*_nits, live (hdr_output.cpp refreshSettings).
    // Dimmed unless HDR is running (menu.cpp hdrWhiteRowDisabled), so also until the restart after HDR output is switched on.
    {"advanced", "hdr_scene_nits", FlatRowRead::Allowlist},
    // HDR UI white: a row until 2026-12-01; it follows scene white now (an ini override remains).
    // HDR peak and HDR highlight curve: rows until 2026-12-01. ED-UP now picks the curve (DXMT maps the display where it can, the knee
    // otherwise) and the peak (a 4000-nit content ceiling, or the display's peak for the knee); both keys stay as ini overrides.
    // HDR highlights (2026-12-01; "HDR highlights from" until 2026-12-02): advanced.hdr_release; since 2026-12-02 Auto (fitted to the display) or Vivid (midgrey, RenoDX's), late
    // and scene ini only; live, dimmed like the whites.
    {"advanced", "hdr_release", FlatRowRead::Allowlist},
    // HDR calibration patterns (2026-11-29): advanced.hdr_calibration, off | peak | sdr | probe; live, dimmed like the whites.
    {"advanced", "hdr_calibration", FlatRowRead::Allowlist},
    // HDR probe (2026-12-02): advanced.hdr_probe, the centre probe as an on/off switch; live. Shown only while advanced.hdr_probe_row is on
    // (menu.cpp addFlatVisualRows, read as F8 opens: the flat pages are rebuilt at every open). Not dimmed: the probe reads the SDR picture too.
    {"advanced", "hdr_probe", FlatRowRead::Allowlist},
    // HDR HUD highlights: a row 2026-12-02 to 2026-12-04; advanced.hdr_hud_peak is 1.0 by default and an ini override now.
};
inline constexpr size_t kFlatVisualRowCount = sizeof(kFlatVisualRows) / sizeof(kFlatVisualRows[0]);

// The Controls tab's settings, below its key rows (2026-12-01; the tab was Hotkeys).
inline constexpr FlatPageRow kFlatControlsRows[] = {
    // Mouse recentre: the hidden cursor kept off the display's edge (input_gate.cpp inputGateMouseRecentreTick). Live. On Visual until 2026-12-01.
    {"fix", "mouse_recentre", FlatRowRead::Allowlist},
};

// The Debug tab (2026-10-16). Both are [advanced] keys with `menu debug` on their ui: line in edvr.ini (a per-key exception of
// tools\gen_settings_schema.py, MENU_ADVANCED_EXCEPTIONS), both toggles, both live, both off by default:
//   flat_cpu_timing   CPU timing in the log   the census's clocks (flat_cpu.h Census::setClocks, flat_runtime.cpp)
//   flat_refusal_view Motion source view      the prep's per-pixel class painted over the resolved image
// Order is the tab's: menu.cpp walks the generated schema (edvr.ini order) and keeps the `debug` rows named here.
inline constexpr FlatPageRow kFlatDebugRows[] = {
    {"advanced", "flat_cpu_timing",   FlatRowRead::Allowlist},
    {"advanced", "flat_refusal_view", FlatRowRead::Allowlist},
    // Haze count in the log (2026-12-02): advanced.haze_count, the 30 s "haze count" line (concourse_pane.cpp logHaze). Live, off by default.
    {"advanced", "haze_count", FlatRowRead::Allowlist},
    // HDR scene light in the log (2026-12-02): advanced.hdr_scene_log, the 30 s "hdr scene light" line. Live, off by default. After haze_count: edvr.ini order.
    {"advanced", "hdr_scene_log", FlatRowRead::Allowlist},
    // HDR A/B evaluation switches (live, Debug tab): transfer curve, OKLab highlight chroma roll-off, unified map Auto curve.
    {"advanced", "hdr_gamma", FlatRowRead::Allowlist},
    {"advanced", "hdr_chroma_rolloff", FlatRowRead::Allowlist},
    {"advanced", "hdr_map_curve", FlatRowRead::Allowlist},
};
inline constexpr size_t kFlatDebugRowCount = sizeof(kFlatDebugRows) / sizeof(kFlatDebugRows[0]);
// The generated page name the Debug rows carry (the `menu debug` token).
inline constexpr const char* kFlatDebugPage = "debug";
// The tabs, in order: Performance (the existing page), Visual, then Debug. Debug is always last.
inline constexpr const char* kFlatTabNames[] = {"Performance", "Visual", "Debug"};
inline constexpr size_t kFlatTabCount = sizeof(kFlatTabNames) / sizeof(kFlatTabNames[0]);

inline bool flatDebugHasRow(const char* section, const char* key) {
    for (const FlatPageRow& r : kFlatDebugRows) {
        if (std::strcmp(r.section, section) == 0 && std::strcmp(r.key, key) == 0) return true;
    }
    return false;
}
inline bool flatVisualHasRow(const char* section, const char* key) {
    for (const FlatPageRow& r : kFlatVisualRows) {
        if (std::strcmp(r.section, section) == 0 && std::strcmp(r.key, key) == 0) return true;
    }
    return false;
}
inline bool flatPageHasRow(const char* section, const char* key) {
    for (const FlatPageRow& r : kFlatPageRows) {
        if (std::strcmp(r.section, section) == 0 && std::strcmp(r.key, key) == 0) return true;
    }
    return false;
}

// Whether the Sharpening row is dimmed (and ignores steps and typing). In the flat
// profile the sharpening acts on the temporal pass's output, so with anti-aliasing
// off there is nothing for it to act on: the row stays on the panel and dims, the
// way the DLSS preset row does under a mode that does not read it. VR sharpens
// whatever it submits, so there the row never dims. One function so a rig can read
// the whole truth table; menu.cpp asks it and nothing else.
inline bool flatSharpenRowDim(bool flatProfile, bool antiAliasingOn) {
    return flatProfile && !antiAliasingOn;
}

// Whether the HUD Anti-Aliasing row is dimmed (and ignores steps): it smooths the HUD layer, which is live only while fix.ui_quality is not off AND the flat
// anti-aliasing is on (flat_ui_layer.cpp: flatUiLayerOn is uiLayerCrispOn, whose stand-down reason with no mode is "no temporal mode is on"), so with either off
// there is nothing for it to act on. Flat only (VR's menu has no such row). One function so a rig can read the whole truth table; menu.cpp asks it and nothing else.
inline bool hudAntiAliasingRowDim(bool uiQualityOn, bool antiAliasingOn) {
    return !uiQualityOn || !antiAliasingOn;
}

// The dust controls only affect normal-space dust taken into the HDR UI layer.
inline const char* normalSpaceDustDisabledHint(bool dustOn, bool uiQualityOn, bool antiAliasingOn) {
    if (!dustOn) return "Turn on Normal-space dust to use this.";
    if (!uiQualityOn) return "Turn on UI quality to use this.";
    if (!antiAliasingOn) return "Turn on anti-aliasing to use this.";
    return nullptr;
}

// The first Allowlist row whose dotted key `allows` refuses, or null. `allows` is
// runtimeProfileAllowsKey in the product and a deliberately broken copy in the rig
// that proves this check can fail.
template <class Allows>
const FlatPageRow* flatPageFirstRefused(Allows allows) {
    for (const FlatPageRow& r : kFlatPageRows) {
        if (r.read != FlatRowRead::Allowlist) continue;
        char dotted[96];
        std::snprintf(dotted, sizeof(dotted), "%s.%s", r.section, r.key);
        if (!allows(static_cast<const char*>(dotted))) return &r;
    }
    for (const FlatPageRow& r : kFlatVisualRows) {
        if (r.read != FlatRowRead::Allowlist) continue;
        char dotted[96];
        std::snprintf(dotted, sizeof(dotted), "%s.%s", r.section, r.key);
        if (!allows(static_cast<const char*>(dotted))) return &r;
    }
    for (const FlatPageRow& r : kFlatDebugRows) {
        if (r.read != FlatRowRead::Allowlist) continue;
        char dotted[96];
        std::snprintf(dotted, sizeof(dotted), "%s.%s", r.section, r.key);
        if (!allows(static_cast<const char*>(dotted))) return &r;
    }
    for (const FlatPageRow& r : kFlatControlsRows) {
        if (r.read != FlatRowRead::Allowlist) continue;
        char dotted[96];
        std::snprintf(dotted, sizeof(dotted), "%s.%s", r.section, r.key);
        if (!allows(static_cast<const char*>(dotted))) return &r;
    }
    return nullptr;
}

}  // namespace edvr
