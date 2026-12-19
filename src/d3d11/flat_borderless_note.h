// Stale Borderless DisplaySettings.xml resolution mismatch note (flat profile).
//
// When CrossOver's High Resolution Mode is turned off (or the display switches to a
// lower logical resolution) while Elite is in Borderless mode (<FullScreen>2</FullScreen>),
// Elite can keep the previous larger <ScreenWidth>/<ScreenHeight> in DisplaySettings.xml.
// The swapchain back buffer matches the smaller desktop (e.g. 1512x982), but Elite still
// multiplies its Supersampling factor against the saved size (e.g. 3024x1964), rendering
// far more pixels than expected or exceeding the output size.
//
// Pure: no windows.h, no D3D, no config.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "flat_elite_settings.h"  // FlatSettingsWarning, FlatMeasureFn, flatWrapWarning

namespace edvr {

struct DisplaySettingsSaved {
    bool     known      = false;
    uint32_t width      = 0;
    uint32_t height     = 0;
    int      fullScreen = -1;  // 0 windowed, 1 exclusive fullscreen, 2 borderless
};

// Parse <ScreenWidth>, <ScreenHeight> (320..16384), and <FullScreen> (0..2) from
// DisplaySettings.xml text. Returns known=false unless all three are present and valid.
inline DisplaySettingsSaved flatParseDisplaySettingsXml(const char* text, size_t n) {
    DisplaySettingsSaved out;
    if (!text || !n) return out;
    auto parseTag = [&](const char* tag, long minVal, long maxVal, long* val) -> bool {
        const size_t len = std::strlen(tag);
        for (size_t i = 0; i + len < n; ++i) {
            if (std::memcmp(text + i, tag, len) != 0) continue;
            char buf[16] = {};
            size_t used = 0;
            for (size_t j = i + len; j < n && used + 1 < sizeof(buf) && text[j] >= '0' && text[j] <= '9'; ++j)
                buf[used++] = text[j];
            if (!used) return false;
            const long v = std::strtol(buf, nullptr, 10);
            if (v < minVal || v > maxVal) return false;
            *val = v;
            return true;
        }
        return false;
    };
    long w = 0, h = 0, fs = -1;
    if (!parseTag("<ScreenWidth>", 320, 16384, &w) ||
        !parseTag("<ScreenHeight>", 320, 16384, &h) ||
        !parseTag("<FullScreen>", 0, 2, &fs)) {
        return out;
    }
    out.known      = true;
    out.width      = static_cast<uint32_t>(w);
    out.height     = static_cast<uint32_t>(h);
    out.fullScreen = static_cast<int>(fs);
    return out;
}

// True when the swapchain is windowed/borderless, DisplaySettings.xml says Borderless (2),
// and the saved size exceeds the swapchain output size on either axis.
inline bool flatBorderlessOversized(const DisplaySettingsSaved& saved, int windowed,
                                    uint32_t outW, uint32_t outH) {
    if (!saved.known || saved.fullScreen != 2 || windowed != 1 || outW == 0 || outH == 0) return false;
    return saved.width > outW || saved.height > outH;
}

// The F8 panel note as wrapped lines: empty unless flatBorderlessOversized holds.
inline void flatComposeBorderlessNote(const DisplaySettingsSaved& saved, int windowed,
                                      uint32_t outW, uint32_t outH, int widthPx,
                                      FlatMeasureFn measure, void* context, FlatSettingsWarning* out) {
    *out = FlatSettingsWarning{};
    if (!flatBorderlessOversized(saved, windowed, outW, outH)) return;
    char text[256];
    std::snprintf(text, sizeof(text),
                  "Elite's saved Borderless size (%ux%u) exceeds output (%ux%u): Supersampling scales from %ux%u. "
                  "Re-select resolution in Elite's Display menu.",
                  saved.width, saved.height, outW, outH, saved.width, saved.height);
    flatWrapWarning(text, widthPx, measure, context, out);
}

}  // namespace edvr
