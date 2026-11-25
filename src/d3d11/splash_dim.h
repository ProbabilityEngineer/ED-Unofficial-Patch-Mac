// Strip stage 2d (2026-11-25): a stand-in. The module was VR only (or did nothing in the flat profile: no draw of it ran in
// 122 flat census windows); its source is deleted and each call answers as the flat profile always got.
#pragma once
struct ID3D11DeviceContext;
namespace edvr {
class Config;
inline void splashDimConfigure(Config&) {}
inline bool splashDimBegin(ID3D11DeviceContext*) { return false; }
inline void splashDimEnd(ID3D11DeviceContext*) {}
inline void splashDimShutdown() {}
}  // namespace edvr
