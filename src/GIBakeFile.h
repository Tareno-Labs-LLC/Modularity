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
#include <string>
#include <vector>

#include "ThirdParty/glm/glm.hpp"

struct GIBakeReflection {
    int objectId = -1;
    int resolution = 0;
    int mipCount = 0;
    std::vector<uint16_t> texels; // RGB16F halfs, mip-major then face (+X,-X,+Y,-Y,+Z,-Z)
};

struct GIBakeData {
    glm::vec3 origin{0.0f};
    float spacing = 0.5f;
    glm::ivec3 dims{0};
    bool hasDirect = false;
    uint64_t inputHash = 0;
    std::vector<uint16_t> grid;
    std::vector<GIBakeReflection> reflections;
};

bool EncodeGIBake(const GIBakeData& data, std::vector<uint8_t>& out);
bool DecodeGIBake(const uint8_t* bytes, size_t size, GIBakeData& out, std::string* error);
bool LoadGIBake(const std::string& path, GIBakeData& out, std::string* error);

#if !MODULARITY_RUNTIME_ONLY
bool SaveGIBake(const std::string& absolutePath, const GIBakeData& data, std::string* error);
#endif
