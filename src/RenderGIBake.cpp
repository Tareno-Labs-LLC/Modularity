// Baked GI: the editor bake. Produces the probe grid that RenderBakedGI.cpp / frag.glsl sample.
//
// The live voxel cone tracer (RenderVoxelGI.cpp) does the light transport: for each tile of the
// probe grid, the volume is rebuilt around that tile from the Invariable objects only, lit by the
// Mixed + Baked lights with camera-independent (voxel-marched) visibility, bounced as configured,
// and then gi_probe_bake_comp.glsl runs the surface shader's own gather from every probe toward
// the six axes. Lights set to Baked additionally get their direct light stored per face.
// Editor only (and desktop GL 4.3 only: it needs compute); the runtime never links this file's
// bodies.

#include "Rendering.h"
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

#if !MODULARITY_RUNTIME_ONLY

namespace {

constexpr const char* kProbeBakePath = "Resources/Shaders/gi_probe_bake_comp.glsl";
constexpr size_t kMaxBakeProbes = 2000000;
constexpr uint32_t kProbeBatch = 65536;
constexpr int kMaxGiLights = 32;          // matches RenderVoxelGI.cpp / gi_inject_comp.glsl
constexpr int kRadianceUnit = 16;
constexpr int kAnisoUnit = 23;

// Same rule as the bake's voxel classification (RenderVoxelGI.cpp) for what counts as geometry.
bool IsBakeGeometry(const SceneObject& obj) {
    if (!obj.IsInvariable) return false;
    if (!IsObjectEnabledInHierarchy(obj) || !HasRendererComponent(obj)) return false;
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

uint64_t Renderer::giBakeInputHash(const std::vector<SceneObject>& sceneObjects,
                                   const SkyboxSettings& settings) const {
    using namespace VoxelGIHelpers;
    uint64_t h = 1469598103934665603ull;
    for (const SceneObject& obj : sceneObjects) {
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

bool Renderer::bakeGI(const std::vector<SceneObject>& sceneObjects, const SkyboxSettings& settings,
                      GIBakeData& out, std::string& status) {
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

    // --- Probe grid over the Invariable geometry ------------------------------------------
    glm::vec3 geoMin(FLT_MAX), geoMax(-FLT_MAX);
    int geometryCount = 0;
    for (const SceneObject& obj : sceneObjects) {
        if (!IsBakeGeometry(obj)) continue;
        if (!OptimizationState::meshFor(*this, obj)) continue;
        glm::mat4 model(1.0f);
        glm::vec3 lo(0.0f), hi(0.0f);
        if (!VoxelGIHelpers::ResolveObjectTransform(obj, glm::vec3(0.0f), glm::vec3(0.0f, 1.0f, 0.0f), model, lo, hi)) {
            continue;
        }
        geoMin = glm::min(geoMin, lo);
        geoMax = glm::max(geoMax, hi);
        ++geometryCount;
    }
    if (geometryCount == 0) {
        status = "Nothing to bake: mark the level's static meshes Invariable first.";
        return false;
    }
    const float spacing = std::clamp(settings.giBakeProbeSpacing, 0.1f, 4.0f);
    const glm::vec3 origin = geoMin - glm::vec3(spacing);
    const glm::vec3 span = (geoMax + glm::vec3(spacing)) - origin;
    const glm::ivec3 dims = glm::max(glm::ivec3(glm::ceil(span / spacing)) + glm::ivec3(1), glm::ivec3(2));
    const size_t probeCount = static_cast<size_t>(dims.x) * dims.y * dims.z;
    if (probeCount > kMaxBakeProbes || dims.x > 1024 || dims.y > 1024 || dims.z > 1024) {
        std::ostringstream msg;
        msg << "The probe grid would be " << dims.x << "x" << dims.y << "x" << dims.z
            << " probes; raise Probe Spacing (limit " << kMaxBakeProbes << " probes).";
        status = msg.str();
        return false;
    }

    // --- Lights ---------------------------------------------------------------------------
    std::vector<BakeLight> allLights;
    bool anyBaked = false;
    for (const SceneObject& obj : sceneObjects) {
        BakeLight bl;
        if (!BuildBakeLight(obj, bl)) continue;
        if (bl.light.type == 0 && !mainLightEnabled) continue;
        if (bl.light.type != 0 && !additionalLightsEnabled) continue;
        anyBaked = anyBaked || bl.baked;
        allLights.push_back(bl);
    }
    const bool bakeDirect = anyBaked;
    const uint32_t slabs = bakeDirect ? 12u : 6u;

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
    const int bakeResolution = std::clamp(settings.giBakeResolution, 64, 512);
    std::cerr << "[GIBake] " << geometryCount << " invariable objects, grid " << dims.x << "x" << dims.y << "x"
              << dims.z << " (" << probeCount << " probes, " << spacing << " m), " << tiles.size()
              << " tile(s), voxel res " << bakeResolution << ", " << allLights.size() << " light(s)"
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
    giBakeRunning = true;
    for (size_t tileIndex = 0; tileIndex < tiles.size() && ok; ++tileIndex) {
        const Tile& tile = tiles[tileIndex];
        gi.bake.active = true;
        gi.bake.center = tile.center;
        gi.bake.extent = tile.extent;
        gi.bake.resolution = bakeResolution;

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
            status = "The voxel GI update failed while baking (see the log).";
            ok = false;
            break;
        }

        const GLuint program = gi.probeBakeProgram;
        glUseProgram(program);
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
        std::cerr << "[GIBake] tile " << (tileIndex + 1) << "/" << tiles.size() << " done ("
                  << tileProbes << " probes, " << tileLights.size() << " lights)\n";
    }
    for (GLuint binding : {1u, 3u, 4u}) glBindBufferBase(GL_SHADER_STORAGE_BUFFER, binding, 0);
    glBindImageTexture(0, 0, 0, GL_FALSE, 0, GL_READ_ONLY, GL_R32UI);
    glBindImageTexture(5, 0, 0, GL_FALSE, 0, GL_READ_ONLY, GL_R8UI);
    glDeleteBuffers(2, outBuffers);
    glUseProgram(static_cast<GLuint>(prevProgram));
    gi.bake.active = false;
    giBakeRunning = false;
    // The volume now holds a bake tile; drop it so the live GI (if used) rebuilds cleanly.
    releaseVoxelGI();
    gi.staticSignature = gi.dynamicSignature = gi.lightSignature = 0;
    if (!ok) return false;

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
    out.inputHash = giBakeInputHash(sceneObjects, settings);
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
    if (droppedLightTiles) msg << "; " << droppedLightTiles << " tile(s) had more than 32 lights in reach";
    status = msg.str();
    std::cerr << "[GIBake] " << status << "\n";
    return true;
}

bool Renderer::bakeGIReflections(const std::vector<SceneObject>& sceneObjects, float nearPlane, float farPlane,
                                 std::vector<GIBakeReflection>& out, std::string& status) {
    out.clear();
    // Drop every capture so each probe re-renders with the freshly installed bake.
    for (auto& entry : reflectionCastTargets) {
        if (entry.second.fromBake) releaseReflectionCastTarget(entry.second);
        else entry.second.hasCapture = false;
    }
    updateReflectionCastTargets(sceneObjects, nearPlane, farPlane);

    GLint prevPackBuffer = 0;
    GLint prevAlignment = 4;
    glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &prevPackBuffer);
    glGetIntegerv(GL_PACK_ALIGNMENT, &prevAlignment);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    glPixelStorei(GL_PACK_ALIGNMENT, 2);
    for (const SceneObject& obj : sceneObjects) {
        if (!IsObjectEnabledInHierarchy(obj) || !obj.hasReflectionCast || !obj.reflectionCast.enabled) continue;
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

bool Renderer::bakeGI(const std::vector<SceneObject>&, const SkyboxSettings&, GIBakeData&, std::string& status) {
    status = "Baking GI needs desktop OpenGL 4.3 (compute shaders).";
    return false;
}

bool Renderer::bakeGIReflections(const std::vector<SceneObject>&, float, float, std::vector<GIBakeReflection>& out,
                                 std::string& status) {
    out.clear();
    status = "Baking GI needs desktop OpenGL 4.3 (compute shaders).";
    return false;
}

#endif // MODULARITY_OPENGL_ES
#endif // !MODULARITY_RUNTIME_ONLY
