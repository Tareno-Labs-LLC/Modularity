#pragma once
// Ray tracing half of the GI bake (editor only): traces the scene's real triangles on worker
// threads. It fills the surface detail layer (GIBakeDetail) with the direct light, light direction
// and contact shading of lights set to Baked, and cleans up the coarse probes. No OpenGL here:
// RenderGIBake.cpp gathers the triangles and textures.

#include "GIBakeFile.h"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

struct GIBakeTriangle {
    glm::vec3 a{0.0f}, b{0.0f}, c{0.0f};
    glm::vec3 normal{0.0f, 1.0f, 0.0f};   // unit, on the side the mesh is lit from
    glm::vec2 uvA{0.0f}, uvB{0.0f}, uvC{0.0f};
    int32_t mask = -1;                    // index into the cutout masks, -1 = solid
    bool receiver = false;                // gets surface detail; others only cast shadows
};

// Alpha of a cutout texture; a ray passes where it is below the cutoff.
struct GIBakeMask {
    int width = 0, height = 0;
    uint8_t cutoff = 128;
    std::vector<uint8_t> alpha;
};

// Falloff matches frag.glsl's light loop.
struct GIBakeTraceLight {
    int type = 1;                         // 0 directional, 1 point, 2 spot, 3 area
    glm::vec3 position{0.0f};
    glm::vec3 direction{0.0f, -1.0f, 0.0f};
    glm::vec3 color{1.0f};                // times intensity
    float range = 0.0f;                   // 0 = unbounded
    float innerCos = 1.0f, outerCos = 1.0f;
    glm::vec2 areaSize{1.0f};
    float areaFade = 0.2f;
    float radius = 0.0f;                  // size of the source in metres: wider = softer shadows
    float shadowOpacity = 1.0f;
};

class GIBakeTracer {
public:
    void build(std::vector<GIBakeTriangle> triangles, std::vector<GIBakeMask> masks);
    bool empty() const { return tris_.empty(); }
    size_t triangleCount() const { return tris_.size(); }

    bool occluded(const glm::vec3& origin, const glm::vec3& dir, float maxDistance) const;
    // Nearest hit within maxDistance; `back` is true when the ray met the unlit side.
    bool nearest(const glm::vec3& origin, const glm::vec3& dir, float maxDistance, float& distance, bool& back) const;
    // Nearest point on a receiver that `p` is in front of, kept `inset` away from the surface's
    // borders: right on one, it could lie in the wall or ceiling that meets it there.
    bool nearestReceiver(const glm::vec3& p, float radius, float inset, glm::vec3& point, glm::vec3& normal) const;

    struct Node { glm::vec3 lo; uint32_t first; glm::vec3 hi; uint32_t count; };   // count 0 = inner
    struct Tri { glm::vec3 a, e1, e2; };
    struct TriInfo { glm::vec3 normal; glm::vec2 uvA, uvB, uvC; int32_t mask; bool receiver;
                     uint8_t flatEdges; };   // bit e: the surface goes on, flat, beyond edge e
    const std::vector<Tri>& triangles() const { return tris_; }
    const std::vector<TriInfo>& triangleInfo() const { return info_; }

private:
    bool passesMask(uint32_t tri, float u, float v) const;
    std::vector<Node> nodes_;
    std::vector<Tri> tris_;
    std::vector<TriInfo> info_;
    std::vector<GIBakeMask> masks_;
};

// Called on the calling thread with 0..1 while workers run; return false to cancel.
using GIBakeProgress = std::function<bool(float)>;

// Bakes the surface detail layer. `texelSize` is what to aim for; it grows until the layer fits.
// Returns false when cancelled. `out` stays empty when there is nothing to store.
bool BakeGISurfaceDetail(const GIBakeTracer& tracer, const std::vector<GIBakeTraceLight>& lights,
                         float texelSize, size_t maxGpuBytes, GIBakeDetail& out, const GIBakeProgress& progress);

// Replaces the direct light of the coarse probes (slabs 6..11 of each probe in `values`, laid out
// probe-major with 12 vec4 slabs) with traced, softened light, and clears `valid` for probes that
// are inside or behind geometry. Returns false when cancelled.
bool BakeGIProbeDirect(const GIBakeTracer& tracer, const std::vector<GIBakeTraceLight>& lights,
                       const glm::vec3& origin, float spacing, const glm::ivec3& dims, int slabs,
                       std::vector<float>& values, std::vector<uint8_t>& valid, const GIBakeProgress& progress);
