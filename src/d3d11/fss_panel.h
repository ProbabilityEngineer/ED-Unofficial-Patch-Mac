// Strip stage 2d (2026-11-25): a stand-in. The module was VR only (or did nothing in the flat profile: no draw of it ran in
// 122 flat census windows); its source is deleted and each call answers as the flat profile always got.
#pragma once
#include <cstdint>
struct ID3D11DeviceContext;
namespace edvr {
class Config;
inline void fssPanelConfigure(Config&) {}
inline bool fssPanelWantsDraws() { return false; }
inline bool fssPanelOnEyeDraw(ID3D11DeviceContext*, char, uint32_t, uint32_t) { return false; }
inline void fssPanelBegin(ID3D11DeviceContext*) {}
inline void fssPanelEnd(ID3D11DeviceContext*) {}
inline void fssPanelShutdown() {}
}  // namespace edvr
