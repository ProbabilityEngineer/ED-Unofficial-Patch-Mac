// Strip stage 2d (2026-11-25): a stand-in. The module was VR only (or did nothing in the flat profile: no draw of it ran in
// 122 flat census windows); its source is deleted and each call answers as the flat profile always got.
#pragma once
#include <cstdint>
struct ID3D11DeviceContext;
namespace edvr {
class Config;
inline void wakePulseConfigure(Config&) {}
inline bool wakePulseWantsDraws() { return false; }
inline bool wakePulseSkips(ID3D11DeviceContext*, char, uint32_t, uint32_t, uint32_t, uint32_t, int) { return false; }
inline void wakePulseReport() {}
inline void wakePulseShutdown() {}
}  // namespace edvr
