// Strip stage 2d (2026-11-25): a stand-in. The module was VR only (or did nothing in the flat profile: no draw of it ran in
// 122 flat census windows); its source is deleted and each call answers as the flat profile always got.
#pragma once
#include <cstdint>
struct ID3D11DeviceContext;
namespace edvr {
inline bool vscreenFootprintWanted() { return false; }
inline void vscreenFootprintCompositeDraw(ID3D11DeviceContext*, float, int, unsigned) {}
inline void vscreenFootprintFrameBoundary(ID3D11DeviceContext*, bool) {}
inline void vscreenFootprintShutdown() {}
inline bool vscreenFootprintSamplePending() { return false; }
}  // namespace edvr
