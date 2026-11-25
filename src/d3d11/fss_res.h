// Strip stage 2d (2026-11-25): a stand-in. The module was VR only (or did nothing in the flat profile: no draw of it ran in
// 122 flat census windows); its source is deleted and each call answers as the flat profile always got.
#pragma once
#include <cstdint>
struct D3D11_TEXTURE2D_DESC;
namespace edvr {
class Config;
inline void fssResConfigure(Config&) {}
inline bool fssResWantsCreates() { return false; }
inline bool fssResMaybeInflate(D3D11_TEXTURE2D_DESC*, bool, float*) { return false; }
inline void fssResNoteCreated(void*, uint32_t, uint32_t, uint32_t, uint32_t, float) {}
inline bool fssResIsInflated(void*) { return false; }
inline bool fssResOrigSize(void*, uint32_t*, uint32_t*) { return false; }
inline float fssResScaleOf(void*) { return 1.0f; }
inline bool fssResActive() { return false; }
inline void fssResNoteViewportScaled(bool) {}
inline void fssResNoteCopyMaybeMismatched(void*, void*) {}
}  // namespace edvr
