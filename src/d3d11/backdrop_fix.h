// Strip stage 2d (2026-11-25): a stand-in. The module was VR only (or did nothing in the flat profile: no draw of it ran in
// 122 flat census windows); its source is deleted and each call answers as the flat profile always got.
#pragma once
#include <cstdint>
struct ID3D11DeviceContext;
namespace edvr {
class Config;
inline void backdropConfigure(Config&) {}
inline bool backdropWantsDraws() { return false; }
inline bool backdropBlitShape(char kind, uint32_t count, uint32_t instances) { return kind == 'N' && count == 4 && instances == 1; }
inline bool backdropOnDraw(ID3D11DeviceContext*, char, uint32_t, uint32_t) { return false; }
inline bool backdropCompositeShape(char kind, uint32_t count, uint32_t instances) { return kind == 'X' && count == 6 && instances == 1; }
inline bool backdropOnComposite(ID3D11DeviceContext*, char, uint32_t, uint32_t) { return false; }
inline void backdropBegin(ID3D11DeviceContext*) {}
inline void backdropEnd(ID3D11DeviceContext*) {}
inline void backdropShutdown() {}
}  // namespace edvr
