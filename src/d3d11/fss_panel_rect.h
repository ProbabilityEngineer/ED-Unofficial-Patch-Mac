// Strip stage 2d (2026-11-25): a stand-in. The module was VR only (or did nothing in the flat profile: no draw of it ran in
// 122 flat census windows); its source is deleted and each call answers as the flat profile always got.
#pragma once
#include <cstdint>
struct ID3D11DeviceContext;
namespace edvr {
inline void fssPanelRectOnComposite(ID3D11DeviceContext*, uint32_t, uint32_t, int32_t) {}
inline uint32_t fssPanelRectSkipMask() { return 0; }
inline void fssPanelRectShutdown() {}
}  // namespace edvr
