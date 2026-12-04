#pragma once
// Environmental (shared-bus) Reverb Zone parameters.
//
// These are the user-facing settings of a non-legacy Reverb Zone. They are deliberately
// stored apart from the original EAX-style fields on ReverbZoneComponent (room/roomHF/
// reflections/... in millibel-like units), so toggling "Legacy Reverb Zone" never rewrites
// either set. Every value is in a perceptual unit (metres, seconds, milliseconds, dB, %);
// the DSP in AudioEnvironmentReverb.* maps them onto delay lengths and gains.
//
// Plain data only: no miniaudio, no SceneObject, so SceneObject.h can include it.

enum class ReverbEnvironmentPreset : int {
    SmallRoom = 0,
    MediumRoom,
    LargeRoom,
    Hallway,
    LargeHall,
    Cathedral,
    Cave,
    UndergroundTunnel,
    OutdoorSpace,
    Custom,
    Count
};

struct ReverbEnvironmentSettings {
    float roomSize = 8.0f;              // m      (1..100)   spacing of reflections / FDN delay lengths
    float decayTime = 0.9f;             // s      (0.1..30)  mid-frequency RT60
    float preDelayMs = 8.0f;            // ms     (0..300)   gap before the first reflection
    float reflectionsLevelDb = -4.0f;   // dB     (-60..+6)  early reflections, relative to Wet Level
    float reflectionDensity = 80.0f;    // %      (0..100)   number of early reflections
    float lateLevelDb = -4.0f;          // dB     (-60..+6)  late reverberation, relative to Wet Level
    float diffusion = 78.0f;            // %      (0..100)   input smearing; low = distinct repeats
    float hfDamping = 40.0f;            // %      (0..100)   how much faster highs decay than mids
    float hfCrossoverHz = 5000.0f;      // Hz     (500..16000)
    float lfDamping = 10.0f;            // %      (0..100)   how much faster lows decay than mids
    float lfCrossoverHz = 200.0f;       // Hz     (20..1000)
    float wetLevelDb = -9.0f;           // dB     (-60..+6)  overall environmental reverb level
    float stereoWidth = 90.0f;          // %      (0..100)
};

inline bool operator==(const ReverbEnvironmentSettings& a, const ReverbEnvironmentSettings& b) {
    return a.roomSize == b.roomSize && a.decayTime == b.decayTime && a.preDelayMs == b.preDelayMs &&
           a.reflectionsLevelDb == b.reflectionsLevelDb && a.reflectionDensity == b.reflectionDensity &&
           a.lateLevelDb == b.lateLevelDb && a.diffusion == b.diffusion && a.hfDamping == b.hfDamping &&
           a.hfCrossoverHz == b.hfCrossoverHz && a.lfDamping == b.lfDamping && a.lfCrossoverHz == b.lfCrossoverHz &&
           a.wetLevelDb == b.wetLevelDb && a.stereoWidth == b.stereoWidth;
}
inline bool operator!=(const ReverbEnvironmentSettings& a, const ReverbEnvironmentSettings& b) { return !(a == b); }

namespace ReverbEnvironmentLimits {
constexpr float kRoomSizeMin = 1.0f,       kRoomSizeMax = 100.0f;
constexpr float kDecayMin = 0.1f,          kDecayMax = 30.0f;
constexpr float kPreDelayMin = 0.0f,       kPreDelayMax = 300.0f;
constexpr float kLevelDbMin = -60.0f,      kLevelDbMax = 6.0f;      // UI range
constexpr float kLevelDbFloor = -96.0f,    kLevelDbCeil = 12.0f;    // storage clamp
constexpr float kPercentMin = 0.0f,        kPercentMax = 100.0f;
constexpr float kHFCrossoverMin = 500.0f,  kHFCrossoverMax = 16000.0f;
constexpr float kLFCrossoverMin = 20.0f,   kLFCrossoverMax = 1000.0f;
constexpr float kTransitionMin = 0.0f,     kTransitionMax = 10.0f;  // s
constexpr float kExteriorDistanceMin = 0.0f, kExteriorDistanceMax = 100.0f; // m
}

const char* ReverbEnvironmentPresetName(ReverbEnvironmentPreset preset);
// Fills `out` with the preset's balanced settings. Returns false for Custom / out of range
// (leaving `out` untouched), so callers never clobber user values with a non-preset.
bool GetReverbEnvironmentPreset(ReverbEnvironmentPreset preset, ReverbEnvironmentSettings& out);
// Clamps every field into its valid range and replaces NaN/Inf with the default value.
ReverbEnvironmentSettings SanitizeReverbEnvironmentSettings(const ReverbEnvironmentSettings& in);
