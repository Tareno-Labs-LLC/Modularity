#pragma once
// Rendering.cpp helpers the voxel GI pass (RenderVoxelGI.cpp) shares. They live in
// Rendering.cpp's anonymous namespace; these are thin exported wrappers so the
// GI pass uses exactly the transforms, bounds and UV rules the surface draw does.
#include "SceneObject.h"

namespace VoxelGIHelpers {
// World model matrix (sprites billboard toward the given camera) and the world
// AABB of the object's local bounds. Returns false when the object has no bounds.
bool ResolveObjectTransform(const SceneObject& obj, const glm::vec3& cameraPosition,
                            const glm::vec3& cameraUp, glm::mat4& outModel,
                            glm::vec3& outBoundsMin, glm::vec3& outBoundsMax);
glm::vec4 SpriteUvRect(const SceneObject& obj);
glm::vec4 SurfaceUvTransform(const SceneObject* obj, const MaterialProperties& material);
uint64_t HashCombine(uint64_t seed, uint64_t value);
uint64_t HashFloat(float value);
uint64_t HashString(const std::string& value);
// Builds a compute program from a Resources/Shaders path (RenderVoxelGI.cpp). 0 on failure.
// `define`, when given, is defined right after the #version line.
unsigned int CompileComputeProgram(const char* path, std::string& error, const char* define = nullptr);
} // namespace VoxelGIHelpers
