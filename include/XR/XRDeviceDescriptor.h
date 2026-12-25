#pragma once

// What the game is running on: platform, headset, controllers and their calibration.
//
// The engine owns the one instance (src/XR/XRInput.cpp) and rewrites it only when something
// changes - the system is acquired, an interaction profile changes, input resets. Scripts read
// it through ScriptContext::GetXRDeviceDescriptor(), which hands back a reference, so
// `Modu.Platform` never detects anything or allocates on its own.
//
// Like XRInputTypes.h this is part of the script ABI and free of OpenXR types. Append new
// enumerators; never renumber or reuse one.

#include <string>

namespace Modularity::XR {

// Where the game executes. Says nothing about the headset or controllers: a Quest can stream
// from a PC, and Android covers every standalone headset.
enum class XRPlatformId {
    AndroidStandalone = 0,
    PCVR = 1
};

enum class XRControllerFamily {
    None = 0,             // no interaction profile bound
    Unknown = 1,          // bound, but not in the engine's table
    ValveIndex = 2,
    MetaTouch = 3,        // every Quest/Rift Touch generation
    HtcVive = 4,
    WindowsMixedReality = 5,
    Pico = 6,
    KhronosSimple = 7
};

// Haptic gains are authored against the Valve Index actuator at 0.85, where a Touch controller
// feels the same at 1.0. Every other motor, and a controller whose profile is not known yet, is
// treated like Touch: what scripts that compared profile paths by hand already did for
// controllers they did not recognize.
constexpr float kIndexHapticScale = 1.0f;
constexpr float kTouchHapticScale = 1.0f / 0.85f;

struct XRControllerDescriptor {
    XRControllerFamily family = XRControllerFamily::None;
    std::string name;                 // "Valve Index", "Meta Quest Touch", ...
    std::string interactionProfile;   // OpenXR path, empty when nothing is bound
    // Multiplier on a gain authored against the Valve Index actuator.
    float hapticScale = kTouchHapticScale;
    bool supportsHaptics = false;
    bool supportsHapticFrequency = false;

    bool bound() const { return family != XRControllerFamily::None; }
};

struct XRDeviceDescriptor {
    XRPlatformId platform = XRPlatformId::PCVR;
    std::string headset;              // XrSystemProperties::systemName, empty without a headset
    XRControllerDescriptor controllers[2]; // left, right
    unsigned int revision = 0;        // bumped on every change

    // The controller hardware the platform as a whole is calibrated for: the first bound hand.
    const XRControllerDescriptor& controller() const {
        return controllers[0].bound() || !controllers[1].bound() ? controllers[0] : controllers[1];
    }
};

} // namespace Modularity::XR
