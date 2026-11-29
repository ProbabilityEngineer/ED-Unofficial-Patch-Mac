// Strip stage 2d (2026-11-25): a stand-in. The module was VR only (or did nothing in the flat profile: no draw of it ran in
// 122 flat census windows); its source is deleted and each call answers as the flat profile always got.
#pragma once
#include <cstdint>
struct ID3D11DeviceContext;
namespace edvr {
inline bool srvTurretWatchOnly() { return false; }
inline bool srvTurretRadarWritersOn() { return false; }
inline void srvTurretRadarWriterDraw(ID3D11DeviceContext*, uint64_t) {}
inline bool srvTurretWantsCameraRows() { return false; }
inline void srvTurretNoteCameraWrite(const void*, const void*, uint32_t) {}
inline void srvTurretHudNoteIssue(ID3D11DeviceContext*) {}
inline void srvTurretHudCountIssue(ID3D11DeviceContext*) {}
inline bool srvTurretHudWantsDraws() { return false; }
inline void srvTurretFrameTick(uint32_t) {}
inline double srvTurretBackSeatedZ() { return 0.0; }
inline bool srvTurretViewOn() { return false; }
inline void srvTurretNotePublished(double, uint32_t) {}
inline bool srvTurretHudBegin(ID3D11DeviceContext*, int, int) { return false; }
inline bool srvTurretGunnerBegin(ID3D11DeviceContext*, uint64_t, char, uint32_t, int) { return false; }
inline void srvTurretHudEnd(ID3D11DeviceContext*) {}
inline void srvTurretHudFrameBoundary(ID3D11DeviceContext*) {}
inline void srvTurretShutdown() {}
}  // namespace edvr
