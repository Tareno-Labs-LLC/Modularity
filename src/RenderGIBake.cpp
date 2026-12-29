// Baked GI: the editor bake. Produces the probe grid that RenderBakedGI.cpp / frag.glsl sample.
//
// The live voxel cone tracer (RenderVoxelGI.cpp) does the light transport: for each tile of the
// probe grid, the volume is rebuilt around that tile from the Invariable objects only, lit by the
// Mixed + Baked lights with camera-independent (voxel-marched) visibility, bounced as configured,
// and then gi_probe_bake_comp.glsl runs the surface shader's own gather from every probe toward
// the six axes. Lights set to Baked additionally get their direct light stored per face.
// Above 512 voxels a detail pass follows each tile: the finished tile stays as a coarse surround
// while small 256^3 volumes with the requested voxel size re-light the probes inside it. Shadow
// rays and cones that leave a small volume continue in the coarse one, so nothing leaks in or
// goes missing at its edges (MODU_BAKE_DETAIL in the gi_*_comp shaders).
// The direct light of Baked lights does not come from voxels: GIBakeTrace.cpp traces it against the
// real triangles, finely along surfaces (GIBakeDetail) and softened for the probes.
// Editor only (and desktop GL 4.3 only: it needs compute); the runtime never links this file's
// bodies.

#include "Rendering.h"
#include "GIBakeTrace.h"
#include "RenderVoxelGIInternal.h"
#include "RenderOptimizationInternal.h"
#include "Camera.h"

#include "ThirdParty/glm/gtc/packing.hpp"

#include <algorithm>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <iostream>
#include <sstream>
#include <unordered_map>

#if !MODULARITY_RUNTIME_ONLY

namespace {

constexpr const char* kProbeBakePath = "Resources/Shaders/gi_probe_bake_comp.glsl";
// Same peak radiance storage as two million direct + indirect probes.
// Indirect-only bakes can use twice as many probes for the same memory.
constexpr size_t kMaxBakeTexels = 2000000u * 12u;
constexpr uint32_t kProbeBatch = 65536;
constexpr size_t kMaxDetailBytes = 192u * 1024u * 1024u;  // video memory of the surface detail layer
constexpr int kDetailVolume = 256;         // voxels per axis of a detail tile
constexpr int kMaxGiLights = 32;          // matches RenderVoxelGI.cpp / gi_inject_comp.glsl
constexpr int kRadianceUnit = 16;
constexpr int kAnisoUnit = 23;

// Same rule as the bake's voxel classification (RenderVoxelGI.cpp) for what counts as geometry.
bool IsBakeGeometry(const SceneObject& obj) {
    if (!obj.IsInvariable) return false;
    if (!IsObjectEnabledInHierarchy(obj) || !DrawsOwnMesh(obj)) return false;
    if (obj.hasTerrain || obj.hasInstancer) return false;
    if (obj.renderType == RenderType::Sprite || obj.renderType == RenderType::Mirror) return false;
    if (obj.hasUI && obj.ui.type == UIElementType::Canvas && obj.ui.renderIn3D) return false;
    if (obj.material.alpha < 0.5f) return false;
    if (obj.hasSkeletalAnimation && obj.skeletal.enabled) return false;
    return true;
}

// Mirrors Rendering.cpp's forwardFromRotation (the light uniforms' direction).
glm::vec3 LightForward(const SceneObject& obj) {
    glm::mat4 rotation(1.0f);
    rotation = glm::rotate(rotation, glm::radians(obj.rotation.x), glm::vec3(1.0f, 0.0f, 0.0f));
    rotation = glm::rotate(rotation, glm::radians(obj.rotation.y), glm::vec3(0.0f, 1.0f, 0.0f));
    rotation = glm::rotate(rotation, glm::radians(obj.rotation.z), glm::vec3(0.0f, 0.0f, 1.0f));
    glm::vec3 f = glm::normalize(glm::vec3(rotation * glm::vec4(0.0f, 0.0f, 1.0f, 0.0f)));
    if (glm::length(f) < 1e-3f || !std::isfinite(f.x) || !std::isfinite(f.y) || !std::isfinite(f.z)) {
        f = glm::vec3(0.0f, 0.0f, 1.0f);
    }
    return f;
}

// The fields of Renderer::VoxelGILight the bake fills (that struct is private to Renderer).
struct BakeLightData {
    int type = 1;
    glm::vec3 pos = glm::vec3(0.0f);
    glm::vec3 dir = glm::vec3(0.0f, -1.0f, 0.0f);
    glm::vec3 color = glm::vec3(1.0f);
    float intensity = 1.0f;
    float range = 0.0f;
    float inner = 1.0f;
    float outer = 1.0f;
};
struct BakeLight {
    BakeLightData light;
    bool baked = false;    // LightBakeMode::Baked: direct light goes into the grid too
};

// The same values Rendering.cpp's light gathering hands the voxel GI for each light type, with
// shadow maps switched off: the bake must not depend on where the editor camera is.
bool BuildBakeLight(const SceneObject& obj, BakeLight& out) {
    if (!IsObjectEnabledInHierarchy(obj) || !obj.hasLight || !obj.light.enabled) return false;
    if (obj.light.bakeMode == LightBakeMode::Realtime) return false;
    const LightComponent& lc = obj.light;
    BakeLightData l;
    l.pos = obj.position;
    l.color = lc.color;
    l.intensity = lc.intensity;
    switch (lc.type) {
    case LightType::Directional:
        l.type = 0;
        l.dir = LightForward(obj);
        l.range = 0.0f;
        break;
    case LightType::Spot:
        l.type = 2;
        l.dir = LightForward(obj);
        l.range = glm::max(lc.range, 1.0f);
        l.inner = glm::cos(glm::radians(lc.innerAngle));
        l.outer = glm::cos(glm::radians(lc.outerAngle));
        break;
    case LightType::Area: {
        l.type = 3;
        l.dir = LightForward(obj);
        const float sizeHint = glm::max(lc.size.x, lc.size.y);
        l.range = (lc.range > 0.0f) ? lc.range : glm::max(sizeHint * 2.0f, 1.0f);
        break;
    }
    case LightType::Point:
    default:
        l.type = 1;
        l.range = glm::max(lc.range, 1.0f);
        break;
    }
    out.light = l;
    out.baked = lc.bakeMode == LightBakeMode::Baked;
    return true;
}

bool SphereTouchesBox(const glm::vec3& c, float r, const glm::vec3& lo, const glm::vec3& hi) {
    const glm::vec3 q = glm::clamp(c, lo, hi);
    const glm::vec3 d = c - q;
    return glm::dot(d, d) <= r * r;
}

GIBakeTraceLight TraceLight(const SceneObject& obj, const BakeLightData& l) {
    GIBakeTraceLight t;
    t.type = l.type;
    t.position = l.pos;
    t.direction = l.dir;
    t.color = l.color * l.intensity;
    t.range = l.range;
    t.innerCos = l.inner;
    t.outerCos = l.outer;
    t.areaSize = obj.light.size;
    t.areaFade = obj.light.edgeFade;
    t.radius = obj.light.softShadows ? std::clamp(obj.light.shadowSoftness, 0.0f, 0.2f) : 0.0f;
    // Like the shadow maps: directional shadows are always opaque.
    t.shadowOpacity = l.type == 0 ? 1.0f : std::clamp(obj.light.shadowOpacity, 0.0f, 1.0f);
    return t;
}

#if !MODULARITY_OPENGL_ES
// The alpha of a texture (or red, for an opacity map) small enough to trace against, if any of it
// is below the cutoff.
bool ReadCutoutMask(GLuint texture, bool opacityMap, float cutoff, GIBakeMask& out) {
    GLint width = 0, height = 0, alphaBits = 0, level = 0;
    glBindTexture(GL_TEXTURE_2D, texture);
    glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_ALPHA_SIZE, &alphaBits);
    glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &width);
    glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &height);
    if ((alphaBits == 0 && !opacityMap) || width < 1 || height < 1) return false;
    while (std::max(width, height) > 1024) {
        GLint w = 0, h = 0;
        glGetTexLevelParameteriv(GL_TEXTURE_2D, level + 1, GL_TEXTURE_WIDTH, &w);
        glGetTexLevelParameteriv(GL_TEXTURE_2D, level + 1, GL_TEXTURE_HEIGHT, &h);
        if (w < 1 || h < 1) break;      // no smaller mip
        width = w;
        height = h;
        ++level;
    }
    if (static_cast<size_t>(width) * height > size_t(1) << 26) return false;
    std::vector<uint8_t> pixels(static_cast<size_t>(width) * height * 4);
    glGetTexImage(GL_TEXTURE_2D, level, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
    out.width = width;
    out.height = height;
    out.cutoff = static_cast<uint8_t>(std::clamp(cutoff * 255.0f + 0.5f, 1.0f, 255.0f));
    out.alpha.resize(static_cast<size_t>(width) * height);
    bool any = false;
    for (size_t i = 0; i < out.alpha.size(); ++i) {
        out.alpha[i] = pixels[i * 4 + (opacityMap ? 0 : 3)];
        any = any || out.alpha[i] < out.cutoff;
    }
    return any;
}
#endif

bool InScope(const Renderer::GIBakeScope* scope, const SceneObject& obj) {
    return !scope || !scope->members || scope->members->count(RenderOwnerId(obj)) != 0;
}
// Geometry and lights that take part in lighting the scope, as opposed to receiving it.
bool AffectsScope(const Renderer::GIBakeScope* scope, const SceneObject& obj) {
    return !scope || scope->includeSurroundings || InScope(scope, obj);
}

void SetI(GLuint program, const char* name, int v) { glUniform1i(glGetUniformLocation(program, name), v); }
void SetF(GLuint program, const char* name, float v) { glUniform1f(glGetUniformLocation(program, name), v); }
void SetU(GLuint program, const char* name, unsigned int v) { glUniform1ui(glGetUniformLocation(program, name), v); }
void SetV3(GLuint program, const char* name, const glm::vec3& v) {
    glUniform3f(glGetUniformLocation(program, name), v.x, v.y, v.z);
}
void SetIV3(GLuint program, const char* name, const glm::ivec3& v) {
    glUniform3i(glGetUniformLocation(program, name), v.x, v.y, v.z);
}

} // namespace

uint64_t Renderer::giBakeInputHash(const std::vector<SceneObject>& allObjects,
                                   const SkyboxSettings& settings,
                                   const GIBakeScope* scope) const {
    using namespace VoxelGIHelpers;
    uint64_t h = 1469598103934665603ull;
    const RenderableList sceneObjects = renderables(allObjects, true);
    for (const SceneObject& obj : sceneObjects) {
        if (!AffectsScope(scope, obj)) continue;
        if (IsBakeGeometry(obj)) {
            h = HashCombine(h, static_cast<uint64_t>(obj.id));
            for (float f : {obj.position.x, obj.position.y, obj.position.z, obj.rotation.x, obj.rotation.y,
                            obj.rotation.z, obj.scale.x, obj.scale.y, obj.scale.z, obj.material.color.r,
                            obj.material.color.g, obj.material.color.b, obj.material.emissionColor.r,
                            obj.material.emissionColor.g, obj.material.emissionColor.b,
                            obj.material.emissionStrength, obj.material.alphaCutoff}) {
                h = HashCombine(h, HashFloat(f));
            }
            h = HashCombine(h, static_cast<uint64_t>(static_cast<int64_t>(obj.meshId)));
            h = HashCombine(h, HashString(obj.meshPath));
            h = HashCombine(h, HashString(obj.albedoTexturePath));
            h = HashCombine(h, HashString(obj.emissiveMapPath));
            if (!obj.opacityMapPath.empty()) h = HashCombine(h, HashString(obj.opacityMapPath));
            const glm::vec4 uv = VoxelGIHelpers::SurfaceUvTransform(&obj, obj.material);
            if (uv != glm::vec4(1.0f, 1.0f, 0.0f, 0.0f)) {
                for (float f : {uv.x, uv.y, uv.z, uv.w}) h = HashCombine(h, HashFloat(f));
            }
        }
        BakeLight bl;
        if (BuildBakeLight(obj, bl)) {
            const BakeLightData& l = bl.light;
            h = HashCombine(h, static_cast<uint64_t>(obj.id));
            h = HashCombine(h, static_cast<uint64_t>(l.type) * 2u + (bl.baked ? 1u : 0u));
            for (float f : {l.pos.x, l.pos.y, l.pos.z, l.dir.x, l.dir.y, l.dir.z, l.color.r, l.color.g,
                            l.color.b, l.intensity, l.range, l.inner, l.outer}) {
                h = HashCombine(h, HashFloat(f));
            }
            if (bl.baked) {
                const GIBakeTraceLight t = TraceLight(obj, l);
                for (float f : {t.areaSize.x, t.areaSize.y, t.areaFade, t.radius, t.shadowOpacity}) {
                    h = HashCombine(h, HashFloat(f));
                }
            }
        }
    }
    h = HashCombine(h, HashFloat(settings.giBakeProbeSpacing));
    h = HashCombine(h, static_cast<uint64_t>(settings.giBakeResolution));
    h = HashCombine(h, static_cast<uint64_t>(settings.giBounces));
    h = HashCombine(h, static_cast<uint64_t>(settings.giDiffuseCones));
    h = HashCombine(h, static_cast<uint64_t>(settings.giConeSteps));
    h = HashCombine(h, HashFloat(settings.giMaxExtent));
    h = HashCombine(h, HashFloat(ambientColor.r));
    h = HashCombine(h, HashFloat(ambientColor.g));
    h = HashCombine(h, HashFloat(ambientColor.b));
    return h;
}

#if !MODULARITY_OPENGL_ES

bool Renderer::bakeGI(const std::vector<SceneObject>& allObjects, const SkyboxSettings& settings,
                      GIBakeData& out, std::string& status, const GIBakeScope* scope) {
    using Clock = std::chrono::steady_clock;
    const auto startTime = Clock::now();
    status.clear();
    if (!giSupported()) {
        status = "Baking needs compute shaders: " + giUnsupportedReason();
        return false;
    }
    if (!ensureVoxelGIPrograms()) {
        status = "Voxel GI shaders failed to build: " + voxelGI.programError;
        return false;
    }
    VoxelGIState& gi = voxelGI;
    if (!gi.probeBakeTried) {
        gi.probeBakeTried = true;
        std::string error;
        gi.probeBakeProgram = VoxelGIHelpers::CompileComputeProgram(kProbeBakePath, error);
        if (!gi.probeBakeProgram) std::cerr << "[GIBake] probe shader failed: " << error << "\n";
    }
    if (!gi.probeBakeProgram) {
        status = "The probe bake shader failed to build (see the log).";
        return false;
    }

    const RenderableList sceneObjects = renderables(allObjects, true);

    // --- Probe grid over the Invariable geometry ------------------------------------------
    glm::vec3 geoMin(FLT_MAX), geoMax(-FLT_MAX);
    int geometryCount = 0;
    gi.bake.draws.clear();
    gi.bake.drawMin.clear();
    gi.bake.drawMax.clear();
    for (const SceneObject& obj : sceneObjects) {
        if (!IsBakeGeometry(obj) || !AffectsScope(scope, obj)) continue;
        Mesh* mesh = OptimizationState::meshFor(*this, obj);
        if (!mesh) continue;
        glm::mat4 model(1.0f);
        glm::vec3 lo(0.0f), hi(0.0f);
        if (!VoxelGIHelpers::ResolveObjectTransform(obj, glm::vec3(0.0f), glm::vec3(0.0f, 1.0f, 0.0f), model, lo, hi)) {
            continue;
        }
        gi.bake.draws.push_back({&obj, mesh, model});
        gi.bake.drawMin.push_back(lo);
        gi.bake.drawMax.push_back(hi);
        if (!InScope(scope, obj)) continue;
        geoMin = glm::min(geoMin, lo);
        geoMax = glm::max(geoMax, hi);
        ++geometryCount;
    }
    if (geometryCount == 0) {
        status = scope && scope->members
            ? "Nothing to bake: no enabled Invariable meshes under this Bake Config."
            : "Nothing to bake: mark the level's static meshes Invariable first.";
        return false;
    }
    // --- Lights ---------------------------------------------------------------------------
    std::vector<BakeLight> allLights;
    std::vector<GIBakeTraceLight> tracedLights;     // the Baked ones
    bool anyBaked = false;
    std::vector<int32_t> bakedLightIds;
    for (const SceneObject& obj : sceneObjects) {
        BakeLight bl;
        if (!AffectsScope(scope, obj) || !BuildBakeLight(obj, bl)) continue;
        if (bl.light.type == 0 && !mainLightEnabled) continue;
        if (bl.light.type != 0 && !additionalLightsEnabled) continue;
        anyBaked = anyBaked || bl.baked;
        if (bl.baked) {
            bakedLightIds.push_back(obj.id);
            tracedLights.push_back(TraceLight(obj, bl.light));
        }
        allLights.push_back(bl);
    }
    const bool bakeDirect = anyBaked;
    const uint32_t slabs = bakeDirect ? 12u : 6u;

    // Fit the padded grid before allocating. The file caps each axis at 1024
    // and packed height at 4096. All radiance slabs stack along Y.
    GLint max3D = 0;
    glGetIntegerv(GL_MAX_3D_TEXTURE_SIZE, &max3D);
    const int side = std::min(1024, max3D);
    const int height = std::min(side, std::min(4096, max3D) / static_cast<int>(slabs));
    const float requestedSpacing = std::clamp(settings.giBakeProbeSpacing, 0.05f, 4.0f);
    float spacing = requestedSpacing;
    glm::ivec3 dims(0);
    const auto fits = [&](float step) {
        // One probe beyond each end, plus the first sample. Check in floating
        // point before converting potentially very large world bounds to ints.
        const glm::dvec3 size = glm::ceil((glm::dvec3(geoMax) - glm::dvec3(geoMin)) / double(step)) + 3.0;
        if (!(size.x <= side && size.y <= height && size.z <= side)) return false;
        const glm::ivec3 grid(size);
        if (static_cast<size_t>(grid.x) * grid.y * grid.z > kMaxBakeTexels / slabs) return false;
        dims = grid;
        return true;
    };
    if (!fits(spacing)) {
        float low = spacing;
        spacing = 1000.0f; // Maximum spacing accepted by DecodeGIBake.
        if (!fits(spacing)) {
            status = "Probe grid cannot fit even at 1000 m spacing. Check Invariable mesh bounds.";
            return false;
        }
        // Keep the smallest passing spacing, including all rounding and padding.
        while (true) {
            const float mid = low + (spacing - low) * 0.5f;
            if (mid == low || mid == spacing) break;
            if (fits(mid)) spacing = mid;
            else low = mid;
        }
    }
    const glm::vec3 origin = geoMin - glm::vec3(spacing);

    // --- Triangles for the ray traced half ------------------------------------------------
    GIBakeTracer tracer;
    size_t untraced = 0;
    float receiverArea = 0.0f;
    {
        std::vector<GIBakeTriangle> triangles;
        size_t expected = 0;
        for (const auto& draw : gi.bake.draws) {
            if (const std::vector<float>* stream = GetObjectTriangleVertexStream(*draw.obj)) expected += stream->size() / 24;
        }
        triangles.reserve(expected);
        std::vector<GIBakeMask> masks;
        std::unordered_map<uint64_t, int> maskOf;       // texture + cutoff -> index, -1 = solid
        GLint previousTexture = 0, packAlignment = 4, packBuffer = 0;
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &previousTexture);
        glGetIntegerv(GL_PACK_ALIGNMENT, &packAlignment);
        glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &packBuffer);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        for (const auto& draw : gi.bake.draws) {
            const SceneObject& obj = *draw.obj;
            const std::vector<float>* stream = GetObjectTriangleVertexStream(obj);
            if (!stream || stream->size() < 24) { ++untraced; continue; }
            int mask = -1;
            // An opacity map replaces the albedo's alpha, as in the surface shader.
            const bool opacityMap = !obj.opacityMapPath.empty();
            const std::string& alphaPath = opacityMap ? obj.opacityMapPath : obj.albedoTexturePath;
            if (!alphaPath.empty()) {
                // The voxelizer's rule for what is solid.
                const float cutoff = obj.material.alphaCutoff > 0.0f ? obj.material.alphaCutoff : 0.05f;
                if (Texture* texture = getTexture(alphaPath, obj.material.textureFilter, opacityMap)) {
                    const uint64_t key = (static_cast<uint64_t>(texture->GetID()) << 32) |
                                         (static_cast<uint32_t>(cutoff * 65535.0f) * 2u + (opacityMap ? 1u : 0u));
                    const auto known = maskOf.find(key);
                    if (known != maskOf.end()) {
                        mask = known->second;
                    } else {
                        GIBakeMask read;
                        if (ReadCutoutMask(texture->GetID(), opacityMap, cutoff, read)) {
                            mask = static_cast<int>(masks.size());
                            masks.push_back(std::move(read));
                        }
                        maskOf.emplace(key, mask);
                    }
                }
            }
            const glm::vec4 uv = VoxelGIHelpers::SurfaceUvTransform(&obj, obj.material);
            const glm::mat3 normalMatrix = glm::transpose(glm::inverse(glm::mat3(draw.model)));
            const bool receiver = InScope(scope, obj) && isBakedDetailReceiver(obj);
            for (size_t i = 0; i + 23 < stream->size(); i += 24) {
                const float* v = stream->data() + i;
                GIBakeTriangle t;
                t.a = glm::vec3(draw.model * glm::vec4(v[0], v[1], v[2], 1.0f));
                t.b = glm::vec3(draw.model * glm::vec4(v[8], v[9], v[10], 1.0f));
                t.c = glm::vec3(draw.model * glm::vec4(v[16], v[17], v[18], 1.0f));
                const glm::vec3 cross = glm::cross(t.b - t.a, t.c - t.a);
                const float area = glm::length(cross);
                if (!(area > 1e-12f) || !std::isfinite(area)) continue;
                t.normal = cross / area;
                const glm::vec3 shading = normalMatrix * glm::vec3(v[3] + v[11] + v[19], v[4] + v[12] + v[20], v[5] + v[13] + v[21]);
                if (glm::dot(shading, t.normal) < 0.0f) t.normal = -t.normal;
                t.uvA = glm::vec2(v[6], v[7]) * glm::vec2(uv.x, uv.y) + glm::vec2(uv.z, uv.w);
                t.uvB = glm::vec2(v[14], v[15]) * glm::vec2(uv.x, uv.y) + glm::vec2(uv.z, uv.w);
                t.uvC = glm::vec2(v[22], v[23]) * glm::vec2(uv.x, uv.y) + glm::vec2(uv.z, uv.w);
                t.mask = mask;
                t.receiver = receiver;
                if (receiver) receiverArea += area * 0.5f;
                triangles.push_back(t);
            }
        }
        glPixelStorei(GL_PACK_ALIGNMENT, packAlignment);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, static_cast<GLuint>(packBuffer));
        glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(previousTexture));
        tracer.build(std::move(triangles), std::move(masks));
    }
    const size_t probeCount = static_cast<size_t>(dims.x) * dims.y * dims.z;

    // --- Tiles: one volume when the grid fits giMaxExtent, else overlapping volumes --------
    struct Tile { glm::ivec3 lo; glm::ivec3 size; glm::vec3 center; float extent; };
    std::vector<Tile> tiles;
    const float maxExtent = std::max(1.0f, settings.giMaxExtent);
    const glm::vec3 probeSpan = glm::vec3(dims - glm::ivec3(1)) * spacing;
    const float wholeExtent = std::max(std::max(probeSpan.x, probeSpan.y), probeSpan.z) + 2.0f * spacing;
    if (wholeExtent <= maxExtent) {
        tiles.push_back({glm::ivec3(0), dims, origin + probeSpan * 0.5f, std::max(1.0f, wholeExtent)});
    } else {
        // Each tile's probes sit in the middle half of its volume, so light from a quarter of the
        // volume on every side still reaches them.
        const int core = std::max(1, static_cast<int>(std::floor(maxExtent * 0.5f / spacing)));
        for (int z = 0; z < dims.z; z += core) {
            for (int y = 0; y < dims.y; y += core) {
                for (int x = 0; x < dims.x; x += core) {
                    Tile t;
                    t.lo = glm::ivec3(x, y, z);
                    t.size = glm::min(glm::ivec3(core), dims - t.lo);
                    t.center = origin + spacing * (glm::vec3(t.lo) + glm::vec3(t.size - glm::ivec3(1)) * 0.5f);
                    t.extent = maxExtent;
                    tiles.push_back(t);
                }
            }
        }
    }
    const int requestedResolution = NormalizeGIBakeResolution(settings.giBakeResolution);
    const int bakeResolution = std::min(requestedResolution, kGIBakeVolumeMax);
    bool detail = requestedResolution > kGIBakeVolumeMax && voxelGIAnisotropicSupported();
    if (detail && !gi.detailTried) {
        gi.detailTried = true;
        std::string error;
        gi.detailInjectProgram = VoxelGIHelpers::CompileComputeProgram("Resources/Shaders/gi_inject_comp.glsl", error, "MODU_BAKE_DETAIL");
        if (gi.detailInjectProgram) gi.detailBounceProgram = VoxelGIHelpers::CompileComputeProgram("Resources/Shaders/gi_bounce_comp.glsl", error, "MODU_BAKE_DETAIL");
        if (gi.detailBounceProgram) gi.detailProbeProgram = VoxelGIHelpers::CompileComputeProgram(kProbeBakePath, error, "MODU_BAKE_DETAIL");
        if (!gi.detailProbeProgram) std::cerr << "[GIBake] detail shaders failed: " << error << "\n";
    }
    if (detail && !gi.detailProbeProgram) {
        status = "The detail bake shaders failed to build (see the log). Use a resolution of 512 or less.";
        return false;
    }
    std::cerr << "[GIBake] " << geometryCount << " invariable objects, grid " << dims.x << "x" << dims.y << "x"
              << dims.z << " (" << probeCount << " probes, " << spacing << " m), " << tiles.size()
              << " tile(s), voxel res " << requestedResolution << ", " << allLights.size() << " light(s)"
              << (bakeDirect ? ", baked direct" : "") << "\n";

    SkyboxSettings tileSettings = settings;
    tileSettings.giResolution = bakeResolution;
    tileSettings.giVoxelShadows = true;
    tileSettings.giCullOffscreen = false;
    tileSettings.giDynamicObjects = false;
    tileSettings.giVolumeMode = 0;
    tileSettings.giUpdateRate = 0.0f;
    tileSettings.giAoStrength = 1.0f;

    std::vector<float> values(probeCount * slabs * 4, 0.0f);
    std::vector<uint8_t> valid(probeCount, 0);
    std::vector<glm::vec4> readValues(static_cast<size_t>(kProbeBatch) * slabs);
    std::vector<uint32_t> readValid(kProbeBatch);

    GLint prevProgram = 0;
    glGetIntegerv(GL_CURRENT_PROGRAM, &prevProgram);
    GLuint outBuffers[2] = {0, 0};
    glGenBuffers(2, outBuffers);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, outBuffers[0]);
    glBufferData(GL_SHADER_STORAGE_BUFFER, static_cast<GLsizeiptr>(readValues.size() * sizeof(glm::vec4)),
                 nullptr, GL_DYNAMIC_READ);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, outBuffers[1]);
    glBufferData(GL_SHADER_STORAGE_BUFFER, static_cast<GLsizeiptr>(readValid.size() * sizeof(uint32_t)),
                 nullptr, GL_DYNAMIC_READ);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);

    bool ok = true;
    size_t droppedLightTiles = 0;
    size_t detailTiles = 0;
    float detailVoxel = 0.0f;
    float progressNow = 0.0f;
    auto lastReport = Clock::now();
    const auto report = [&](float fraction) {
        progressNow = fraction;
        if (!scope || !scope->progress) return true;
        const auto now = Clock::now();
        if (now - lastReport < std::chrono::milliseconds(150)) return true;
        lastReport = now;
        if (scope->progress(fraction)) return true;
        status = "Bake cancelled; the previous bake was kept.";
        ok = false;
        return false;
    };
    giBakeRunning = true;
    // Lights and voxelizes one volume and gathers every probe of `tile` from it.
    const auto bakeTile = [&](const Tile& tile, int resolution) -> bool {
        gi.bake.active = true;
        gi.bake.center = tile.center;
        gi.bake.extent = tile.extent;
        gi.bake.resolution = resolution;

        // Lights that can reach this tile's volume: unbounded first, then nearest; the GI's
        // per-update light buffer holds 32.
        const glm::vec3 volLo = tile.center - glm::vec3(tile.extent * 0.5f);
        const glm::vec3 volHi = tile.center + glm::vec3(tile.extent * 0.5f);
        std::vector<const BakeLight*> tileLights;
        for (const BakeLight& bl : allLights) {
            const BakeLightData& l = bl.light;
            if (l.type == 0 || l.range <= 0.0f || SphereTouchesBox(l.pos, l.range, volLo, volHi)) {
                tileLights.push_back(&bl);
            }
        }
        std::sort(tileLights.begin(), tileLights.end(), [&](const BakeLight* a, const BakeLight* b) {
            const bool ua = a->light.type == 0 || a->light.range <= 0.0f;
            const bool ub = b->light.type == 0 || b->light.range <= 0.0f;
            if (ua != ub) return ua;
            const glm::vec3 da = a->light.pos - tile.center;
            const glm::vec3 db = b->light.pos - tile.center;
            return glm::dot(da, da) < glm::dot(db, db);
        });
        if (tileLights.size() > static_cast<size_t>(kMaxGiLights)) {
            tileLights.resize(kMaxGiLights);
            ++droppedLightTiles;
        }
        gi.lights.clear();
        uint32_t bakedMask = 0u;
        for (size_t i = 0; i < tileLights.size(); ++i) {
            const BakeLightData& src = tileLights[i]->light;
            VoxelGILight l;
            l.type = src.type;
            l.pos = src.pos;
            l.dir = src.dir;
            l.color = src.color;
            l.intensity = src.intensity;
            l.range = src.range;
            l.inner = src.inner;
            l.outer = src.outer;
            l.shadowMapIndex = -1;   // camera-independent: voxel-marched visibility only
            l.shadowKind = 0;
            gi.lights.push_back(l);
            if (tileLights[i]->baked) bakedMask |= 1u << static_cast<uint32_t>(i);
        }

        Camera tileCamera;
        tileCamera.position = tile.center;
        if (!updateVoxelGI(tileCamera, sceneObjects, tileSettings, 1, 1, glm::mat4(1.0f)) || !gi.hasData) {
            status = resolution > 256
                ? "The bake ran out of video memory or its shaders failed (see the log). Try a lower Bake Resolution."
                : "The voxel GI update failed while baking (see the log).";
            return false;
        }

        const bool inDetail = gi.bake.outer.active;
        const GLuint program = inDetail ? gi.detailProbeProgram : gi.probeBakeProgram;
        glUseProgram(program);
        if (inDetail) {
            bindGIBakeOuter(program);
            SetF(program, "coneReach", gi.bake.reach);
        }
        glActiveTexture(GL_TEXTURE0 + kRadianceUnit);
        glBindTexture(GL_TEXTURE_3D, gi.radiance);
        if (gi.hasAniso && gi.aniso) {
            glActiveTexture(GL_TEXTURE0 + kAnisoUnit);
            glBindTexture(GL_TEXTURE_3D, gi.aniso);
        }
        glActiveTexture(GL_TEXTURE0);
        SetI(program, "voxelVolume", kRadianceUnit);
        SetI(program, "voxelAniso", (gi.hasAniso && gi.aniso) ? kAnisoUnit : kRadianceUnit);
        SetI(program, "giAnisotropic", (gi.hasAniso && gi.aniso) ? 1 : 0);
        SetV3(program, "giVolumeMin", gi.boundsMin);
        SetF(program, "giVolumeExtent", gi.extent);
        SetF(program, "giVolumeResolution", static_cast<float>(gi.resolution));
        SetI(program, "giConeSteps", std::clamp(settings.giConeSteps, 4, 64));
        SetF(program, "giAoStrength", 1.0f);
        SetF(program, "giAnisoMaxLevel", static_cast<float>(std::max(0, gi.anisoLevels - 1)));
        SetI(program, "giDiffuseCones", settings.giDiffuseCones <= 4 ? 4 : 6);
        SetI(program, "volumeResolution", gi.resolution);
        SetV3(program, "probeOrigin", origin);
        SetF(program, "probeSpacing", spacing);
        SetIV3(program, "tileMin", tile.lo);
        SetIV3(program, "tileSize", tile.size);
        SetI(program, "bakeDirect", bakeDirect ? 1 : 0);
        SetU(program, "bakedMask", bakedMask);
        glBindImageTexture(0, gi.albedo, 0, GL_TRUE, 0, GL_READ_ONLY, GL_R32UI);
        glBindImageTexture(5, gi.coarse, 0, GL_TRUE, 0, GL_READ_ONLY, GL_R8UI);
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, gi.lightBuffer);
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 3, outBuffers[0]);
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 4, outBuffers[1]);

        const size_t tileProbes = static_cast<size_t>(tile.size.x) * tile.size.y * tile.size.z;
        for (size_t offset = 0; offset < tileProbes; offset += kProbeBatch) {
            if (!report(progressNow)) return false;
            const uint32_t count = static_cast<uint32_t>(std::min<size_t>(kProbeBatch, tileProbes - offset));
            SetU(program, "batchOffset", static_cast<unsigned int>(offset));
            SetU(program, "batchCount", count);
            glDispatchCompute((count + 63u) / 64u, 1, 1);
            glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT | GL_BUFFER_UPDATE_BARRIER_BIT);
            glBindBuffer(GL_SHADER_STORAGE_BUFFER, outBuffers[0]);
            glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0,
                               static_cast<GLsizeiptr>(static_cast<size_t>(count) * slabs * sizeof(glm::vec4)),
                               readValues.data());
            glBindBuffer(GL_SHADER_STORAGE_BUFFER, outBuffers[1]);
            glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, static_cast<GLsizeiptr>(count * sizeof(uint32_t)),
                               readValid.data());
            for (uint32_t i = 0; i < count; ++i) {
                const size_t local = offset + i;
                const int lx = static_cast<int>(local % static_cast<size_t>(tile.size.x));
                const int ly = static_cast<int>((local / static_cast<size_t>(tile.size.x)) % static_cast<size_t>(tile.size.y));
                const int lz = static_cast<int>(local / (static_cast<size_t>(tile.size.x) * tile.size.y));
                const glm::ivec3 g = tile.lo + glm::ivec3(lx, ly, lz);
                const size_t probe = (static_cast<size_t>(g.z) * dims.y + g.y) * dims.x + g.x;
                valid[probe] = readValid[i] ? 1 : 0;
                for (uint32_t s = 0; s < slabs; ++s) {
                    const glm::vec4& v = readValues[static_cast<size_t>(i) * slabs + s];
                    float* dst = &values[(probe * slabs + s) * 4];
                    dst[0] = std::isfinite(v.x) ? v.x : 0.0f;
                    dst[1] = std::isfinite(v.y) ? v.y : 0.0f;
                    dst[2] = std::isfinite(v.z) ? v.z : 0.0f;
                    dst[3] = std::isfinite(v.w) ? std::clamp(v.w, 0.0f, 1.0f) : 1.0f;
                }
            }
        }
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
        return true;
    };

    // Voxels only carry bounced light and occlusion for the probes; shadows are traced. A 16th of
    // the probe spacing is finer than the probes can show, and a small area gets there with the
    // coarse volume alone.
    const auto wantedVoxel = [&](const Tile& tile) {
        return std::max(tile.extent / static_cast<float>(requestedResolution), spacing / 16.0f);
    };
    const auto planDetail = [&](const Tile& tile) {
        std::vector<Tile> work;
        const float voxel = wantedVoxel(tile);
        if (!detail || voxel >= tile.extent / static_cast<float>(bakeResolution)) return work;
        const float detailExtent = voxel * static_cast<float>(kDetailVolume);
        const int core = std::max(1, static_cast<int>(std::floor(detailExtent * 0.5f / spacing)));
        const glm::ivec3 blocks = (tile.size + glm::ivec3(core - 1)) / core;
        const int blockCount = blocks.x * blocks.y * blocks.z;
        work.reserve(static_cast<size_t>(blockCount));
        for (int z = 0; z < blocks.z; ++z) for (int y = 0; y < blocks.y; ++y) for (int x = 0; x < blocks.x; ++x) {
            Tile t;
            t.lo = tile.lo + glm::ivec3(x, y, z) * core;
            t.size = glm::min(glm::ivec3(core), tile.lo + tile.size - t.lo);
            t.center = origin + spacing * (glm::vec3(t.lo) + glm::vec3(t.size - glm::ivec3(1)) * 0.5f);
            t.extent = detailExtent;
            // Nothing solid inside: finer voxels cannot change what the coarse volume saw.
            const glm::vec3 lo = t.center - glm::vec3(detailExtent * 0.5f);
            const glm::vec3 hi = t.center + glm::vec3(detailExtent * 0.5f);
            bool any = false;
            for (size_t i = 0; i < gi.bake.draws.size() && !any; ++i) {
                any = glm::all(glm::greaterThanEqual(gi.bake.drawMax[i], lo)) &&
                      glm::all(glm::lessThanEqual(gi.bake.drawMin[i], hi));
            }
            if (any) work.push_back(t);
        }
        return work;
    };
    // Planned up front so progress follows the work: tiles differ a lot in how much is in them.
    std::vector<std::vector<Tile>> detailWork;
    float totalWork = 0.0f, doneWork = 0.0f;
    constexpr float kVolumeWork = 10.0f;   // a tile's coarse volume, in detail volumes
    for (const Tile& tile : tiles) {
        detailWork.push_back(planDetail(tile));
        totalWork += kVolumeWork + static_cast<float>(detailWork.back().size());
    }
    // One light sample every half voxel of the requested resolution, as fine as fits in memory.
    const float detailTexel = std::clamp(2.0f * std::min(wholeExtent, maxExtent) / static_cast<float>(requestedResolution),
                                         0.015f, 0.10f);
    // Traced work in the same unit, from timings: the texel count stops growing at the memory limit.
    const float probeWork = static_cast<float>(probeCount) * (bakeDirect ? 5.0e-5f : 3.0e-5f);
    const float surfaceWork = bakeDirect ? std::min(receiverArea / (detailTexel * detailTexel), 5.0e6f) * 2.0e-4f : 0.0f;
    totalWork += probeWork + surfaceWork;

    for (size_t tileIndex = 0; tileIndex < tiles.size() && ok; ++tileIndex) {
        const Tile& tile = tiles[tileIndex];
        if (!report(doneWork / totalWork)) break;
        if (!bakeTile(tile, bakeResolution)) { ok = false; break; }
        doneWork += kVolumeWork;
        std::cerr << "[GIBake] tile " << (tileIndex + 1) << "/" << tiles.size() << " done\n";
        if (!detail || !gi.hasAniso) continue;
        if (detailWork[tileIndex].empty()) continue;

        // Keep what rays need from this volume as the surround; free the rest before allocating
        // the detail volume.
        auto& outer = gi.bake.outer;
        outer.albedo = gi.albedo; gi.albedo = 0;
        outer.coarse = gi.coarse; gi.coarse = 0;
        outer.aniso = gi.aniso; gi.aniso = 0;
        outer.boundsMin = gi.boundsMin;
        outer.extent = gi.extent;
        outer.resolution = gi.resolution;
        outer.anisoLevels = gi.anisoLevels;
        releaseVoxelGI();
        outer.active = true;

        // Cones stop after GI Cone Steps, which is a distance in voxels. Keep it the distance the
        // coarse volume had, or finer voxels would shorten every bounce.
        const float outerVoxel = outer.extent / static_cast<float>(outer.resolution);
        const int coneSteps = std::clamp(settings.giConeSteps, 4, 64);
        const float aperture = settings.giDiffuseCones <= 4 ? 0.7f : 0.57735f;
        float reach = outerVoxel, bounceReach = 2.0f * outerVoxel;
        for (int i = 0; i < coneSteps && reach < outer.extent * 2.0f; ++i) reach += std::max(outerVoxel, 2.0f * aperture * reach) * 0.5f;
        for (int i = 0; i < coneSteps && bounceReach < outer.extent; ++i) bounceReach *= 2.0f;
        gi.bake.reach = reach;
        gi.bake.bounceReach = std::min(bounceReach, outer.extent);

        detailVoxel = wantedVoxel(tile);
        const std::vector<Tile>& work = detailWork[tileIndex];
        for (size_t i = 0; i < work.size() && ok; ++i) {
            if (!report(doneWork / totalWork)) break;
            if (!bakeTile(work[i], kDetailVolume)) ok = false;
            ++detailTiles;
            doneWork += 1.0f;
        }
        for (GLuint* tex : {&outer.albedo, &outer.coarse, &outer.aniso}) {
            glDeleteTextures(1, tex);
            *tex = 0;
        }
        outer.active = false;
        releaseVoxelGI();
    }
    for (GLuint binding : {1u, 3u, 4u}) glBindBufferBase(GL_SHADER_STORAGE_BUFFER, binding, 0);
    glBindImageTexture(0, 0, 0, GL_FALSE, 0, GL_READ_ONLY, GL_R32UI);
    glBindImageTexture(5, 0, 0, GL_FALSE, 0, GL_READ_ONLY, GL_R8UI);
    glDeleteBuffers(2, outBuffers);
    glUseProgram(static_cast<GLuint>(prevProgram));
    gi.bake.active = false;
    gi.bake.draws.clear();
    gi.bake.drawMin.clear();
    gi.bake.drawMax.clear();
    giBakeRunning = false;
    // The volume now holds a bake tile; drop it so the live GI (if used) rebuilds cleanly.
    releaseVoxelGI();
    gi.staticSignature = gi.dynamicSignature = gi.lightSignature = 0;
    if (!ok) return false;

    // --- Baked lights, traced --------------------------------------------------------------
    const auto traceStart = Clock::now();
    if (!BakeGIProbeDirect(tracer, tracedLights, origin, spacing, dims, static_cast<int>(slabs), values, valid,
                           [&](float f) { return report((doneWork + probeWork * f) / totalWork); })) return false;
    doneWork += probeWork;
    const auto probesDone = Clock::now();
    GIBakeDetail surface;
    if (!BakeGISurfaceDetail(tracer, tracedLights, detailTexel, kMaxDetailBytes, surface,
                             [&](float f) { return report((doneWork + surfaceWork * f) / totalWork); })) return false;
    std::cerr << "[GIBake] traced " << tracer.triangleCount() << " triangles, " << receiverArea << " m2: probes "
              << std::chrono::duration<double>(probesDone - traceStart).count() << " s, surfaces "
              << std::chrono::duration<double>(Clock::now() - probesDone).count() << " s, "
              << surface.atlasTexels() / 512 << " bricks at " << surface.texelSize * 100.0f << " cm\n";

    // --- Fill probes buried in geometry from their valid neighbours ------------------------
    size_t invalidCount = 0;
    for (uint8_t v : valid) invalidCount += v ? 0 : 1;
    const size_t invalidBefore = invalidCount;
    std::vector<uint8_t> nextValid;
    for (int iteration = 0; iteration < 8 && invalidCount > 0; ++iteration) {
        nextValid = valid;
        for (int z = 0; z < dims.z; ++z) {
            for (int y = 0; y < dims.y; ++y) {
                for (int x = 0; x < dims.x; ++x) {
                    const size_t probe = (static_cast<size_t>(z) * dims.y + y) * dims.x + x;
                    if (valid[probe]) continue;
                    const glm::ivec3 neighbours[6] = {{x - 1, y, z}, {x + 1, y, z}, {x, y - 1, z},
                                                      {x, y + 1, z}, {x, y, z - 1}, {x, y, z + 1}};
                    float sum[12 * 4] = {};
                    int n = 0;
                    for (const glm::ivec3& q : neighbours) {
                        if (glm::any(glm::lessThan(q, glm::ivec3(0))) || glm::any(glm::greaterThanEqual(q, dims))) continue;
                        const size_t other = (static_cast<size_t>(q.z) * dims.y + q.y) * dims.x + q.x;
                        if (!valid[other]) continue;
                        for (uint32_t k = 0; k < slabs * 4; ++k) sum[k] += values[other * slabs * 4 + k];
                        ++n;
                    }
                    if (n == 0) continue;
                    for (uint32_t k = 0; k < slabs * 4; ++k) values[probe * slabs * 4 + k] = sum[k] / static_cast<float>(n);
                    nextValid[probe] = 1;
                }
            }
        }
        valid.swap(nextValid);
        invalidCount = 0;
        for (uint8_t v : valid) invalidCount += v ? 0 : 1;
    }

    // --- Pack: slabs stacked along Y (see GIBakeFile.h) ------------------------------------
    out = GIBakeData{};
    out.origin = origin;
    out.spacing = spacing;
    out.dims = dims;
    out.hasDirect = bakeDirect;
    out.detail = std::move(surface);
    out.inputHash = giBakeInputHash(allObjects, settings, scope);
    if (scope && scope->members) out.bakedLightIds = std::move(bakedLightIds);
    out.grid.resize(probeCount * slabs * 4);
    const size_t rowStride = static_cast<size_t>(dims.y) * slabs;
    for (int z = 0; z < dims.z; ++z) {
        for (int y = 0; y < dims.y; ++y) {
            for (int x = 0; x < dims.x; ++x) {
                const size_t probe = (static_cast<size_t>(z) * dims.y + y) * dims.x + x;
                for (uint32_t s = 0; s < slabs; ++s) {
                    const size_t texel = ((static_cast<size_t>(z) * rowStride + s * dims.y + y) * dims.x + x) * 4;
                    const float* src = &values[(probe * slabs + s) * 4];
                    for (int k = 0; k < 4; ++k) {
                        out.grid[texel + k] = static_cast<uint16_t>(glm::packHalf1x16(std::min(src[k], 65000.0f)));
                    }
                }
            }
        }
    }

    const double seconds = std::chrono::duration<double>(Clock::now() - startTime).count();
    std::ostringstream msg;
    msg.setf(std::ios::fixed);
    msg.precision(1);
    msg << "Baked " << dims.x << "x" << dims.y << "x" << dims.z << " probes in " << seconds << " s ("
        << tiles.size() << " tile" << (tiles.size() == 1 ? "" : "s") << ", " << invalidBefore
        << " buried probes filled";
    if (invalidCount) msg << ", " << invalidCount << " left";
    msg << ")";
    if (spacing > requestedSpacing) {
        msg.precision(4);
        msg << "; spacing auto-adjusted from " << requestedSpacing << " to " << spacing << " m";
    }
    if (detailTiles) {
        msg.precision(1);
        msg << "; " << detailVoxel * 100.0f << " cm voxels in " << detailTiles << " detail tiles";
    }
    if (!out.detail.empty()) {
        msg.precision(1);
        msg << "; baked lights at " << out.detail.texelSize * 100.0f << " cm on surfaces";
    }
    if (untraced) msg << "; " << untraced << " mesh(es) without readable triangles cast no baked shadow";
    if (droppedLightTiles) msg << "; " << droppedLightTiles << " tile(s) had more than 32 lights in reach";
    status = msg.str();
    std::cerr << "[GIBake] " << status << "\n";
    return true;
}

bool Renderer::bakeGIReflections(const std::vector<SceneObject>& sceneObjects, float nearPlane, float farPlane,
                                 std::vector<GIBakeReflection>& out, std::string& status,
                                 const std::unordered_set<int>* members) {
    out.clear();
    // Drop every capture so each probe re-renders with the freshly installed bake.
    for (auto& entry : reflectionCastTargets) {
        if (entry.second.fromBake) releaseReflectionCastTarget(entry.second);
        else entry.second.hasCapture = false;
    }
    bakeCaptureMembers = members;
    updateReflectionCastTargets(sceneObjects, nearPlane, farPlane);
    bakeCaptureMembers = nullptr;

    GLint prevPackBuffer = 0;
    GLint prevAlignment = 4;
    glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &prevPackBuffer);
    glGetIntegerv(GL_PACK_ALIGNMENT, &prevAlignment);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    glPixelStorei(GL_PACK_ALIGNMENT, 2);
    for (const SceneObject& obj : sceneObjects) {
        if (!IsObjectEnabledInHierarchy(obj) || !obj.hasReflectionCast || !obj.reflectionCast.enabled) continue;
        if (members && !members->count(obj.id)) continue;
        if (obj.reflectionCast.updateMode == ReflectionCastUpdateMode::EveryFrame) continue;
        auto it = reflectionCastTargets.find(obj.id);
        if (it == reflectionCastTargets.end()) continue;
        const ReflectionCastTarget& target = it->second;
        if (target.cube == 0 || !target.hasCapture || target.fromBake || target.resolution < 1) continue;
        GIBakeReflection r;
        r.objectId = obj.id;
        r.resolution = target.resolution;
        r.mipCount = std::max(1, static_cast<int>(target.maxLod) + 1);
        size_t total = 0;
        for (int m = 0; m < r.mipCount; ++m) {
            const size_t res = static_cast<size_t>(std::max(1, r.resolution >> m));
            total += res * res * 3 * 6;
        }
        r.texels.resize(total);
        glBindTexture(GL_TEXTURE_CUBE_MAP, target.cube);
        uint16_t* dst = r.texels.data();
        for (int m = 0; m < r.mipCount; ++m) {
            const int res = std::max(1, r.resolution >> m);
            for (int face = 0; face < 6; ++face) {
                glGetTexImage(GL_TEXTURE_CUBE_MAP_POSITIVE_X + face, m, GL_RGB, GL_HALF_FLOAT, dst);
                dst += static_cast<size_t>(res) * res * 3;
            }
        }
        glBindTexture(GL_TEXTURE_CUBE_MAP, 0);
        out.push_back(std::move(r));
    }
    glPixelStorei(GL_PACK_ALIGNMENT, prevAlignment);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, static_cast<GLuint>(prevPackBuffer));
    status = std::to_string(out.size()) + " reflection probe(s) baked";
    return true;
}

#else  // MODULARITY_OPENGL_ES

bool Renderer::bakeGI(const std::vector<SceneObject>&, const SkyboxSettings&, GIBakeData&, std::string& status,
                      const GIBakeScope*) {
    status = "Baking GI needs desktop OpenGL 4.3 (compute shaders).";
    return false;
}

bool Renderer::bakeGIReflections(const std::vector<SceneObject>&, float, float, std::vector<GIBakeReflection>& out,
                                 std::string& status, const std::unordered_set<int>*) {
    out.clear();
    status = "Baking GI needs desktop OpenGL 4.3 (compute shaders).";
    return false;
}

#endif // MODULARITY_OPENGL_ES
#endif // !MODULARITY_RUNTIME_ONLY
