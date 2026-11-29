// Strip stage 2d (2026-11-25): a stand-in. The module was VR only (or did nothing in the flat profile: no draw of it ran in
// 122 flat census windows); its source is deleted and each call answers as the flat profile always got.
#pragma once
#include <cstddef>
#include <cstdint>
namespace edvr {
inline void transitionFlashEyeBaseInstall() {}
inline bool transitionFlashEyeBaseArmed() { return false; }
inline void transitionFlashEyeBaseFrameBoundary(uint32_t) {}
inline void transitionFlashEyeBaseNoteSceneCB(uint32_t, const void*, size_t) {}
inline void transitionFlashEyeBaseShutdown() {}
}  // namespace edvr
