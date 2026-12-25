#pragma once
// Surface haptics: maps a surface tag and an impact or slide to controller pulses.
//
// Part of `add ModuEngine;`. The transpiler includes this header for a script that names
// SCLHaptics or SCLSoundEnvelopes, unless the script brings its own copy through
// `#include "SCLSurfaceHaptics.h"` (two copies would make the names ambiguous). Native C++
// scripts include it directly.
//
//     private SCLHaptics.Pattern pattern;
//     pattern.impact(SCLHaptics.surface(other.Tag), speed, hardHitSpeed, clip.AssetPath);
//     Pulse pulse = pattern.tick(dt, touching, slideSpeed, strength, maxDuration, mix, controller, gain);
//     controller.HapticPulse(pulse.amplitude, pulse.duration, pulse.frequency);
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <utility>
#include "XR/XRDeviceDescriptor.h"
#include "ModuSoundEnvelopeData.h"

namespace ModuCPP {
namespace SCLHaptics {
enum class Surface { Wood, Concrete, Snow, RoughStone, Other };
inline Surface surface(const std::string& tag) {
    if (tag == "Wood" || tag == "Tree") return Surface::Wood;
    // The project's existing Stone/Untagged sound slots contain concrete recordings.
    if (tag == "Concrete" || tag == "Stone" || tag == "Untagged") return Surface::Concrete;
    if (tag == "Snow") return Surface::Snow;
    if (tag == "RoughStone" || tag == "Rough Stone" || tag == "Rock") return Surface::RoughStone;
    return Surface::Other;
}
inline float unit(float x) { return std::clamp(x, 0.0f, 1.0f); }
inline float strength(float speed, float hardSpeed) {
    return unit((speed - 0.05f) / std::max(0.05f, hardSpeed - 0.05f));
}
inline float volume(float speed, float hardSpeed, float quiet, float loud) {
    quiet = unit(quiet);
    return quiet + (std::max(quiet, unit(loud)) - quiet) * std::sqrt(strength(speed, hardSpeed));
}
struct Pulse { float amplitude = 0, duration = 0, frequency = 0; };
// Engine-independent scheduler; each physical hand owns one instance.
struct Pattern {
    Surface material = Surface::Other;
    const SCLSoundEnvelopes::Clip* clip = nullptr;
    float age = 0, duration = 0, intensity = 0, textureWait = 0, textureAge = 0;
    std::uint32_t seed = 1234567;
    bool active = false;
    float random() {
        seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5;
        return float(seed & 0xffffu) / 65535.0f;
    }
    float audioGain(float time, float mix) const {
        if (!clip) return 1.0f;
        return 1.0f - unit(mix) + unit(mix) * SCLSoundEnvelopes::sample(*clip, time);
    }
    void impact(Surface kind, float speed, float hardSpeed, const std::string& sound) {
        material = kind; clip = SCLSoundEnvelopes::find(sound);
        age = textureAge = 0; intensity = strength(speed, hardSpeed);
        if (kind == Surface::Wood) duration = 0.015f + 0.020f * intensity;
        else if (kind == Surface::Concrete) duration = 0.020f + 0.030f * intensity;
        else if (kind == Surface::Snow) duration = 0.065f + 0.045f * intensity;
        else duration = 0.020f + 0.020f * intensity;
        textureWait = duration; active = true;
    }
    Pulse tick(float dt, bool touching, float slideSpeed, float master, float cap,
               float audioMix, bool index, float controllerGain) {
        Pulse result;
        if (dt <= 0 || dt > 0.1f) { active = false; return result; }
        textureWait -= dt;
        if (active) {
            const float end = std::min(duration, std::max(0.0f, cap));
            if (age < end) {
                float shape = 1.0f - 0.70f * unit(age / std::max(end, 0.001f));
                float scale = material == Surface::Wood ? 0.48f : 1.0f;
                if (material == Surface::Snow) { scale = 0.44f; shape *= 0.35f + 0.65f * random(); }
                result.amplitude = (0.10f + 0.65f * intensity) * scale * shape * audioGain(age, audioMix);
                result.duration = std::min(std::max(dt, 0.012f), end - age);
                age += dt;
            } else active = false;
        }
        // Texture needs live tangential motion. Never catch up missed pulses after stalls.
        if (!active && touching && slideSpeed > 0.08f && textureWait <= 0) {
            const float speed = unit((slideSpeed - 0.08f) / 1.92f);
            float interval = 0;
            if (material == Surface::Concrete) {
                result.amplitude = (0.04f + 0.10f * speed) * (0.5f + 0.5f * random());
                result.duration = 0.008f + 0.005f * random();
                interval = 0.065f + 0.080f * random();
            } else if (material == Surface::Snow) {
                result.amplitude = (0.06f + 0.13f * speed) * (0.3f + 0.7f * random());
                result.duration = 0.008f + 0.010f * random();
                interval = 0.025f + 0.045f * random();
            } else if (material == Surface::RoughStone) {
                result.amplitude = (0.08f + 0.48f * speed) * (0.45f + 0.55f * random());
                result.duration = 0.009f + 0.009f * random();
                interval = (0.030f + 0.035f * random()) / (1.0f + speed);
            }
            if (interval > 0) {
                result.amplitude *= audioGain(textureAge, audioMix);
                textureAge += interval;
                if (clip && textureAge >= clip->count * SCLSoundEnvelopes::step) textureAge = 0;
                textureWait = interval;
            }
        }
        const float frequency = material == Surface::Wood ? 110.0f :
            material == Surface::Concrete ? 180.0f : material == Surface::Snow ? 135.0f : 90.0f;
        result.frequency = index ? frequency : 0.0f; // Quest/runtime chooses actuator frequency.
        result.amplitude = unit(result.amplitude * std::max(0.0f, master) * std::max(0.0f, controllerGain));
        result.duration = std::min(result.duration, std::max(0.0f, cap));
        return result;
    }
    // Takes the controller itself: the hardware decides whether a frequency is sent, and a
    // missing session or an untracked controller drops the running pattern instead of letting
    // it resume later. Accepts any InputXR controller.
    template <typename Controller, typename = decltype(std::declval<const Controller&>().Hardware())>
    Pulse tick(float dt, bool touching, float slideSpeed, float master, float cap,
               float audioMix, const Controller& controller, float controllerGain) {
        if (!controller.Connected() || !controller.Tracked) {
            active = false;
            return Pulse{};
        }
        const bool index = controller.Hardware().family == ::Modularity::XR::XRControllerFamily::ValveIndex;
        return tick(dt, touching, slideSpeed, master, cap, audioMix, index, controllerGain);
    }
};
} // namespace SCLHaptics
} // namespace ModuCPP
