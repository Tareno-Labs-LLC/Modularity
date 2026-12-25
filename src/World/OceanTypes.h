#pragma once
// Data shared between the world streamer (bakes it), the Engine (hands it over) and the renderer (draws it).
#include "../ThirdParty/glm/glm.hpp"

#include <cstdint>
#include <memory>
#include <vector>

namespace World {

// A square grid of ground heights (world Y) over [x0, x0+size] x [z0, z0+size], sample (i, j) at
// x0 + i*size/(res-1). The ocean shader reads it for water depth: colour, shore foam, transparency.
struct HeightGrid {
    double x0 = 0.0, z0 = 0.0, size = 1.0;
    int res = 0;
    std::vector<float> heights;
    uint64_t version = 0;     // unique per bake; the renderer re-uploads when it changes
};

struct OceanParams {
    bool enabled = false;
    float seaLevel = -22.0f;
    float waveAmplitude = 1.0f;       // multiplier on every wave height
    float waveLength = 1.0f;          // multiplier on every wavelength
    float waveSpeed = 1.0f;
    float windDegrees = 25.0f;        // direction the swell travels toward, degrees from +X toward +Z
    float choppiness = 0.8f;          // Gerstner horizontal displacement
    float clarity = 14.0f;            // metres of depth that hide 63% of the sea floor
    float foam = 0.7f;
    float reflection = 1.0f;
    int quality = 2;                  // 0 low, 1 medium, 2 high: ring density / detail normals
    glm::vec3 shallowColor = glm::vec3(0.07f, 0.36f, 0.40f);
    glm::vec3 deepColor = glm::vec3(0.008f, 0.07f, 0.16f);
    std::shared_ptr<const HeightGrid> nearGrid;   // fine, follows the viewer
    std::shared_ptr<const HeightGrid> farGrid;    // coarse, whole footprint
};

}  // namespace World
