// Spike-only filter for fix.mouse_recentre's SetCursorPos warp.
//
// Under CrossOver/Wine on macOS, calling SetCursorPos(cx, cy) while the user
// moves the mouse can race with AppKit's queued mouse-moved events: an in-flight
// pre-warp event is diffed against the new Win32 cursor position (-w), and the
// next post-warp event is diffed back (+w), producing a one-frame ~45-degree
// jump and return on roughly one recentre in seven.
//
// Unlike an unconditional accumulator (which eats real player movement whenever
// winemac.drv cleanly suppresses the warp), this filter only trims a single
// per-axis delta whose magnitude matches the recorded warp (within [0.7*|w|,
// 1.4*|w|], at most once per sign, within kMouseRecentreSpikeWindowMs). Normal
// mouse movement is never modified.
#pragma once

#include <cstdint>
#include <cstdlib>

namespace edvr {

constexpr uint64_t kMouseRecentreSpikeWindowMs = 120;
constexpr long kMouseRecentreMinWarp = 120;

struct MouseRecentreAxis {
    long warp = 0;
    bool usedSame = false;
    bool usedOpp = false;
};

struct MouseRecentreFilter {
    MouseRecentreAxis x;
    MouseRecentreAxis y;
    uint64_t atMs = 0;

    void clear() {
        x = {};
        y = {};
        atMs = 0;
    }

    bool active() const {
        return (x.warp != 0 && (!x.usedSame || !x.usedOpp)) ||
               (y.warp != 0 && (!y.usedSame || !y.usedOpp));
    }

    void recordWarp(long wx, long wy, uint64_t nowMs) {
        x = {};
        y = {};
        x.warp = std::labs(wx) >= kMouseRecentreMinWarp ? wx : 0;
        y.warp = std::labs(wy) >= kMouseRecentreMinWarp ? wy : 0;
        atMs = (x.warp != 0 || y.warp != 0) ? nowMs : 0;
    }

    static long filterAxis(MouseRecentreAxis& ax, long delta, long* outTrim) {
        if (outTrim) *outTrim = 0;
        if (ax.warp == 0 || delta == 0) return delta;
        const int64_t absW = std::llabs(static_cast<int64_t>(ax.warp));
        const int64_t absD = std::llabs(static_cast<int64_t>(delta));
        if (absD * 10 < absW * 7 || absD * 10 > absW * 14) return delta;
        const bool sameSign = (delta > 0) == (ax.warp > 0);
        if (sameSign) {
            if (ax.usedSame) return delta;
            ax.usedSame = true;
            if (outTrim) *outTrim = ax.warp;
            return delta - ax.warp;
        }
        if (ax.usedOpp) return delta;
        ax.usedOpp = true;
        if (outTrim) *outTrim = -ax.warp;
        return delta - (-ax.warp);
    }

    // Returns true if either axis was trimmed. Never alters deltas outside
    // [0.7*|w|, 1.4*|w|] or past kMouseRecentreSpikeWindowMs.
    bool filterDelta(long* dx, long* dy, uint64_t nowMs, long* outTrimX, long* outTrimY) {
        if (outTrimX) *outTrimX = 0;
        if (outTrimY) *outTrimY = 0;
        if (!active()) return false;
        if (nowMs - atMs > kMouseRecentreSpikeWindowMs) {
            clear();
            return false;
        }
        long tx = 0, ty = 0;
        if (dx) *dx = filterAxis(x, *dx, &tx);
        if (dy) *dy = filterAxis(y, *dy, &ty);
        if (outTrimX) *outTrimX = tx;
        if (outTrimY) *outTrimY = ty;
        if (!active()) clear();
        return tx != 0 || ty != 0;
    }
};

}  // namespace edvr
