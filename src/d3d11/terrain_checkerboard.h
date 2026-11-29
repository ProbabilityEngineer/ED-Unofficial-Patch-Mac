// Strip stage 2d (2026-11-25): a stand-in. The module was VR only (or did nothing in the flat profile: no draw of it ran in
// 122 flat census windows); its source is deleted and each call answers as the flat profile always got.
#pragma once
#include "../common/terrain_checkerboard_notice.h"
#include <cstdint>
namespace edvr {
inline void terrainCheckerboardTick() {}
inline void terrainCheckerboardPublished(tcn::State* state, uint32_t* version) {
    if (state) *state = tcn::unpackState(0);
    if (version) *version = tcn::unpackVersion(0);
}
inline bool terrainCheckerboardOn() { return false; }
inline void terrainCheckerboardShutdown() {}
}  // namespace edvr
