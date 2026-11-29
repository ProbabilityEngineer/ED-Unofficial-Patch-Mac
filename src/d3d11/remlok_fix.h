// Strip stage 2d (2026-11-25): a stand-in. The module was VR only (or did nothing in the flat profile: no draw of it ran in
// 122 flat census windows); its source is deleted and each call answers as the flat profile always got.
#pragma once
#include <cstddef>
#include <cstdint>
#include "binding_shadow.h"
struct ID3D11DeviceContext;
namespace edvr {
class Config;
enum class RemlokAction : uint32_t { kNone = 0, kHide, kScissor };
inline void remlokConfigure(Config&) {}
inline bool remlokWantsDraws() { return false; }
constexpr uint64_t kRemlokOnFootVisorVs = 0xB553BB479B7C0B97ull;
inline bool remlokOnFootVisorVsBound() { return bindingShaderHash(BindSlot::Vs) == kRemlokOnFootVisorVs; }
inline void remlokOnFootDiagnose(char, uint32_t, uint32_t) {}
inline void remlokRememberVisorPs(uint64_t, const void*, size_t) {}
inline bool remlokOverlayShape(char kind, uint32_t count, uint32_t instances) { return kind == 'N' && count == 3 && instances == 1; }
inline RemlokAction remlokOnEyeDraw(char, uint32_t, uint32_t) { return RemlokAction::kNone; }
inline void remlokScissorBegin(ID3D11DeviceContext*) {}
inline void remlokScissorEnd(ID3D11DeviceContext*) {}
inline void remlokFrameBoundary() {}
inline void remlokShutdown() {}
}  // namespace edvr
