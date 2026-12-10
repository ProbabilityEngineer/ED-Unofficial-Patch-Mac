// The flat game's native resolution under Windows scaling: the decision and the words for it, free of any Windows call so the rig can include it.
// The calls are src\d3d11\native_resolution.cpp's.
//
// Why: Elite's executable declares no DPI awareness, so on a display with Windows scaling above 100% Windows tells it
// the screen is smaller than it is (3840x2160 at 150% reads as 2560x1440). Elite sizes its borderless window and its
// back buffer from that, every upscaler then resolves to the smaller size, and Windows stretches the picture to the
// panel. A per-monitor DPI-aware process sees the panel's own size, and every route follows it with no change.
// Flight 2026-12-04 (log edvr_gfx_20261204_002207): with the awareness set by the Compatibility tab, the window and
// the back buffer stayed 3840x2160 and the game never resized.
#pragma once

namespace edvr {
namespace nativeres {

// What Windows answered for the process or a window, as GetAwarenessFromDpiAwarenessContext gives it
// (DPI_AWARENESS_UNAWARE 0, SYSTEM_AWARE 1, PER_MONITOR_AWARE 2), or Unknown when the call is not there.
enum class Awareness { Unknown = -1, Unaware = 0, System = 1, PerMonitor = 2 };

inline Awareness awarenessFrom(int value) {
    switch (value) {
    case 0: return Awareness::Unaware;
    case 1: return Awareness::System;
    case 2: return Awareness::PerMonitor;
    default: return Awareness::Unknown;
    }
}

inline const char* awarenessName(Awareness a) {
    switch (a) {
    case Awareness::Unaware: return "DPI-unaware";
    case Awareness::System: return "system DPI-aware";
    case Awareness::PerMonitor: return "per-monitor DPI-aware";
    default: return "of unknown DPI awareness";
    }
}

enum class Action {
    NotFlat,        // not the flat profile: the VR mirror window and passthrough are left as Windows makes them
    Off,            // advanced.native_resolution = off: the game stays as Windows (Wine) starts it
    AlreadyAware,   // a Compatibility tab setting (or a manifest) already made the process aware: nothing to change
    Set,            // ask Windows for per-monitor awareness
};

// flat: the launch profile is flat. on: advanced.native_resolution. current: the process's awareness now.
// An Unknown awareness (Windows before 10 1607) still tries: the setter reports for itself whether it exists.
inline Action decide(bool flat, bool on, Awareness current) {
    if (!flat) return Action::NotFlat;
    if (!on) return Action::Off;
    if (current == Awareness::System || current == Awareness::PerMonitor) return Action::AlreadyAware;
    return Action::Set;
}

// advanced.native_resolution's text, as the ini holds it: on, true, yes or 1 turn it on; anything else is off. A missing key is
// on: the caller passes "on" as the default.
// Leading spaces and anything from a space or '#' onwards are ignored.
inline bool settingOn(const char* text) {
    if (!text) return false;
    while (*text == ' ' || *text == '\t') ++text;
    char w[8] = {};
    for (int i = 0; i < 7 && text[i] && text[i] != ' ' && text[i] != '\t' && text[i] != '#' && text[i] != ';' &&
                    text[i] != '\r' && text[i] != '\n'; ++i)
        w[i] = (text[i] >= 'A' && text[i] <= 'Z') ? static_cast<char>(text[i] - 'A' + 'a') : text[i];
    auto is = [&](const char* s) { for (int i = 0;; ++i) { if (w[i] != s[i]) return false; if (!s[i]) return true; } };
    return is("on") || is("true") || is("yes") || is("1");
}

}  // namespace nativeres
}  // namespace edvr
