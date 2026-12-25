#pragma once

// Baked GI file (.modugi): a 3D ambient-cube probe grid plus baked ReflectionCast cubemaps.
// Runtime-safe (read path works from .modupak / Android through the asset source); the writer is
// editor-only.
//
// Grid layout: 3D texture of size (dims.x, dims.y * slabs, dims.z), slabs = hasDirect ? 12 : 6.
// Slabs stack along Y because levels are much lower than they are wide, which keeps the
// texture inside GL_MAX_3D_TEXTURE_SIZE.
//   index = ((z * (dims.y * slabs) + slab * dims.y + y) * dims.x + x) * 4   (RGBA16F halfs)
// Slab 0..5 = indirect for face (+X,-X,+Y,-Y,+Z,-Z): rgb = radiance, a = cone visibility (1 - occluded).
// Slab 6..11 (hasDirect) = Baked-light direct irradiance on that face normal, rgb only.
// Probe (x,y,z) sits at world origin + spacing * vec3(x,y,z).

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "ThirdParty/glm/glm.hpp"

// Voxel resolution of a bake. A single volume stops at kGIBakeVolumeMax (video memory grows with
// the cube of it); above that the baker adds a detail pass of small high-resolution tiles.
constexpr int kGIBakeVolumeMax = 512;
constexpr int kGIBakeResolutionMax = 4096;
inline int NormalizeGIBakeResolution(int value) {
    if (value < 64) value = 64;
    if (value > kGIBakeResolutionMax) value = kGIBakeResolutionMax;
    return (value + 16) / 32 * 32;
}

struct GIBakeReflection {
    int objectId = -1;
    int resolution = 0;
    int mipCount = 0;
    std::vector<uint16_t> texels; // RGB16F halfs, mip-major then face (+X,-X,+Y,-Y,+Z,-Z)
};

// Light of Baked lights on surfaces, much finer than the probes. The space around surfaces is cut
// into bricks of 7^3 cells; a brick stores 8^3 texels, so neighbours share their border and
// hardware filtering never crosses into another brick. Smooth regions share one coarser brick.
//   g     = (P + face normal * kNormalOffset * texelSize - origin) / texelSize
//   index = texel floor(g / 7) of the index volume: atlas brick xyz, a = level + 1 (0 = nothing)
//   atlas = brick * 8 + (g - (floor(g / 7) >> level << level) * 7) / 2^level + 0.5
struct GIBakeDetail {
    static constexpr int kBrickTexels = 8;
    static constexpr int kMaxLevel = 3;
    static constexpr float kNormalOffset = 1.0f;
    static constexpr float kAoRadius = 0.8f;   // metres that count as contact shading
    glm::vec3 origin{0.0f};
    float texelSize = 0.0f;
    glm::ivec3 gridDims{0};         // index volume
    glm::ivec3 atlasBricks{0};
    std::vector<uint8_t> index;     // RGBA8 per grid cell, x fastest
    std::vector<uint32_t> color;    // RGB9_E5 light arriving, before N.L; atlas texels, x fastest
    std::vector<uint32_t> direction;// RGBA8: xyz * 0.5 + 0.5 toward the light (short = spread out), a = AO
    bool empty() const { return index.empty(); }
    size_t atlasTexels() const {
        return static_cast<size_t>(atlasBricks.x) * atlasBricks.y * atlasBricks.z * kBrickTexels * kBrickTexels * kBrickTexels;
    }
};

struct GIBakeData {
    glm::vec3 origin{0.0f};
    float spacing = 0.5f;
    glm::ivec3 dims{0};
    bool hasDirect = false;
    uint64_t inputHash = 0;
    std::vector<uint16_t> grid;
    std::vector<GIBakeReflection> reflections;
    // Area bakes (BakeConfig) only: ids of the Baked lights whose direct light is in the grid, so
    // the renderer drops exactly those from the live light list while the area is shown.
    std::vector<int32_t> bakedLightIds;
    GIBakeDetail detail;        // empty without Baked lights
};

bool EncodeGIBake(const GIBakeData& data, std::vector<uint8_t>& out);
bool DecodeGIBake(const uint8_t* bytes, size_t size, GIBakeData& out, std::string* error);
bool LoadGIBake(const std::string& path, GIBakeData& out, std::string* error);

// Scene loading: reads these bakes in the background, one after another, while the meshes load.
// They run to hundreds of megabytes, so files that do not fit comfortably in free RAM are left
// for LoadGIBake to read when they are needed.
void PreloadGIBakes(const std::vector<std::string>& paths);
// The preloaded bake, waiting for a read that has started. Null when it was not preloaded or
// could not be read; the caller then loads it itself and reports the error.
std::shared_ptr<GIBakeData> TakePreloadedGIBake(const std::string& path);
void DropPreloadedGIBakes();

#if !MODULARITY_RUNTIME_ONLY
bool SaveGIBake(const std::string& absolutePath, const GIBakeData& data, std::string* error);
#endif
