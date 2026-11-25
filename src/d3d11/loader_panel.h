// Strip stage 2d (2026-11-25): a stand-in. The module was VR only (or did nothing in the flat profile: no draw of it ran in
// 122 flat census windows); its source is deleted and each call answers as the flat profile always got.
#pragma once
#include <cstdint>
struct ID3D11DeviceContext;
namespace edvr {
class Config;
inline void loaderPanelConfigure(Config&) {}
inline bool loaderPanelWants() { return false; }
inline bool loaderPanelDimWanted() { return false; }
inline bool loaderPanelOnDraw(ID3D11DeviceContext*, char, uint32_t, uint32_t, uint32_t, int, uint32_t, uint32_t, bool) { return false; }
typedef void(__stdcall* PfnDrawIndexedInstanced)(ID3D11DeviceContext*, unsigned int, unsigned int, unsigned int, int, unsigned int);
inline bool loaderPanelSubstitute(ID3D11DeviceContext*, PfnDrawIndexedInstanced, uint32_t, uint32_t) { return false; }
inline void loaderPanelTick(ID3D11DeviceContext*, bool) {}
inline void loaderPanelShutdown() {}
}  // namespace edvr
