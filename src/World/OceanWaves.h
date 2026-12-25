#pragma once
// The ocean's wave model, shared by the renderer (uniform tables) and gameplay (water height queries).
// Gerstner sum: for wave i, theta = k_i * dot(dir_i, p) - phase_i(t); the point at undisplaced p moves to
//   p + Q_i A_i dir_i cos(theta),  y = A_i sin(theta).
// Phases are computed in double and wrapped, so the surface never jumps however long the game runs.
#include "OceanTypes.h"

#include <cmath>

namespace World {

constexpr int kOceanWaveCount = 6;

struct OceanWaveTable {
    glm::vec4 a[kOceanWaveCount];   // dir.x, dir.z, k, amplitude
    glm::vec4 b[kOceanWaveCount];   // phase (rad), steepness Q, 0, 0
};

inline void BuildOceanWaveTable(const OceanParams& p, double timeSeconds, OceanWaveTable& out) {
    // Wavelength (m), amplitude (m), direction offset from the wind (degrees).
    static const double kLength[kOceanWaveCount] = {190.0, 104.0, 57.0, 31.0, 16.0, 8.5};
    static const double kAmp[kOceanWaveCount] = {1.15, 0.62, 0.30, 0.15, 0.07, 0.035};
    static const double kDir[kOceanWaveCount] = {0.0, 23.0, -31.0, 58.0, -72.0, 104.0};
    const double wind = static_cast<double>(p.windDegrees) * 3.14159265358979323846 / 180.0;
    for (int i = 0; i < kOceanWaveCount; ++i) {
        const double len = kLength[i] * static_cast<double>(std::max(p.waveLength, 0.1f));
        const double amp = kAmp[i] * static_cast<double>(p.waveAmplitude);
        const double k = 2.0 * 3.14159265358979323846 / len;
        const double omega = std::sqrt(9.81 * k) * static_cast<double>(p.waveSpeed);
        const double ang = wind + kDir[i] * 3.14159265358979323846 / 180.0;
        const double q = amp > 1e-6 ? std::min(1.0, static_cast<double>(p.choppiness) / (k * amp * kOceanWaveCount)) : 0.0;
        double phase = std::fmod(omega * timeSeconds, 2.0 * 3.14159265358979323846);
        out.a[i] = glm::vec4(static_cast<float>(std::cos(ang)), static_cast<float>(std::sin(ang)), static_cast<float>(k), static_cast<float>(amp));
        out.b[i] = glm::vec4(static_cast<float>(phase), static_cast<float>(q), 0.0f, 0.0f);
    }
}

// Water surface at world (x, z): height and normal, by iterating the Gerstner displacement back to the grid point.
struct OceanSurfaceSample {
    double height = 0.0;
    glm::vec3 normal = glm::vec3(0.0f, 1.0f, 0.0f);
};

inline OceanSurfaceSample SampleOceanSurface(const OceanParams& params, double timeSeconds, double x, double z) {
    OceanWaveTable t;
    BuildOceanWaveTable(params, timeSeconds, t);
    // Fixed-point inversion of p + horizontalDisplacement(p) = (x, z); converges in a few steps for Q <= 1.
    double px = x, pz = z;
    for (int iter = 0; iter < 4; ++iter) {
        double dx = 0.0, dz = 0.0;
        for (int i = 0; i < kOceanWaveCount; ++i) {
            const double th = t.a[i].z * (t.a[i].x * px + t.a[i].y * pz) - t.b[i].x;
            const double c = std::cos(th) * t.b[i].y * t.a[i].w;
            dx += c * t.a[i].x;
            dz += c * t.a[i].y;
        }
        px = x - dx;
        pz = z - dz;
    }
    OceanSurfaceSample s;
    double h = 0.0, gx = 0.0, gz = 0.0, ny = 1.0;
    for (int i = 0; i < kOceanWaveCount; ++i) {
        const double th = t.a[i].z * (t.a[i].x * px + t.a[i].y * pz) - t.b[i].x;
        h += t.a[i].w * std::sin(th);
        const double c = std::cos(th) * t.a[i].z * t.a[i].w;
        gx += t.a[i].x * c;
        gz += t.a[i].y * c;
        ny -= t.b[i].y * t.a[i].z * t.a[i].w * std::sin(th);
    }
    s.height = params.seaLevel + h;
    glm::vec3 n(static_cast<float>(-gx), static_cast<float>(std::max(ny, 0.05)), static_cast<float>(-gz));
    s.normal = glm::normalize(n);
    return s;
}

}  // namespace World
