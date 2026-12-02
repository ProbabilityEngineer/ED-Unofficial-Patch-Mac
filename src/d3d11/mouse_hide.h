// fix.mouse_recentre's own cursor jump, kept out of the game's mouse movement (2026-12-02).
//
// Under CrossOver the game's DirectInput mouse movement follows the cursor, so the recentre's SetCursorPos arrived as one huge
// movement: the camera turned by it for a frame and back (flown 2026-12-02 02:00-02:04: gone with the recentre off, and with ED-UP
// removed). The recentre adds its jump to a pending amount per axis; each mouse read the game makes takes off what it can of it.
//
// The rule is deliberately one-sided: a read gives up at most its own movement, and only movement in the jump's direction, so it is
// never reversed and nothing is ever added. If the jump never reaches a read (the movement came some other way), nothing changes
// apart from that, and the amount lapses after kMouseHideLapseMs so later real movement is left alone.
#pragma once

#include <cstdint>

namespace edvr {

constexpr uint64_t kMouseHideLapseMs = 250;

// How much of `delta` (one read's movement on one axis) is the jump still `pending` on that axis; `pending` keeps the rest.
// Zero when either is zero or they point opposite ways.
inline long mouseHideTake(long* pending, long delta) {
    if (!pending || *pending == 0 || delta == 0) return 0;
    if ((*pending > 0) != (delta > 0)) return 0;
    const long take = *pending > 0 ? (delta < *pending ? delta : *pending) : (delta > *pending ? delta : *pending);
    *pending -= take;
    return take;
}

}  // namespace edvr
