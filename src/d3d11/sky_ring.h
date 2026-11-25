// Strip stage 2d (2026-11-25): a stand-in. The module was VR only (or did nothing in the flat profile: no draw of it ran in
// 122 flat census windows); its source is deleted and each call answers as the flat profile always got.
#pragma once
#include <cstdint>
#include <utility>
#include <vector>
struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11ShaderResourceView;
namespace edvr {
struct SkyJoinRow {
    uint32_t frame = 0;
    uint32_t eye = 0;
    bool have = false;
    float rotDeg = 0.0f;
    float mvM = 0.0f;
};
inline void skyRingConfigure(bool) {}
inline bool skyRingOn() { return false; }
inline bool skyRingEyeFrame(ID3D11Device*, ID3D11DeviceContext*, uint32_t, uint32_t, ID3D11ShaderResourceView*, ID3D11ShaderResourceView*,
                            ID3D11ShaderResourceView*, ID3D11ShaderResourceView*, uint32_t, uint32_t, uint32_t, uint32_t, float, bool) { return false; }
inline void skyRingRequestDump(const char*, const std::vector<std::pair<uint32_t, uint32_t>>&, const std::vector<SkyJoinRow>&) {}
inline uint64_t skyRingDispatches() { return 0; }
inline void skyRingShutdown() {}
}  // namespace edvr
