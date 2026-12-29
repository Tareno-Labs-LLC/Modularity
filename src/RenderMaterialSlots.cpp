// Drawing a model with several material slots: one render-only stand-in object per slot, kept
// between frames and refreshed from the real object once per view (Renderer::renderables).
#include "ModelLoader.h"
#include "Rendering.h"

#include <algorithm>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

struct Renderer::MaterialSlotState {
    // One .mat file worn by a slot after the first (slot 0 wears the object's own material).
    struct Material {
        SceneObject look{"", ObjectType::Empty, -1};
        uint64_t version = 0;
        uint64_t retryFrame = 0;     // unreadable file: look again at this frame. 0 = loaded
    };
    struct Entry {
        const Material* material = nullptr;
        std::string materialPath;
        uint64_t materialVersion = 0;
    };
    struct Set {
        std::vector<Entry> entries;
        std::vector<SceneObject> objects;
        const SceneObject* source = nullptr;
        size_t sourceCount = 0;
        uint64_t epoch = 0;
        uint64_t lastUse = 0;
    };

    std::unordered_map<const void*, std::unique_ptr<Set>> sets;   // by scene object list
    std::unordered_map<std::string, Material> materials;
    std::vector<std::pair<uint32_t, int>> wanted;
    uint64_t versions = 0;
    uint64_t epoch = 1;
};

namespace {

void CopyLook(SceneObject& to, const SceneObject& from) {
    to.material = from.material;
    to.materialPath = from.materialPath;
    to.albedoTexturePath = from.albedoTexturePath;
    to.overlayTexturePath = from.overlayTexturePath;
    to.normalMapPath = from.normalMapPath;
    to.metallicRoughnessMapPath = from.metallicRoughnessMapPath;
    to.metallicMapPath = from.metallicMapPath;
    to.roughnessMapPath = from.roughnessMapPath;
    to.opacityMapPath = from.opacityMapPath;
    to.emissiveMapPath = from.emissiveMapPath;
    to.occlusionMapPath = from.occlusionMapPath;
    to.heightMapPath = from.heightMapPath;
    to.shaderPackPath = from.shaderPackPath;
    to.vertexShaderPath = from.vertexShaderPath;
    to.fragmentShaderPath = from.fragmentShaderPath;
    to.useOverlay = from.useOverlay;
}

// Everything but the material and the mesh.
void CopyState(SceneObject& to, const SceneObject& from, const OBJLoader::LoadedMesh& mesh, size_t slot) {
    to.enabled = from.enabled;
    to.hierarchyEnabled = from.hierarchyEnabled;
    to.editorSectorHidden = from.editorSectorHidden;
    to.IsInvariable = from.IsInvariable;
    to.layer = from.layer;
    to.hasRenderer = from.hasRenderer;
    to.renderType = from.renderType;
    to.faceCamera = from.faceCamera;
    to.position = from.position;
    to.rotation = from.rotation;
    to.scale = from.scale;
    to.spawnFx = from.spawnFx;
    if (to.blendShapes != from.blendShapes) to.blendShapes = from.blendShapes;
    // The components that keep an object out of static merging are not copied, only their effect.
    to.hierarchyMovingAncestor =
        from.hierarchyMovingAncestor || from.hasUI || from.hasLight || from.hasCamera || from.hasPostFX ||
        from.hasRigidbody || from.hasRigidbody2D || from.hasPlayerController || from.hasVideoPlayer ||
        from.hasAnimation || from.hasSkeletalAnimation || !from.scripts.empty();
    to.runtimeHasAlbedoTextureOverride = slot == 0 && from.runtimeHasAlbedoTextureOverride;
    to.runtimeAlbedoTextureOverrideId = slot == 0 ? from.runtimeAlbedoTextureOverrideId : 0;
    to.runtimeAlbedoTextureFlipX = from.runtimeAlbedoTextureFlipX;
    to.runtimeAlbedoTextureFlipY = from.runtimeAlbedoTextureFlipY;

    // Each part has its own bone order; the object's matrices are in the whole mesh's.
    const std::vector<int>* bones = slot < mesh.partBones.size() ? &mesh.partBones[slot] : nullptr;
    to.hasSkeletalAnimation = from.hasSkeletalAnimation && bones && !bones->empty();
    if (!to.hasSkeletalAnimation) return;
    const SkeletalAnimationComponent& source = from.skeletal;
    SkeletalAnimationComponent& skeletal = to.skeletal;
    skeletal.enabled = source.enabled;
    skeletal.useGpuSkinning = source.useGpuSkinning;
    skeletal.allowCpuFallback = source.allowCpuFallback;
    skeletal.maxBones = source.maxBones;
    skeletal.alwaysRender = source.alwaysRender;
    skeletal.poseBoundsValid = source.poseBoundsValid;
    skeletal.poseBoundsMin = source.poseBoundsMin;
    skeletal.poseBoundsMax = source.poseBoundsMax;
    skeletal.finalMatrices.resize(source.finalMatrices.empty() ? 0 : bones->size());
    for (size_t bone = 0; bone < skeletal.finalMatrices.size(); ++bone) {
        const int index = (*bones)[bone];
        skeletal.finalMatrices[bone] = index >= 0 && static_cast<size_t>(index) < source.finalMatrices.size()
            ? source.finalMatrices[static_cast<size_t>(index)] : glm::mat4(1.0f);
    }
}

} // namespace

RenderableList Renderer::renderables(const std::vector<SceneObject>& objects, bool refresh) const {
    constexpr size_t kPreviewSizedList = 64;   // temporaries, possibly rebuilt at the same address
    const RenderableList plain(objects.data(), objects.size(), nullptr, 0);

    MaterialSlotState* state = materialSlotState.get();
    MaterialSlotState::Set* set = nullptr;
    if (state) {
        const auto found = state->sets.find(&objects);
        if (found != state->sets.end()) set = found->second.get();
    }
    if (set && !refresh && set->epoch == state->epoch && set->lastUse == frameSerial &&
        set->source == objects.data() && set->sourceCount == objects.size() && objects.size() >= kPreviewSizedList) {
        return RenderableList(objects.data(), objects.size(), set->objects.data(), set->objects.size());
    }

    ModelLoader& loader = getModelLoader();
    static thread_local std::vector<std::pair<uint32_t, int>> none;
    std::vector<std::pair<uint32_t, int>>& wanted = state ? state->wanted : none;
    wanted.clear();
    for (size_t i = 0; i < objects.size(); ++i) {
        const SceneObject& obj = objects[i];
        if (!IsMultiMaterialModel(obj) || !HasRendererComponent(obj)) continue;
        const OBJLoader::LoadedMesh* mesh = loader.getMeshInfo(obj.meshId);
        if (!mesh) continue;
        const size_t slots = std::min<size_t>(mesh->partMeshIds.size(), kMaxMaterialSlots);
        for (size_t slot = 0; slot < slots; ++slot) {
            if (mesh->partMeshIds[slot] >= 0) wanted.emplace_back(static_cast<uint32_t>(i), static_cast<int>(slot));
        }
    }
    if (wanted.empty()) {
        if (set) state->sets.erase(&objects);
        return plain;
    }
    if (!state) {
        materialSlotState = std::make_shared<MaterialSlotState>();
        state = materialSlotState.get();
        state->wanted.swap(wanted);
    }
    if (!set) {
        std::unique_ptr<MaterialSlotState::Set>& created = state->sets[&objects];
        created = std::make_unique<MaterialSlotState::Set>();
        set = created.get();
    }
    set->epoch = state->epoch;
    set->lastUse = frameSerial;
    set->source = objects.data();
    set->sourceCount = objects.size();
    // Unchanged count: the array stays where it is, so a view that is drawing right now keeps
    // valid references while a mirror or probe inside it refreshes the same scene.
    if (set->objects.size() != state->wanted.size()) {
        set->objects.resize(state->wanted.size(), SceneObject("", ObjectType::Empty, 0));
        set->entries.resize(state->wanted.size());
    }

    for (size_t i = 0; i < state->wanted.size(); ++i) {
        const SceneObject& owner = objects[state->wanted[i].first];
        const int slot = state->wanted[i].second;
        MaterialSlotState::Entry& entry = set->entries[i];
        SceneObject& obj = set->objects[i];
        const int id = SlotObjectId(owner.id, slot);
        if (obj.id != id) {
            entry = MaterialSlotState::Entry{};
            obj.id = id;
        }
        const OBJLoader::LoadedMesh& mesh = *loader.getMeshInfo(owner.meshId);
        obj.meshId = mesh.partMeshIds[static_cast<size_t>(slot)];
        CopyState(obj, owner, mesh, static_cast<size_t>(slot));

        if (slot == 0) {
            CopyLook(obj, owner);
            continue;
        }
        static const std::string kNoMaterial;
        const std::string& path = static_cast<size_t>(slot) <= owner.additionalMaterialPaths.size()
            ? owner.additionalMaterialPaths[static_cast<size_t>(slot) - 1] : kNoMaterial;
        if (!entry.material || entry.materialPath != path) {
            entry.materialPath = path;
            entry.material = &state->materials[path];
            entry.materialVersion = 0;
        }
        if (entry.material->version == 0 ||
            (entry.material->retryFrame != 0 && frameSerial >= entry.material->retryFrame)) {
            MaterialSlotState::Material& material = state->materials[path];
            const bool loaded = path.empty() || (materialSlotLoader && materialSlotLoader(path, material.look));
            material.look.materialPath = path;
            material.retryFrame = loaded ? 0 : frameSerial + 120;
            if (loaded || material.version == 0) material.version = ++state->versions;
        }
        if (entry.materialVersion != entry.material->version) {
            entry.materialVersion = entry.material->version;
            CopyLook(obj, entry.material->look);
        }
    }
    return RenderableList(objects.data(), objects.size(), set->objects.data(), set->objects.size());
}

void Renderer::beginMaterialSlotView() {
    if (materialSlotState) ++materialSlotState->epoch;
}

void Renderer::collectMaterialSlots() {
    if (!materialSlotState) return;
    ++materialSlotState->epoch;
    for (auto it = materialSlotState->sets.begin(); it != materialSlotState->sets.end();) {
        if (it->second->lastUse + 120 < frameSerial) it = materialSlotState->sets.erase(it);
        else ++it;
    }
}

void Renderer::updateSlotMaterials(const std::function<bool(const std::string&, SceneObject&)>& update) {
    if (!materialSlotState) return;
    for (auto& entry : materialSlotState->materials) {
        if (entry.first.empty() || !update(entry.first, entry.second.look)) continue;
        entry.second.look.materialPath = entry.first;
        entry.second.retryFrame = 0;
        entry.second.version = ++materialSlotState->versions;
    }
}

void Renderer::reloadSlotMaterials() {
    if (!materialSlotState) return;
    for (auto& entry : materialSlotState->materials) entry.second.version = 0;
}
