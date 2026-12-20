// ED-UP's own D3D11 calls on the game's context, marked so the game-facing hooks pass them straight through.
//
// Flat code that issues its own draws, copies, clears or dispatches through the hooked vtable (the UI layer, the depth writer
// probe, the eye draw snapshot) opens an InternalCallScope around them; the draw and dispatch thunks (vscreen.cpp,
// exposure_fix.cpp) test g_internalCall first and forward to the game's entry point. The scope also opens a
// FlatComputeInternalScope, so the flat compute hooks step aside too. (Formerly VrWorldInternalScope in vr_world_route.h, the
// VR world route's stand-in; the route is gone and the scope is all that was left of it.)
#pragma once

#include "flat_compute_readback.h"

namespace edvr {

inline thread_local bool g_internalCall = false;

struct InternalCallScope {
    bool previous = g_internalCall;
    FlatComputeInternalScope compute;
    InternalCallScope() noexcept { g_internalCall = true; }
    ~InternalCallScope() { g_internalCall = previous; }
    InternalCallScope(const InternalCallScope&) = delete;
    InternalCallScope& operator=(const InternalCallScope&) = delete;
};

}  // namespace edvr
