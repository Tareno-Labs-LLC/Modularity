// Baked GI runtime: loads a .modugi bake (GIBakeFile.h) and uploads its ambient-cube probe
// grid as one RGBA16F 3D texture that frag.glsl samples on desktop GL and GLES alike. The
// baked ReflectionCast cubes are kept CPU-side and uploaded by updateReflectionCastTargets
// when their probe target is created. Everything here is runtime-safe; the bake itself lives
// in RenderGIBake.cpp (editor only).

#include "Rendering.h"
#include "HardwareProfile.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <future>
#include <iostream>
#include <memory>

namespace {

// Unit 16 is the live voxel volume's unit; the two are never active in the same pass, and on
// GLES the live GI samplers are compiled out. Needs more than 16 fragment units.
constexpr int kBakedGIUnit = 16;

bool BakedGIUnitAvailable() {
    return Modularity::HardwareProfile::Static().maxTextureImageUnits > kBakedGIUnit;
}

// The surface detail layer takes units 23, 30 and 31 (see the surface pass). Desktop GL only.
bool BakedDetailSupported() {
#if MODULARITY_OPENGL_ES
    return false;
#else
    return Modularity::HardwareProfile::Static().maxTextureImageUnits >= 32;
#endif
}

// Uploading must not be affected by, or leave behind, any pixel store or binding state.
struct UploadState {
    GLint buffer = 0, alignment = 4, active = GL_TEXTURE0;
    explicit UploadState(GLint wantedAlignment) {
        glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &buffer);
        glGetIntegerv(GL_UNPACK_ALIGNMENT, &alignment);
        glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);   // a stray PBO would turn the pointer into an offset
        glPixelStorei(GL_UNPACK_ALIGNMENT, wantedAlignment);
        glActiveTexture(GL_TEXTURE0 + kBakedGIUnit);
    }
    ~UploadState() {
        glBindTexture(GL_TEXTURE_3D, 0);
        glActiveTexture(static_cast<GLenum>(active));
        glPixelStorei(GL_UNPACK_ALIGNMENT, alignment);
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, static_cast<GLuint>(buffer));
    }
};

unsigned int NewBakedTexture(GLint internalFormat, const glm::ivec3& size, GLenum format, GLenum type, GLint filter,
                             const void* pixels) {
    GLuint texture = 0;
    glGenTextures(1, &texture);
    glBindTexture(GL_TEXTURE_3D, texture);
    glTexImage3D(GL_TEXTURE_3D, 0, internalFormat, size.x, size.y, size.z, 0, format, type, pixels);
    glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MIN_FILTER, filter);
    glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MAG_FILTER, filter);
    glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_R, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_BASE_LEVEL, 0);
    glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MAX_LEVEL, 0);
    return texture;
}

} // namespace

struct Renderer::BakeAreaLoad {
    int configId = -1;
    std::string path;
    std::future<std::shared_ptr<GIBakeData>> read;
    std::shared_ptr<GIBakeData> data;
    BakedGIState state;     // being filled; moved into the variant when complete
    int nextSlice = 0;
};

bool Renderer::uploadBakedGI(const GIBakeData& data) {
    releaseBakedGI();
    const uint64_t revision = bakedGI.reflectionRevision;
    if (!beginBakedGrid(bakedGI, data)) return false;
    uploadBakedSlices(bakedGI, data, 0, SIZE_MAX);
    bakedGI.reflectionRevision = revision + 1;
    bakedGI.valid = true;
    refreshBakedDetailLoaded();
    return true;
}

bool Renderer::beginBakedGrid(BakedGIState& state, const GIBakeData& data) {
    if (!BakedGIUnitAvailable()) return false;
    const int slabs = data.hasDirect ? 12 : 6;
    const glm::ivec3 dims = data.dims;
    if (dims.x < 1 || dims.y < 1 || dims.z < 1) return false;
    const size_t expected = static_cast<size_t>(dims.x) * dims.y * dims.z * slabs * 4;
    if (data.grid.size() != expected) return false;

    GLint max3D = 0;
    glGetIntegerv(GL_MAX_3D_TEXTURE_SIZE, &max3D);
    if (max3D > 0 && (dims.x > max3D || dims.y * slabs > max3D || dims.z > max3D)) {
        std::cerr << "[BakedGI] grid " << dims.x << "x" << dims.y * slabs << "x" << dims.z
                  << " exceeds GL_MAX_3D_TEXTURE_SIZE " << max3D << "; rebake with a larger spacing\n";
        return false;
    }

    UploadState upload(2);
    state.gridTex = NewBakedTexture(GL_RGBA16F, glm::ivec3(dims.x, dims.y * slabs, dims.z), GL_RGBA, GL_HALF_FLOAT,
                                    GL_LINEAR, nullptr);

    state.origin = data.origin;
    state.spacing = data.spacing;
    state.dims = dims;
    state.hasDirect = data.hasDirect;
    state.inputHash = data.inputHash;
    state.gpuBytes = expected * sizeof(uint16_t);
    state.reflections = data.reflections;
    state.bakedLightIds = data.bakedLightIds;

#if !MODULARITY_OPENGL_ES
    const GIBakeDetail& detail = data.detail;
    const glm::ivec3 atlas = detail.atlasBricks * GIBakeDetail::kBrickTexels;
    if (!detail.empty() && BakedDetailSupported() &&
        (max3D <= 0 || (glm::all(glm::lessThanEqual(atlas, glm::ivec3(max3D))) &&
                        glm::all(glm::lessThanEqual(detail.gridDims, glm::ivec3(max3D)))))) {
        state.detailIndexTex = NewBakedTexture(GL_RGBA8, detail.gridDims, GL_RGBA, GL_UNSIGNED_BYTE, GL_NEAREST,
                                               nullptr);
        state.detailColorTex = NewBakedTexture(GL_RGB9_E5, atlas, GL_RGB, GL_UNSIGNED_INT_5_9_9_9_REV, GL_LINEAR, nullptr);
        state.detailDirectionTex = NewBakedTexture(GL_RGBA8, atlas, GL_RGBA, GL_UNSIGNED_BYTE, GL_LINEAR, nullptr);
        state.detailOrigin = detail.origin;
        state.detailTexel = detail.texelSize;
        state.detailGridDims = detail.gridDims;
        state.detailAtlasBricks = detail.atlasBricks;
        state.gpuBytes += detail.index.size() + detail.atlasTexels() * 8;
    }
#endif
    return true;
}

int Renderer::bakedSliceCount(const BakedGIState& state) {
    return state.dims.z + (state.detailColorTex ? state.detailGridDims.z + state.detailAtlasBricks.z * GIBakeDetail::kBrickTexels : 0);
}

int Renderer::uploadBakedSlices(BakedGIState& state, const GIBakeData& data, int first, size_t maxBytes) {
    const int total = bakedSliceCount(state);
    if (!state.gridTex) return total;
    UploadState upload(2);
    const auto slicesFor = [&](size_t sliceBytes, int left) {
        return static_cast<int>(std::min<size_t>(std::max<size_t>(1, maxBytes / sliceBytes), static_cast<size_t>(left)));
    };
    if (first < state.dims.z) {
        const int height = state.dims.y * (state.hasDirect ? 12 : 6);
        const size_t slice = static_cast<size_t>(state.dims.x) * height * 4;
        const int count = slicesFor(slice * sizeof(uint16_t), state.dims.z - first);
        glBindTexture(GL_TEXTURE_3D, state.gridTex);
        glTexSubImage3D(GL_TEXTURE_3D, 0, 0, 0, first, state.dims.x, height, count, GL_RGBA, GL_HALF_FLOAT,
                        data.grid.data() + slice * static_cast<size_t>(first));
        first += count;
        if (maxBytes != SIZE_MAX) return first;
    }
#if !MODULARITY_OPENGL_ES
    const int atlasStart = state.dims.z + state.detailGridDims.z;
    if (first < total && first < atlasStart) {
        const size_t slice = static_cast<size_t>(state.detailGridDims.x) * state.detailGridDims.y * 4;
        const int z = first - state.dims.z;
        const int count = slicesFor(slice, state.detailGridDims.z - z);
        glBindTexture(GL_TEXTURE_3D, state.detailIndexTex);
        glTexSubImage3D(GL_TEXTURE_3D, 0, 0, 0, z, state.detailGridDims.x, state.detailGridDims.y, count, GL_RGBA,
                        GL_UNSIGNED_BYTE, data.detail.index.data() + slice * static_cast<size_t>(z));
        first += count;
        if (maxBytes != SIZE_MAX) return first;
    }
    if (first < total) {
        const glm::ivec3 atlas = state.detailAtlasBricks * GIBakeDetail::kBrickTexels;
        const size_t slice = static_cast<size_t>(atlas.x) * atlas.y;
        const int z = first - atlasStart;
        const int count = slicesFor(slice * 8, total - first);
        glBindTexture(GL_TEXTURE_3D, state.detailColorTex);
        glTexSubImage3D(GL_TEXTURE_3D, 0, 0, 0, z, atlas.x, atlas.y, count, GL_RGB, GL_UNSIGNED_INT_5_9_9_9_REV,
                        data.detail.color.data() + slice * static_cast<size_t>(z));
        glBindTexture(GL_TEXTURE_3D, state.detailDirectionTex);
        glTexSubImage3D(GL_TEXTURE_3D, 0, 0, 0, z, atlas.x, atlas.y, count, GL_RGBA, GL_UNSIGNED_BYTE,
                        data.detail.direction.data() + slice * static_cast<size_t>(z));
        first += count;
    }
#endif
    return first;
}

void Renderer::deleteBakedTextures(BakedGIState& state) {
    for (unsigned int* texture : {&state.gridTex, &state.detailIndexTex, &state.detailColorTex, &state.detailDirectionTex}) {
        if (*texture) glDeleteTextures(1, texture);
        *texture = 0;
    }
}

void Renderer::releaseBakedState(BakedGIState& state) {
    deleteBakedTextures(state);
    const std::string failed = state.failedPath;
    state = BakedGIState{};
    state.failedPath = failed;
}

// The bake used the same rule, on top of what makes an object bake geometry at all.
bool Renderer::isBakedDetailReceiver(const SceneObject& obj) {
    return obj.IsInvariable && !obj.hasTerrain && !obj.hasInstancer && obj.renderType != RenderType::Sprite &&
           obj.renderType != RenderType::Mirror && obj.material.alpha >= 0.5f && obj.material.alphaCutoff <= 0.0f &&
           !(obj.hasSkeletalAnimation && obj.skeletal.enabled);
}

void Renderer::refreshBakedDetailLoaded() {
    bakedDetailLoaded = bakedGI.valid && bakedGI.detailColorTex != 0;
    for (const BakeArea& area : bakeAreas) {
        if (area.shown >= 0 && area.variants[static_cast<size_t>(area.shown)].state.detailColorTex) bakedDetailLoaded = true;
    }
}

// ---- Bake areas ---------------------------------------------------------------------------
namespace {
constexpr int kBakeAreaScanFrames = 15;                      // ownership is re-read this often
constexpr size_t kBakeUploadBytesPerFrame = 4u * 1024 * 1024; // about a millisecond over PCIe
} // namespace

int Renderer::bakeAreaAt(const glm::vec3& position) const {
    int best = -1;
    float bestVolume = 0.0f;
    for (const BakeArea& area : bakeAreas) {
        if (area.shown < 0) continue;
        const BakedGIState& s = area.variants[static_cast<size_t>(area.shown)].state;
        const glm::vec3 size = glm::vec3(s.dims - glm::ivec3(1)) * s.spacing;
        if (glm::any(glm::lessThan(position, s.origin)) ||
            glm::any(glm::greaterThan(position, s.origin + size))) continue;
        const float volume = size.x * size.y * size.z;
        if (best < 0 || volume < bestVolume) {
            best = area.configId;
            bestVolume = volume;
        }
    }
    return best;
}

int Renderer::bakeAreaFor(const SceneObject& obj) const {
    if (bakeAreas.empty()) return -1;
    const auto owner = bakeAreaOwner.find(RenderOwnerId(obj));
    const int owned = owner != bakeAreaOwner.end() ? owner->second : -1;
    if (obj.IsInvariable) {
        // Level geometry follows the hierarchy. Outside every area it uses the scene bake, or the
        // area around it when there is no scene bake.
        if (owned >= 0 || bakedGI.valid) return owned;
        return bakeAreaAt(obj.position);
    }
    // Things that move take the light of wherever they are.
    const int inside = bakeAreaAt(obj.position);
    return inside >= 0 ? inside : (bakedGI.valid ? -1 : owned);
}

const Renderer::BakedGIState* Renderer::bakedStateFor(int areaId) const {
    if (areaId >= 0) {
        for (const BakeArea& area : bakeAreas) {
            if (area.configId != areaId) continue;
            if (area.shown >= 0) return &area.variants[static_cast<size_t>(area.shown)].state;
            break;
        }
    }
    return bakedGI.valid && bakedGI.gridTex ? &bakedGI : nullptr;
}

void Renderer::refreshBakeAreaState() {
    bakeAreaLights.clear();
    bakeAreasReady = false;
    for (const BakeArea& area : bakeAreas) {
        if (area.shown < 0) continue;
        bakeAreasReady = true;
        const auto& ids = area.variants[static_cast<size_t>(area.shown)].state.bakedLightIds;
        bakeAreaLights.insert(ids.begin(), ids.end());
    }
    refreshBakedDetailLoaded();
    ++bakedGI.reflectionRevision;   // baked reflection cubes may now come from another grid
}

void Renderer::showBakeAreaVariant(BakeArea& area, int variant) {
    if (area.shown == variant) return;
    const int previous = area.shown;
    area.shown = variant;
    if (previous >= 0 && !area.keepVariantsLoaded) {
        releaseBakedState(area.variants[static_cast<size_t>(previous)].state);
    }
    refreshBakeAreaState();
}

// Rebuilds the area list and object ownership from the scene. Grids of variants that still exist
// are kept.
void Renderer::scanBakeAreas(const std::vector<SceneObject>& sceneObjects) {
    std::vector<BakeArea> next;
    for (const SceneObject& obj : sceneObjects) {
        if (!obj.hasBakeConfig || !obj.bakeConfig.enabled || !IsObjectEnabledInHierarchy(obj)) continue;
        BakeArea area;
        area.configId = obj.id;
        area.keepVariantsLoaded = obj.bakeConfig.keepVariantsLoaded;
        for (const BakeConfigVariant& v : obj.bakeConfig.variants) {
            BakeAreaVariant variant;
            variant.path = v.bakePath;
            variant.conditionObjectId = v.conditionObjectId;
            area.variants.push_back(std::move(variant));
        }
        next.push_back(std::move(area));
    }
    bool changed = next.size() != bakeAreas.size();
    for (BakeArea& area : next) {
        BakeArea* old = nullptr;
        for (BakeArea& candidate : bakeAreas) if (candidate.configId == area.configId) old = &candidate;
        if (!old) { changed = true; continue; }
        const std::string shownPath =
            old->shown >= 0 ? old->variants[static_cast<size_t>(old->shown)].path : std::string();
        for (size_t i = 0; i < area.variants.size(); ++i) {
            BakeAreaVariant& variant = area.variants[i];
            if (variant.path.empty()) continue;
            for (BakeAreaVariant& existing : old->variants) {
                if (existing.path != variant.path) continue;
                variant.state = existing.state;
                existing.state = BakedGIState{};    // moved: its texture belongs to `variant` now
                if (variant.state.valid && variant.path == shownPath) area.shown = static_cast<int>(i);
                break;
            }
        }
        if ((old->shown >= 0) != (area.shown >= 0)) changed = true;
    }
    for (BakeArea& area : bakeAreas) {
        for (BakeAreaVariant& variant : area.variants) releaseBakedState(variant.state);
    }
    bakeAreas = std::move(next);

    bakeAreaOwner.clear();
    if (!bakeAreas.empty()) {
        std::unordered_map<int, int> parentOf;
        parentOf.reserve(sceneObjects.size());
        for (const SceneObject& obj : sceneObjects) parentOf.emplace(obj.id, obj.parentId);
        std::unordered_set<int> configs;
        for (const BakeArea& area : bakeAreas) configs.insert(area.configId);
        for (const SceneObject& obj : sceneObjects) {
            int id = obj.id;
            for (int depth = 0; id >= 0 && depth < 256; ++depth) {
                if (configs.count(id)) { bakeAreaOwner.emplace(obj.id, id); break; }
                const auto parent = parentOf.find(id);
                if (parent == parentOf.end() || parent->second == id) break;
                id = parent->second;
            }
        }
    }
    if (changed) refreshBakeAreaState();
}

void Renderer::stepBakeAreaLoad(bool finishNow) {
    if (!bakeAreaLoad) return;
    BakeAreaLoad& load = *bakeAreaLoad;
    BakeArea* area = nullptr;
    BakeAreaVariant* variant = nullptr;
    for (BakeArea& a : bakeAreas) {
        if (a.configId != load.configId) continue;
        for (BakeAreaVariant& v : a.variants) {
            if (v.path != load.path || (variant && !variant->state.valid)) continue;
            area = &a;
            variant = &v;
        }
    }
    if (!load.data) {
        if (!finishNow && load.read.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
        load.data = load.read.get();
        const bool ok = load.data && variant && !variant->state.valid && beginBakedGrid(load.state, *load.data);
        if (!ok) {
            // Mark every unbaked variant that shares this file, not just the one found
            // above: startNext may have started the read for a later duplicate, and if
            // that one is never marked the scene-load loop restarts the read forever.
            bool marked = false;
            for (BakeArea& a : bakeAreas) {
                if (a.configId != load.configId) continue;
                for (BakeAreaVariant& v : a.variants) {
                    if (v.path != load.path || v.state.valid) continue;
                    v.state.failedPath = load.path;
                    marked = true;
                }
            }
            if (marked) std::cerr << "[BakedGI] could not load area bake " << load.path << "\n";
            releaseBakedState(load.state);
            bakeAreaLoad.reset();
            return;
        }
        if (!finishNow) return;     // the allocation was this frame's work
    }
    if (!variant || variant->state.valid) {   // the area went away, or was baked meanwhile
        releaseBakedState(load.state);
        bakeAreaLoad.reset();
        return;
    }
    load.nextSlice = uploadBakedSlices(load.state, *load.data, load.nextSlice,
                                       finishNow ? SIZE_MAX : kBakeUploadBytesPerFrame);
    if (load.nextSlice < bakedSliceCount(load.state)) return;
    load.state.valid = true;
    load.state.loadedPath = load.path;
    std::cerr << "[BakedGI] loaded area bake " << load.path << " (" << load.state.dims.x << "x"
              << load.state.dims.y << "x" << load.state.dims.z << " probes, "
              << load.state.gpuBytes / (1024 * 1024) << " MB)\n";
    variant->state = load.state;
    const int index = static_cast<int>(variant - area->variants.data());
    bakeAreaLoad.reset();
    if (area->wanted == index) showBakeAreaVariant(*area, index);
}

void Renderer::updateBakeAreas(const std::vector<SceneObject>& sceneObjects) {
    if (!BakedGIUnitAvailable()) return;
    bool sceneLoad = false;
    if (--bakeAreaScanCountdown <= 0 || bakeAreaScanSize != sceneObjects.size()) {
        bakeAreaScanCountdown = kBakeAreaScanFrames;
        bakeAreaScanSize = sceneObjects.size();
        std::unordered_set<int> before;
        for (const BakeArea& area : bakeAreas) before.insert(area.configId);
        scanBakeAreas(sceneObjects);
        // Areas where there were none: a scene was just opened. Load what it shows right away,
        // like the scene bake, instead of popping in.
        sceneLoad = !bakeAreas.empty();
        for (const BakeArea& area : bakeAreas) if (before.count(area.configId)) sceneLoad = false;
    }
    if (bakeAreas.empty()) {
        if (bakeAreaLoad) stepBakeAreaLoad(false);
        return;
    }
    if (!skybox || !skybox->getSettings().giBakedEnabled) return;

    // Which variant is wanted: the first whose condition object is enabled, else the first
    // without one. If neither exists the current one stays.
    const auto conditionHolds = [&](BakeAreaVariant& v) {
        if (v.conditionIndex >= sceneObjects.size() ||
            sceneObjects[v.conditionIndex].id != v.conditionObjectId) {
            v.conditionIndex = 0;
            while (v.conditionIndex < sceneObjects.size() &&
                   sceneObjects[v.conditionIndex].id != v.conditionObjectId) ++v.conditionIndex;
            if (v.conditionIndex == sceneObjects.size()) return false;
        }
        return IsObjectEnabledInHierarchy(sceneObjects[v.conditionIndex]);
    };
    for (BakeArea& area : bakeAreas) {
        int wanted = -1, fallback = -1;
        for (size_t i = 0; i < area.variants.size(); ++i) {
            const int condition = area.variants[i].conditionObjectId;
            if (condition < 0) { if (fallback < 0) fallback = static_cast<int>(i); }
            else if (wanted < 0 && conditionHolds(area.variants[i])) wanted = static_cast<int>(i);
        }
        if (wanted < 0) wanted = fallback;
        if (wanted < 0) wanted = area.shown >= 0 ? area.shown : (area.variants.empty() ? -1 : 0);
        area.wanted = wanted;
        if (wanted < 0) continue;
        const BakeAreaVariant& v = area.variants[static_cast<size_t>(wanted)];
        if (v.state.valid) showBakeAreaVariant(area, wanted);
        else if (v.path.empty() || v.state.failedPath == v.path) showBakeAreaVariant(area, -1);
    }

    const auto startNext = [&](bool wantedOnly) {
        for (int pass = 0; pass < (wantedOnly ? 1 : 2); ++pass) {
            for (BakeArea& area : bakeAreas) {
                if (pass == 1 && !area.keepVariantsLoaded) continue;
                for (size_t i = 0; i < area.variants.size(); ++i) {
                    if (pass == 0 && static_cast<int>(i) != area.wanted) continue;
                    BakeAreaVariant& v = area.variants[i];
                    if (v.path.empty() || v.state.valid || v.state.failedPath == v.path) continue;
                    bakeAreaLoad = std::make_shared<BakeAreaLoad>();
                    bakeAreaLoad->configId = area.configId;
                    bakeAreaLoad->path = v.path;
                    if (auto preloaded = TakePreloadedGIBake(v.path)) {
                        std::promise<std::shared_ptr<GIBakeData>> ready;
                        ready.set_value(std::move(preloaded));
                        bakeAreaLoad->read = ready.get_future();
                        return true;
                    }
                    bakeAreaLoad->read = std::async(std::launch::async, [path = v.path]() {
                        auto data = std::make_shared<GIBakeData>();
                        std::string error;
                        if (!LoadGIBake(path, *data, &error)) {
                            std::cerr << "[BakedGI] " << path << ": " << error << "\n";
                            data.reset();
                        }
                        return data;
                    });
                    return true;
                }
            }
        }
        return false;
    };
    if (sceneLoad) {
        if (bakeAreaLoad) stepBakeAreaLoad(true);
        while (startNext(true)) stepBakeAreaLoad(true);
        return;
    }
    if (bakeAreaLoad) stepBakeAreaLoad(false);
    else startNext(false);
}

std::unordered_set<int> Renderer::bakeAreaMembers(const std::vector<SceneObject>& sceneObjects, int configId) {
    scanBakeAreas(sceneObjects);
    std::unordered_set<int> members;
    for (const auto& [id, owner] : bakeAreaOwner) if (owner == configId) members.insert(id);
    return members;
}

bool Renderer::installBakeArea(int configId, int variant, const GIBakeData& data, const std::string& path) {
    for (BakeArea& area : bakeAreas) {
        if (area.configId != configId || variant < 0 || variant >= static_cast<int>(area.variants.size())) continue;
        BakeAreaVariant& v = area.variants[static_cast<size_t>(variant)];
        releaseBakedState(v.state);
        v.state.failedPath.clear();
        if (area.shown == variant) area.shown = -1;
        v.path = path;
        if (!beginBakedGrid(v.state, data)) {
            releaseBakedState(v.state);
            refreshBakeAreaState();
            return false;
        }
        uploadBakedSlices(v.state, data, 0, SIZE_MAX);
        v.state.valid = true;
        v.state.loadedPath = path;
        showBakeAreaVariant(area, variant);
        return true;
    }
    return false;
}

Renderer::BakeAreaInfo Renderer::bakeAreaInfo(int configId, int variant) const {
    BakeAreaInfo info;
    for (const BakeArea& area : bakeAreas) {
        if (area.configId != configId || variant < 0 || variant >= static_cast<int>(area.variants.size())) continue;
        const BakedGIState& s = area.variants[static_cast<size_t>(variant)].state;
        info.valid = s.valid;
        info.shown = area.shown == variant;
        info.failed = !s.failedPath.empty();
        info.dims = s.dims;
        info.spacing = s.spacing;
        info.gpuBytes = s.gpuBytes;
        info.inputHash = s.inputHash;
    }
    return info;
}

void Renderer::releaseBakedGI() {
    deleteBakedTextures(bakedGI);
    bakedGI.valid = false;
    bakedGI.hasDirect = false;
    bakedGI.dims = glm::ivec3(0);
    bakedGI.gpuBytes = 0;
    bakedGI.inputHash = 0;
    bakedGI.loadedPath.clear();
    bakedGI.installedFromMemory = false;
    if (!bakedGI.reflections.empty()) {
        bakedGI.reflections.clear();
        bakedGI.reflections.shrink_to_fit();
        ++bakedGI.reflectionRevision;
    }
    refreshBakedDetailLoaded();
}

void Renderer::ensureBakedGI(const SkyboxSettings& settings) {
    const std::string& path = settings.giBakePath;
    if (path.empty()) {
        // "Clear Bake" (or a scene without one): drop whatever was loaded.
        if (bakedGI.valid || bakedGI.gridTex) releaseBakedGI();
        bakedGI.failedPath.clear();
        return;
    }
    // Disabled: keep the texture so toggling the checkbox is instant.
    if (!settings.giBakedEnabled) return;
    if (bakedGI.valid && bakedGI.loadedPath == path) return;
    if (bakedGI.failedPath == path) return;

    std::shared_ptr<GIBakeData> loaded = TakePreloadedGIBake(path);
    std::string error;
    if (!loaded) loaded = std::make_shared<GIBakeData>();
    GIBakeData& data = *loaded;
    if (data.grid.empty() && !LoadGIBake(path, data, &error)) {
        std::cerr << "[BakedGI] could not load " << path << ": " << error << "\n";
        releaseBakedGI();
        bakedGI.failedPath = path;
        bakedGIError = error;
        return;
    }
    if (!uploadBakedGI(data)) {
        std::cerr << "[BakedGI] could not upload " << path << "\n";
        releaseBakedGI();
        bakedGI.failedPath = path;
        bakedGIError = BakedGIUnitAvailable() ? "upload failed" : "needs more than 16 texture units";
        return;
    }
    bakedGI.loadedPath = path;
    bakedGI.failedPath.clear();
    bakedGIError.clear();
    std::cerr << "[BakedGI] loaded " << path << " (" << bakedGI.dims.x << "x" << bakedGI.dims.y << "x"
              << bakedGI.dims.z << " probes, " << bakedGI.reflections.size() << " reflections, "
              << bakedGI.gpuBytes / (1024 * 1024) << " MB)\n";
}

bool Renderer::installBakedGI(const GIBakeData& data, const std::string& path) {
    if (!uploadBakedGI(data)) {
        releaseBakedGI();
        bakedGIError = "upload failed";
        return false;
    }
    bakedGI.loadedPath = path;
    bakedGI.installedFromMemory = true;
    bakedGI.failedPath.clear();
    bakedGIError.clear();
    return true;
}

const GIBakeReflection* Renderer::findBakedReflection(int objectId, int resolution) const {
    if (bakeCaptureMembers && bakeCaptureMembers->count(objectId)) return nullptr;
    for (const BakeArea& area : bakeAreas) {
        if (area.shown < 0) continue;
        for (const GIBakeReflection& r : area.variants[static_cast<size_t>(area.shown)].state.reflections) {
            if (r.objectId == objectId && r.resolution == resolution) return &r;
        }
    }
    if (!bakedGI.valid) return nullptr;
    for (const GIBakeReflection& r : bakedGI.reflections) {
        if (r.objectId == objectId && r.resolution == resolution) return &r;
    }
    return nullptr;
}

Renderer::BakedGIInfo Renderer::bakedGIInfo() const {
    BakedGIInfo info;
    info.valid = bakedGI.valid;
    info.dims = bakedGI.dims;
    info.spacing = bakedGI.spacing;
    info.hasDirect = bakedGI.hasDirect;
    info.gpuBytes = bakedGI.gpuBytes;
    info.reflections = bakedGI.reflections.size();
    info.inputHash = bakedGI.inputHash;
    info.error = bakedGIError;
    return info;
}

bool Renderer::uploadBakedReflection(ReflectionCastTarget& target, const GIBakeReflection& baked) {
    if (baked.resolution < 1 || baked.mipCount < 1) return false;
    size_t needed = 0;
    for (int m = 0; m < baked.mipCount; ++m) {
        const size_t r = static_cast<size_t>(std::max(1, baked.resolution >> m));
        needed += r * r * 3 * 6;
    }
    if (baked.texels.size() != needed) return false;

    // A baked probe only needs the cube; a later live capture recreates the FBO and depth.
    releaseReflectionCastTarget(target);
    target.resolution = baked.resolution;
    glGenTextures(1, &target.cube);

    GLint prevUnpackBuffer = 0;
    GLint prevAlignment = 4;
    glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &prevUnpackBuffer);
    glGetIntegerv(GL_UNPACK_ALIGNMENT, &prevAlignment);
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 2);   // RGB16F rows are 6 bytes per texel

    glBindTexture(GL_TEXTURE_CUBE_MAP, target.cube);
    const uint16_t* src = baked.texels.data();
    for (int m = 0; m < baked.mipCount; ++m) {
        const int r = std::max(1, baked.resolution >> m);
        for (int face = 0; face < 6; ++face) {
            glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + face, m, GL_RGB16F, r, r, 0, GL_RGB, GL_HALF_FLOAT, src);
            src += static_cast<size_t>(r) * r * 3;
        }
    }
    // The stored chain may stop short of 1x1; MAX_LEVEL keeps the texture complete. Explicit
    // mips also give GLES (which cannot generate RGB16F mips) roughness-blurred reflections.
    glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_BASE_LEVEL, 0);
    glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAX_LEVEL, baked.mipCount - 1);
    glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER,
                    baked.mipCount > 1 ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR);
    glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_R, GL_CLAMP_TO_EDGE);
    glBindTexture(GL_TEXTURE_CUBE_MAP, 0);

    glPixelStorei(GL_UNPACK_ALIGNMENT, prevAlignment);
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, static_cast<GLuint>(prevUnpackBuffer));
    target.maxLod = static_cast<float>(baked.mipCount - 1);
    target.hasCapture = true;
    return true;
}
