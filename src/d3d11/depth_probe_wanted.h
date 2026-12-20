// Why the depth probe watches (depth_probe.h). Pure, so the rig (tools/depth_scene_pick_test) runs the decision depthProbeConfigure makes.
//
// The probe's scene pair (the two busiest depth targets of the eye's size, ordered by first bind: which is the left eye, which the right) is what every
// consumer of an eye's identity on a draw asks: the temporal pass, the interface depth and the engine-record velocity. Two things want it:
//   - fix.temporal_aa not off: the temporal pass asks for the pair by the eye's size every frame;
//   - advanced.eye_depth_capture: the flight rig runs with fix.temporal_aa off and needs the pair for its verdict.
#pragma once

#include <cstring>
#include <string>

namespace edvr {

enum class DepthProbeWhy { kOff, kTemporal, kCapture };

// fix.temporal_aa as depthProbeConfigure has always read it: any value but off arms the probe, a value the temporal pass does not recognise included.
inline bool depthProbeTemporalValue(const std::string& temporalMode) {
    return !temporalMode.empty() && _stricmp(temporalMode.c_str(), "off") != 0;
}

// The temporal arm outranks the capture.
inline DepthProbeWhy depthProbeWhyFor(const std::string& temporalMode, bool eyeDepthCapture) {
    if (depthProbeTemporalValue(temporalMode)) return DepthProbeWhy::kTemporal;
    if (eyeDepthCapture) return DepthProbeWhy::kCapture;
    return DepthProbeWhy::kOff;
}

inline bool depthProbeWantedFor(const std::string& temporalMode, bool eyeDepthCapture) {
    return depthProbeWhyFor(temporalMode, eyeDepthCapture) != DepthProbeWhy::kOff;
}

}  // namespace edvr
