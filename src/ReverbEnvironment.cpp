#include "ReverbEnvironment.h"

#include <algorithm>
#include <cmath>

namespace {

struct PresetEntry {
    const char* name;
    ReverbEnvironmentSettings settings;
};

ReverbEnvironmentSettings MakeSettings(float roomSize, float decay, float preDelayMs,
                                       float reflectionsDb, float density, float lateDb,
                                       float diffusion, float hfDamping, float hfHz,
                                       float lfDamping, float lfHz, float wetDb, float width) {
    ReverbEnvironmentSettings s;
    s.roomSize = roomSize;
    s.decayTime = decay;
    s.preDelayMs = preDelayMs;
    s.reflectionsLevelDb = reflectionsDb;
    s.reflectionDensity = density;
    s.lateLevelDb = lateDb;
    s.diffusion = diffusion;
    s.hfDamping = hfDamping;
    s.hfCrossoverHz = hfHz;
    s.lfDamping = lfDamping;
    s.lfCrossoverHz = lfHz;
    s.wetLevelDb = wetDb;
    s.stereoWidth = width;
    return s;
}

// Each preset balances size, decay, reflection pattern and damping together rather than
// only scaling decay time. Small spaces: short, dense, well-diffused reflections and more
// HF absorption (soft furnishings). Large stone spaces: long pre-delay, sparse early field,
// long but HF-darkened tails. Outdoors: a few distant, heavily damped reflections only.
const PresetEntry kPresets[] = {
    //                      size  decay  pre   refl  dens  late  diff  hfD   hfHz    lfD   lfHz   wet    width
    {"Small Room",          {MakeSettings(  4.0f, 0.45f,  3.0f, -3.0f, 90.0f, -7.0f, 85.0f, 50.0f, 4500.0f, 10.0f, 200.0f, -11.0f,  75.0f)}},
    {"Medium Room",         {MakeSettings(  8.0f, 0.90f,  8.0f, -4.0f, 80.0f, -4.0f, 78.0f, 40.0f, 5000.0f, 10.0f, 200.0f,  -9.0f,  90.0f)}},
    {"Large Room",          {MakeSettings( 15.0f, 1.50f, 14.0f, -5.0f, 75.0f, -3.0f, 78.0f, 35.0f, 5000.0f,  5.0f, 200.0f,  -8.0f, 100.0f)}},
    {"Hallway",             {MakeSettings(  6.0f, 1.20f,  6.0f, -2.0f, 95.0f, -5.0f, 55.0f, 40.0f, 4500.0f, 10.0f, 220.0f,  -9.0f,  65.0f)}},
    {"Large Hall",          {MakeSettings( 32.0f, 2.60f, 25.0f, -7.0f, 70.0f, -2.0f, 88.0f, 45.0f, 4000.0f,  0.0f, 200.0f,  -7.0f, 100.0f)}},
    {"Cathedral",           {MakeSettings( 65.0f, 5.50f, 45.0f, -9.0f, 65.0f, -1.0f, 92.0f, 55.0f, 3500.0f,  0.0f, 180.0f,  -6.0f, 100.0f)}},
    {"Cave",                {MakeSettings( 22.0f, 3.20f, 18.0f, -3.0f, 60.0f, -3.0f, 60.0f, 30.0f, 6000.0f, 15.0f, 250.0f,  -6.0f,  90.0f)}},
    {"Underground Tunnel",  {MakeSettings( 10.0f, 2.40f, 10.0f, -2.0f, 85.0f, -3.0f, 45.0f, 50.0f, 3500.0f, 20.0f, 250.0f,  -7.0f,  60.0f)}},
    {"Outdoor Space",       {MakeSettings( 45.0f, 0.60f, 35.0f,-12.0f, 25.0f,-15.0f, 40.0f, 75.0f, 2500.0f, 30.0f, 300.0f, -16.0f, 100.0f)}},
};

constexpr int kPresetCount = static_cast<int>(sizeof(kPresets) / sizeof(kPresets[0]));

float SanitizeValue(float v, float lo, float hi, float fallback) {
    if (!std::isfinite(v)) return fallback;
    return std::min(std::max(v, lo), hi);
}

} // namespace

const char* ReverbEnvironmentPresetName(ReverbEnvironmentPreset preset) {
    const int index = static_cast<int>(preset);
    if (index >= 0 && index < kPresetCount) return kPresets[index].name;
    return "Custom";
}

bool GetReverbEnvironmentPreset(ReverbEnvironmentPreset preset, ReverbEnvironmentSettings& out) {
    const int index = static_cast<int>(preset);
    if (index < 0 || index >= kPresetCount) return false;
    out = kPresets[index].settings;
    return true;
}

ReverbEnvironmentSettings SanitizeReverbEnvironmentSettings(const ReverbEnvironmentSettings& in) {
    using namespace ReverbEnvironmentLimits;
    const ReverbEnvironmentSettings d{};
    ReverbEnvironmentSettings s;
    s.roomSize = SanitizeValue(in.roomSize, kRoomSizeMin, kRoomSizeMax, d.roomSize);
    s.decayTime = SanitizeValue(in.decayTime, kDecayMin, kDecayMax, d.decayTime);
    s.preDelayMs = SanitizeValue(in.preDelayMs, kPreDelayMin, kPreDelayMax, d.preDelayMs);
    s.reflectionsLevelDb = SanitizeValue(in.reflectionsLevelDb, kLevelDbFloor, kLevelDbCeil, d.reflectionsLevelDb);
    s.reflectionDensity = SanitizeValue(in.reflectionDensity, kPercentMin, kPercentMax, d.reflectionDensity);
    s.lateLevelDb = SanitizeValue(in.lateLevelDb, kLevelDbFloor, kLevelDbCeil, d.lateLevelDb);
    s.diffusion = SanitizeValue(in.diffusion, kPercentMin, kPercentMax, d.diffusion);
    s.hfDamping = SanitizeValue(in.hfDamping, kPercentMin, kPercentMax, d.hfDamping);
    s.hfCrossoverHz = SanitizeValue(in.hfCrossoverHz, kHFCrossoverMin, kHFCrossoverMax, d.hfCrossoverHz);
    s.lfDamping = SanitizeValue(in.lfDamping, kPercentMin, kPercentMax, d.lfDamping);
    s.lfCrossoverHz = SanitizeValue(in.lfCrossoverHz, kLFCrossoverMin, kLFCrossoverMax, d.lfCrossoverHz);
    s.wetLevelDb = SanitizeValue(in.wetLevelDb, kLevelDbFloor, kLevelDbCeil, d.wetLevelDb);
    s.stereoWidth = SanitizeValue(in.stereoWidth, kPercentMin, kPercentMax, d.stereoWidth);
    return s;
}
