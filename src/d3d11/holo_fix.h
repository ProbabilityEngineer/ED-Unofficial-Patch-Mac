// Strip stage 2d (2026-11-25): a stand-in. The module was VR only (or did nothing in the flat profile: no draw of it ran in
// 122 flat census windows); its source is deleted and each call answers as the flat profile always got.
#pragma once
#include <cstdint>
struct ID3D11DeviceContext;
namespace edvr {
class Config;
inline void holoConfigure(Config&) {}
inline bool holoWantsDraws() { return false; }
inline bool holoPatternShape(char kind, uint32_t count, uint32_t instances) { return kind == 'X' && count == 6 && instances == 1; }
inline bool holoOnEyeDraw(char, uint32_t, uint32_t) { return false; }
inline void holoBegin(ID3D11DeviceContext*) {}
inline void holoEnd(ID3D11DeviceContext*) {}
inline void holoShutdown() {}
}  // namespace edvr
