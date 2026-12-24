// The settings keys the flat profile reads. One list, shared by the runtime's allow-list (runtime_profile.h's
// runtimeProfileAllowsKey) and the installer's Flat view (settings.cpp), so the window never offers a row the flat runtime
// would ignore. Pure and free of any Windows API, so both can include it.
#pragma once

#include <cstring>

namespace edvr {

// True for the keys the flat profile reads from its settings file: every log.* key, advanced.real_dll, and the listed flat keys.
// Keys are dotted "section.key". A null key is never read.
inline bool flatProfileReadsKey(const char* key) {
    if (!key) return false;
    if (std::strncmp(key, "log.", 4) == 0 || std::strcmp(key, "advanced.real_dll") == 0) return true;
    return std::strcmp(key, "advanced.d3d11_fixes") == 0 ||
        // The stream boost stand-down (stream_boost.cpp streamBoostInstall). Unlisted, getBool answers true here
        // whatever the file says, and the control flight for upstream #404 could never turn the module off.
        std::strcmp(key, "advanced.stream_boost") == 0 ||
        std::strcmp(key, "advanced.input_gate") == 0 ||
        std::strcmp(key, "advanced.flat_camera_producer_probe") == 0 ||
        std::strcmp(key, "diag.flat_origin_capture") == 0 ||
        // The sun's light in the star's colour far from the star too (flat_star_light.h). A Visual tab row.
        std::strcmp(key, "visual.star_light_colour") == 0 ||
        // The refusal view (flat_runtime.cpp): paints the prep's per-pixel class over the resolved image. A flat panel row on the Debug tab.
        // Unlisted, getBool answers false here whatever the file says.
        std::strcmp(key, "debug.flat_refusal_view") == 0 ||
        // The CPU timing in the log (flat_runtime.cpp, flat_cpu.h Census::setClocks): the census's clocks, off unless this is on. A flat panel row
        // on the Debug tab. Unlisted, getBool answers false here whatever the file says, and the timing could never be turned on from the panel.
        std::strcmp(key, "debug.flat_cpu_timing") == 0 ||
        std::strcmp(key, "hotkey.menu") == 0 ||
        // Whether the menu's notices show (menu.cpp menuShowNotice): VR's toasts and flat's screen card alike. Unlisted, getBool answers false here whatever
        // the file says, and no flat notice (a restart waiting, an AA comparison) could be shown.
        std::strcmp(key, "menu.toasts") == 0 ||
        // How long a highlighted row rests before its tooltip shows in the strip beside the flat card, the same dwell VR's panel has (menu.cpp
        // menuReadTooltipDelay). Unlisted, getFloat answers the default here whatever the file says, and the flat tooltip could never be turned off.
        std::strcmp(key, "menu.tooltip_delay") == 0 ||
        // The frame-rate readout (menu.cpp, perf_monitor.h): off | compact | detailed, in the top right corner of the flat screen, and its copy at the top of the
        // open menu card (menu.fps_overlay_lock). Both are Performance tab rows. Unlisted, getString answers the default here whatever the file says and the rows
        // could never turn the readout on.
        std::strcmp(key, "performance.fps_overlay") == 0 ||
        std::strcmp(key, "performance.fps_overlay_lock") == 0 ||
        std::strcmp(key, "hotkey.dump_draws") == 0 ||
        // TEMPORARY (GPU pass profile, 2026-10-12): the flat profile reads the same key. Remove with the arc.
        std::strcmp(key, "hotkey.gpu_pass_profile") == 0 ||
        std::strcmp(key, "performance.render_sharpness") == 0 ||
        // The launch movie (intro_skip.cpp), flat's one value being `skip`: the game's open of the ident file is answered "not found". Every
        // other value plays the movie (intro_mode.h: introVideoParseFor), so the VR panel and resample stay inert in flat. Unlisted, getString
        // answers "off" here and the skip never arms.
        std::strcmp(key, "visual.intro_video") == 0 ||
        // The star glow (visual.star_glow, star_glow.h): a percentage of the halo the game's own bloom draws around a star, in both profiles.
        // The Visual tab's row. Unlisted, getString answers "off" here, which the reader takes for the stock 100.
        std::strcmp(key, "visual.star_glow") == 0 ||
        // The canopy glass (visual.cockpit_glass, cockpit_glass.h): odyssey | legacy, read live at the frame boundary, in both profiles. The Visual tab's row.
        // Unlisted, getString answers "off" here, which the reader takes for odyssey, and the row could never turn the legacy look on.
        std::strcmp(key, "visual.cockpit_glass") == 0 ||
        // The legacy glass's dirt level (visual.cockpit_glass_dirt, cockpit_glass.cpp): percent, 0 to 300, read live with the look, in both profiles. The row under it.
        // Unlisted, getIntInRange answers 0 here whatever the file says, which is a clean pane, and the row could never raise it.
        std::strcmp(key, "visual.cockpit_glass_dirt") == 0 ||
        // Which lights reach that dirt (visual.cockpit_glass_lights, cockpit_glass_core.h lightsLevelOf): off | station, read live with the look, in both profiles. The row under that.
        // Unlisted, getString answers "off" here whatever the file says, and the row could never turn them on.
        std::strcmp(key, "visual.cockpit_glass_lights") == 0 ||
        // The game's haze and light cones, each on or off everywhere (haze_toggle.h, concourse_pane.cpp pollHaze), and their count in the log. The Visual
        // and Debug tabs' rows. Unlisted, getBool answers the default (on, on, off) whatever the file says.
        std::strcmp(key, "visual.haze") == 0 ||
        std::strcmp(key, "visual.light_cones") == 0 ||
        std::strcmp(key, "debug.haze_count") == 0 ||
        // The HDR tone pass's scene-light measurement (hdr_output.cpp sceneLightTick), the Debug tab's row.
        std::strcmp(key, "debug.hdr_scene_log") == 0 ||
        // Character motion (2026-11-14): the second skin in the flat profile (engine_velocity.cpp engineVelocitySetFlatSkin).
        std::strcmp(key, "visual.character_motion") == 0 ||
        // The hidden cursor kept off the display's edge (input_gate.cpp inputGateMouseRecentreTick), to-do 10.
        std::strcmp(key, "controls.mouse_recentre") == 0 ||
        // Space dust visibility (particle_fix.cpp), live and on flat's Visual tab.
        std::strcmp(key, "visual.supercruise_dust") == 0 ||
        std::strcmp(key, "visual.normal_space_dust") == 0 ||
        // Normal-space dust appearance (vscreen.cpp): gain adds additive copies, offset copy adds one small viewport-offset copy. Live, F8 Visuals rows.
        // Unlisted, getFloat returns 0.0f here and the game never sees the setting.
        std::strcmp(key, "visual.normal_space_dust_gain") == 0 ||
        std::strcmp(key, "visual.normal_space_dust_offset_copy") == 0 ||
        // The AA comparison key (aa_compare.cpp): turns EDVR's temporal AA off for a side-by-side look and back, runtime only. Unlisted, a hotkey
        // key reads empty in flat, which is unbound.
        std::strcmp(key, "hotkey.compare_aa") == 0 ||
        // The monitor panel's key (menu.cpp, menu_panel.h's monitor slot): shows and hides the frame-rate gauges in the top right corner. Flat only (see
        // flatProfileOnlyKey). Unlisted, a hotkey key reads empty in flat, which is unbound, and the panel could never be shown.
        std::strcmp(key, "hotkey.monitor_panel") == 0 ||
        // The interface quality (flat panel row; ui_panel_scale.cpp's flat factor and the flat UI layer). The VR layer reads it
        // too, but stays inert in flat: it is live only with fix.temporal_aa on through this gate, which refuses that key.
        std::strcmp(key, "performance.ui_quality") == 0 ||
        // The optimized station (optimized_station.cpp), on in flat as in VR (built v14.34). Unlisted, getString answers "off" here and the station never starts.
        std::strcmp(key, "performance.optimized_stations") == 0 ||
        // How far from a station window the real view takes over from the bake (optimized_station.cpp, the Window 3D distance row).
        std::strcmp(key, "performance.station_window_distance") == 0 ||
        // The rooms behind a carrier's shut bulkhead doors (optimized_station.cpp, the door rule; the Skip rooms behind doors row).
        std::strcmp(key, "performance.skip_rooms_behind_doors") == 0 ||
        // Fast login (net_keepalive.cpp): the loading pumps keep their libcurl connection. Read once at start-up; off by default.
        std::strcmp(key, "performance.fast_login") == 0 ||
        // TEMPORARY (the concourse cull and its glass panes, optimized_station.cpp and concourse_pane.cpp, docs\concourse-cull-2026-11-05.md): flat and VR alike.
        // Unlisted, getString answers "off" here (the cull and the pane mode stay off, a hotkey reads empty and binds nothing) and the keys log nothing. Remove with the arc.
        std::strcmp(key, "diag.concourse_cull") == 0 ||
        std::strcmp(key, "diag.concourse_keep") == 0 ||
        std::strcmp(key, "diag.concourse_pane_mode") == 0 ||
        std::strcmp(key, "diag.concourse_panes") == 0 ||
        std::strcmp(key, "diag.concourse_clear_share") == 0 ||
        std::strcmp(key, "diag.concourse_lift_hold") == 0 ||
        std::strcmp(key, "diag.concourse_mirror_beyond") == 0 ||
        std::strcmp(key, "diag.concourse_glow") == 0 ||
        std::strcmp(key, "diag.concourse_backdrop_radius") == 0 ||
        std::strcmp(key, "diag.concourse_bake_near") == 0 ||
        std::strcmp(key, "diag.concourse_bake_dirs") == 0 ||
        std::strcmp(key, "diag.concourse_glass") == 0 ||
        std::strcmp(key, "hotkey.concourse_cull") == 0 ||
        std::strcmp(key, "hotkey.concourse_pane_capture") == 0 ||
        std::strcmp(key, "hotkey.concourse_pane_mode") == 0 ||
        std::strcmp(key, "hotkey.concourse_view_test") == 0 ||
        std::strcmp(key, "hotkey.concourse_backdrop_parallax") == 0 ||
        std::strcmp(key, "hotkey.concourse_camera_test") == 0 ||
        std::strcmp(key, "hotkey.concourse_light_test") == 0 ||
        std::strcmp(key, "hotkey.concourse_room_test") == 0 ||
        // The flat jitter cycle's length (flat_runtime.cpp, FlatLivePhase::phaseCount; temporal_math.h). Developer tier, no flat panel
        // row. Unlisted, getInt answers 0 here whatever the file says, which the reader takes for out of range and reads as 8.
        std::strcmp(key, "advanced.temporal_aa_jitter_phases") == 0 ||
        // MetalFX generation override (metal_fx_engine.cpp): auto | 3 | 4 (default auto: MetalFX 4 on Apple M5+ with supporting DXMT,
        // MetalFX 3 otherwise). Developer tier, no F8 row.
        std::strcmp(key, "advanced.metalfx_version") == 0 ||
        // MetalFX Frame Interpolation (metal_fx_engine.cpp): off | auto | on, live, Performance tab row, plus its auto-mode fps floor.
        std::strcmp(key, "performance.frame_interpolation") == 0 ||
        std::strcmp(key, "advanced.frame_interpolation_min_fps") == 0 ||
        // Target display resolution and render scale (native_resolution.cpp): applied on startup before Elite reads DisplaySettings.xml / Custom.*.fxcfg.
        std::strcmp(key, "performance.target_resolution") == 0 ||
        std::strcmp(key, "performance.render_scale") == 0 ||
        // Texture mip bias (device_hook.cpp): "auto" derives log2(SSAAMultiplier) in flat when temporal AA/upscaling is active,
        // or a numeric bias override. Unlisted, getString answered "off" here and flat upscaling always got 0 mip bias (#253).
        std::strcmp(key, "advanced.texture_lod_bias") == 0 ||
        // The shader dump (device_hook.cpp): every VS, PS and CS the game creates, to edvr_logs\shaders by hash. Flat's post
        // chain (bloom, tone, copy) is in no effects archive, so a running game is the only place its bytecode can be read.
        // Developer tier, no flat panel row. Unlisted, getBool answers false here whatever the file says.
        std::strcmp(key, "advanced.glare_shader_dump") == 0 ||
        // The offscreen draw skip (vscreen.cpp readCensusSkip): flat has no eye texture, so every scene draw is offscreen and this names a
        // draw by hiding its shape in a target of that size. Developer tier, empty is off. Unlisted, getString answers "off" here, which the
        // parser refuses, and nothing is skipped (Epic 2026-11-20 14:05: the plant test hid nothing).
        std::strcmp(key, "advanced.census_skip_offscreen") == 0 ||
        // Its vs:HASH terms only (flatCensusSkipsDraw): every draw of one vertex shader, whatever its index count.
        std::strcmp(key, "advanced.census_skip") == 0 ||
        // TEMPORARY (cockpit_glass_probe.h, docs\cockpit-glass-legacy-port.md): the canopy draw's state and constants, flat and VR alike.
        // Unlisted, getString answers "off" here and the probe never arms in flat. Remove with the probe.
        std::strcmp(key, "experimental.cockpit_glass_probe") == 0 ||
        // The HUD layer's edge smoothing (flat_ui_layer.cpp, ui_layer_smaa.h): on | off, off by default, read live a frame at a time. The HUD Anti-Aliasing row
        // of the flat panel's Performance tab, directly under UI quality. Unlisted, getBool answers false here whatever the file says, which reads as off, so the
        // row could never turn it on, and the 30 s "flat ui layer smaa:" line shows key=off.
        std::strcmp(key, "performance.hud_antialiasing") == 0 ||
        // AA on foot (Config::activeTemporalMode, 2026-12-05): off | fsr | mfx, the mode on foot where a weapon or tool can be drawn. Read through
        // activeTemporalMode, which bypasses this gate as requestedTemporalMode does; listed for the F8 row, which reads through the getters.
        std::strcmp(key, "performance.temporal_aa_on_foot") == 0 ||
        // HDR output (hdr_output.cpp): on | off, off by default, read once at startup. Flat is the ONLY profile that has it -- the FP16
        // swapchain, the widened post-tone targets and the PQ encode are the flat output chain -- so an unlisted key here is not a
        // degraded feature, it is the whole feature. Unlisted, getString answers exactly "off", which hdrOutputStartup cannot tell
        // from a file that says off: every hook site stays dark and NOT ONE "hdr:" line is written. That is what happened on the
        // 2026-11-01 flight, and it is why hdr_output_test reads this file and fails when either name is missing from it.
        std::strcmp(key, "visual.hdr") == 0 ||
        // Which domain that output is encoded to (hdr_output.cpp): pq | linear, pq by default. Developer tier, no flat panel row, and
        // it does nothing while fix.hdr is off. Unlisted, getString answers "off", which is neither value; the reader tests only for
        // "linear", so the domain stays PQ and the key simply cannot be set -- the A/B it exists for is unreachable from a flat file.
        std::strcmp(key, "advanced.hdr_encode") == 0 ||
        // fix.hdr's brightness in nits (hdr_output.cpp, hdrrules::resolveNits): scene white, interface white and peak, read once
        // at startup. Unlisted, getFloat would never see the file and HDR would keep its defaults whatever the user wrote.
        std::strcmp(key, "visual.hdr_scene_nits") == 0 ||
        std::strcmp(key, "visual.hdr_map_nits") == 0 ||
        std::strcmp(key, "advanced.hdr_ui_nits") == 0 ||
        std::strcmp(key, "visual.hdr_peak_nits") == 0 ||
        std::strcmp(key, "advanced.hdr_map_peak_nits") == 0 ||
        // fix.hdr's shadow decode (hdr_output.cpp): srgb | 2.2, srgb by default. Live.
        std::strcmp(key, "visual.hdr_gamma") == 0 ||
        // Per-map shadow decode overrides (hdr_output.cpp, INI-only): System Map (1.8 (default) | srgb | 2.2 | 2.0) and Galaxy Map (2.4 (default) | 2.2 | srgb). Live.
        std::strcmp(key, "advanced.hdr_system_map_gamma") == 0 ||
        std::strcmp(key, "advanced.hdr_galaxy_map_gamma") == 0 ||
        // System Map / Orrery tone mode (hdr_output.cpp, INI-only): hdr (default) | sdr (vanilla SDR curve) | expand (highlight stretch). Live.
        std::strcmp(key, "advanced.hdr_system_map_mode") == 0 ||
        // fix.hdr's highlight roll-off (hdr_output.cpp): channel | hue, channel by default. Unlisted, getString answers "off",
        // which is neither, so hue could never be chosen from a flat file.
        std::strcmp(key, "advanced.hdr_highlights") == 0 ||
        // fix.hdr's highlight curve (hdr_output.cpp, 2026-11-29): knee | renodx, knee by default.
        std::strcmp(key, "advanced.hdr_rolloff") == 0 ||
        // Where the HDR curve leaves Elite's own (hdr_output_shaders.h vanillaPlusLate), 2026-12-01: midgrey | late. The Visual tab's row.
        std::strcmp(key, "advanced.hdr_release") == 0 ||
        // The cockpit HUD's own HDR cap (hdr_output.cpp hudPeakOf, 2026-12-02): off | a multiple of scene white, 1 by default; no F8 row since 2026-12-04 (an ini override).
        std::strcmp(key, "advanced.hdr_hud_peak") == 0 ||
        // The flat game's DPI awareness before it measures the display (native_resolution.cpp, 2026-12-10): on | off, on by default.
        // Read early from the ini itself; this read is the start-up log's check that it still agrees.
        std::strcmp(key, "advanced.native_resolution") == 0 ||
        // fix.hdr's calibration patterns (hdr_output.cpp, 2026-11-29): off | peak | white | black, off by default.
        std::strcmp(key, "advanced.hdr_calibration") == 0 ||
        // The centre probe as its own switch (hdr_output.cpp calibrationModeOf) and whether its F8 row is shown (menu.cpp addFlatVisualRows), 2026-12-02.
        std::strcmp(key, "visual.hdr_probe") == 0 ||
        // fix.hdr's widening selection (hdr_output.cpp, hdrrules::parseWidenMode): auto | all | candidate list, auto by default.
        // Unlisted, getString answers "off", which parses as an empty list -- nothing would widen and HDR would clip to SDR.
        std::strcmp(key, "advanced.hdr_widen") == 0 ||
        // fix.hdr's display grading (hdr_output.cpp): game | off, game by default. Unlisted, getString answers "off" and the
        // game's gamma, LUT, contrast and saturation would silently vanish from every flat session.
        std::strcmp(key, "advanced.hdr_grading") == 0 ||
        // The journal watcher, for the System Map's GuiFocus (journal_watch.h: journalFlatGuiFocus). Its other accessors answer
        // flat with the no-journal values, so enabling the watcher here changes no other flat behaviour. journal_dir names the
        // Saved Games folder when the default is wrong; unlisted, it reads "off" and the watcher looks in a folder named "off".
        std::strcmp(key, "d3d11.journal_watch") == 0 ||
        std::strcmp(key, "d3d11.journal_dir") == 0;
}

// The keys only the flat profile reads: the VR profile ignores them, so VR's Hotkeys page does not list them and VR's duplicate check does not count them
// (hotkey_capture.cpp hotkeyPageRows, menu.cpp collectOtherHotkeys). Dotted "section.key"; a null key is not one.
inline bool flatProfileOnlyKey(const char* key) {
    return key && std::strcmp(key, "hotkey.monitor_panel") == 0;
}

}  // namespace edvr
