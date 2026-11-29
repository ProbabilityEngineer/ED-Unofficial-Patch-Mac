// Strip stage 2d (2026-11-25): a stand-in. The module was VR only (or did nothing in the flat profile: no draw of it ran in
// 122 flat census windows); its source is deleted and each call answers as the flat profile always got.
#pragma once
#include <cstdint>
namespace edvr {
inline void terrainCullCoverInstall(bool) {}
inline void terrainCullCoverPoll(uint64_t) {}
inline void terrainCullCoverNoteFrusta(const float (*)[4]) {}
}  // namespace edvr
