// Strip stage 2d (2026-11-25): a stand-in. The module was VR only (or did nothing in the flat profile: no draw of it ran in
// 122 flat census windows); its source is deleted and each call answers as the flat profile always got.
#pragma once
#include <cstdint>
struct ID3D11DeviceContext;
namespace edvr {
class Config;
inline void targetSharpConfigure(Config&) {}
inline bool targetSharpWantsDraws() { return false; }
constexpr char     kTargetSharpKind = 'X';
constexpr uint32_t kTargetSharpIndices = 6;
constexpr uint32_t kTargetSharpInstances = 1;
inline bool targetSharpShape(char kind, uint32_t count, uint32_t instances) {
    return kind == kTargetSharpKind && count == kTargetSharpIndices && instances == kTargetSharpInstances;
}
inline bool targetSharpOnEyeDraw(ID3D11DeviceContext*, char, uint32_t, uint32_t) { return false; }
inline void targetSharpBegin(ID3D11DeviceContext*) {}
inline void targetSharpEnd(ID3D11DeviceContext*) {}
inline void targetSharpShutdown() {}
}  // namespace edvr
