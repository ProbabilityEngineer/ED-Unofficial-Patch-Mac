// Strip stage 2d (2026-11-25): a stand-in. The module was VR only (or did nothing in the flat profile: no draw of it ran in
// 122 flat census windows); its source is deleted and each call answers as the flat profile always got.
#pragma once
#include <cstdint>
struct ID3D11DeviceContext;
namespace edvr {
inline bool fssRevealWatching() { return false; }
struct FssRealCalls {
    void* vsSetCb = nullptr; void* psSetCb = nullptr; void* psSetSrv = nullptr; void* vsSetSrv = nullptr; void* vsSetShader = nullptr; void* psSetShader = nullptr;
    void* omSetRts = nullptr; void* omSetBlend = nullptr; void* rsSetViewports = nullptr; void* drawInstanced = nullptr;
};
inline void fssRevealOnDrawSlow(ID3D11DeviceContext*, const FssRealCalls&, uint32_t, uint32_t, uint32_t, uint32_t) {}
inline void fssRevealFrameBoundary(bool, bool, uint32_t) {}
inline void fssRevealConfigure(bool) {}
inline void fssRevealShutdown() {}
}  // namespace edvr
