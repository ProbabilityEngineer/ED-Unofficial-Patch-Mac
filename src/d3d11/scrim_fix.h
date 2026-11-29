// Strip stage 2d (2026-11-25): a stand-in. The module was VR only (or did nothing in the flat profile: no draw of it ran in
// 122 flat census windows); its source is deleted and each call answers as the flat profile always got.
#pragma once
#include <cstdint>
struct ID3D11DeviceContext;
namespace edvr {
class Config;
inline void scrimConfigure(Config&) {}
inline bool scrimWantsDraws() { return false; }
inline bool scrimWashSrv0Declines() { return false; }
inline bool scrimWashShape(char kind, uint32_t count, uint32_t instances) { return kind == 'X' && instances == 1 && count >= 100; }
inline bool scrimOnEyeDraw(char, uint32_t, uint32_t) { return false; }
inline void scrimBegin(ID3D11DeviceContext*) {}
inline void scrimEnd(ID3D11DeviceContext*) {}
inline void scrimShutdown() {}
}  // namespace edvr
