#include "MaterialMerge.h"

#include "RenderableList.h"
#include "RigSetupTransfer.h"

#include <algorithm>
#include <map>

namespace MaterialMerge {
namespace {

bool Near(const glm::vec3& a, const glm::vec3& b) {
    return glm::all(glm::lessThanEqual(glm::abs(a - b), glm::vec3(1e-4f)));
}

// A possible part with its transform next to it: a forest compares thousands of these with each
// other, and going through the objects themselves for that is a cache miss each time.
struct Candidate {
    glm::vec3 position, rotation, scale;
    const SceneObject* object;
};

bool SamePlace(const Candidate& a, const Candidate& b) {
    return Near(a.position, b.position) && Near(a.rotation, b.rotation) && Near(a.scale, b.scale);
}

// Components other than the renderer, its skeleton and a 3D collider.
bool HasOtherComponents(const SceneObject& o) {
    return !o.scripts.empty() || o.hasLight || o.hasLight2D || o.hasReflectionCast || o.hasCamera || o.hasPostFX ||
           o.hasUI || o.hasShadowCaster2D || o.hasNetworkIdentity || o.hasNetworkManager || o.hasRigidbody ||
           o.hasRigidbody2D || o.hasCollider2D || o.hasParallaxLayer2D || o.hasCameraFollow2D ||
           o.hasPlayerController || o.hasAudioSource || o.hasAudioFX || o.hasVideoPlayer || o.hasParticleSystem2D ||
           o.hasReverbZone || o.hasInstancer || o.hasTerrain || o.hasWorld || o.hasXROrigin || o.hasXRCamera ||
           o.hasXRController || o.hasXRActionBasedController || o.hasXRRayInteractor || o.hasXRDirectInteractor ||
           o.hasXRGrabInteractable || o.hasGroundBakedType || o.hasObsticleObject || o.hasAIAgent ||
           o.hasOffMeshLink || o.hasAnimation || o.hasRig25DRoot || o.hasRig25DNode || o.hasMapRoot ||
           o.hasMapSector || o.hasMapTransition || o.hasMapPortal || o.hasMapMesh || o.hasAssemblage ||
           o.hasAssemblageLayer || o.hasBakeConfig;
}

bool IsMeshCollider(const SceneObject& o) {
    return o.collider.type == ColliderType::Mesh || o.collider.type == ColliderType::ConvexMesh;
}

bool SameColliderSettings(const ColliderComponent& a, const ColliderComponent& b) {
    return a.enabled == b.enabled && a.type == b.type && a.convex == b.convex && a.isTrigger == b.isTrigger &&
           a.offset == b.offset && a.staticFriction == b.staticFriction &&
           a.dynamicFriction == b.dynamicFriction && a.restitution == b.restitution;
}

bool IsUntagged(const std::string& tag) { return tag.empty() || tag == "Untagged"; }

// Fills in the group, or says why these parts have to stay apart.
std::string Decide(const std::vector<const SceneObject*>& parts, Group& group) {
    const SceneObject& first = *parts.front();
    if (parts.size() > static_cast<size_t>(kMaxMaterialSlots)) return "too many parts";
    const SceneObject* owner = nullptr;
    const SceneObject* firstSkinned = nullptr;   // compare rigs against this, not parts.front()
    std::vector<size_t> solid;
    for (size_t i = 0; i < parts.size(); ++i) {
        const SceneObject& part = *parts[i];
        if (i > 0 && part.meshSourceIndex == parts[i - 1]->meshSourceIndex) return "the same part is there twice";
        if (part.enabled != first.enabled) return "only some parts are enabled";
        if (part.layer != first.layer) return "the parts are on different layers";
        if (part.faceCamera != first.faceCamera) return "only some parts face the camera";
        if (part.hasSkeletalAnimation) {
            if (!firstSkinned) firstSkinned = &part;
            else if (part.skeletal.skeletonRootId != firstSkinned->skeletal.skeletonRootId ||
                     part.skeletal.enabled != firstSkinned->skeletal.enabled) return "the parts use different skeletons";
        }
        if (HasOtherComponents(part)) {
            if (owner) return "more than one part has its own components or scripts";
            owner = &part;
        }
        if (part.hasCollider) solid.push_back(i);
    }

    group.colliderSlot = -1;
    if (solid.size() == 1) {
        const SceneObject& part = *parts[solid.front()];
        if (owner && owner != &part) return "the collider and the scripts are on different parts";
        owner = &part;
        if (IsMeshCollider(part)) group.colliderSlot = static_cast<int>(solid.front());
    } else if (!solid.empty()) {
        if (solid.size() != parts.size()) return "some parts are solid and some are not";
        for (const SceneObject* part : parts) {
            if (part->collider.type != ColliderType::Mesh || part->collider.convex) {
                return "each part has its own convex, box, sphere or capsule collider";
            }
            if (!SameColliderSettings(part->collider, first.collider)) return "the colliders have different settings";
        }
    }

    group.meshPath = first.meshPath;
    group.keptId = owner ? owner->id : first.id;
    for (const SceneObject* part : parts) {
        group.partIds.push_back(part->id);
        group.ownTags = group.ownTags || part->tag != first.tag;
        group.turnsInvariable = group.turnsInvariable || part->IsInvariable != first.IsInvariable;
    }
    return {};
}

void CopyMaterial(SceneObject& to, const SceneObject& from) {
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

} // namespace

Plan Scan(const std::vector<SceneObject>& objects, const std::unordered_set<int>* scope) {
    // Parts of one import sit under the same parent; a bucket is a parent and a model file.
    std::map<std::pair<int, std::string>, std::vector<Candidate>> buckets;
    for (const SceneObject& obj : objects) {
        if (!obj.hasRenderer || obj.renderType != RenderType::Model || obj.meshPath.empty() ||
            obj.meshSourceIndex < 0 || !obj.meshParts.empty()) continue;
        if (scope && scope->count(obj.id) == 0) continue;
        buckets[{obj.parentId, obj.meshPath}].push_back(
            {obj.localPosition, obj.localRotation, obj.localScale, &obj});
    }

    Plan plan;
    for (auto& bucket : buckets) {
        std::vector<Candidate>& candidates = bucket.second;
        for (size_t i = 0; i < candidates.size(); ++i) {
            if (!candidates[i].object) continue;
            std::vector<const SceneObject*> parts;
            for (size_t j = i; j < candidates.size(); ++j) {
                if (!candidates[j].object || !SamePlace(candidates[j], candidates[i])) continue;
                parts.push_back(candidates[j].object);
                if (j > i) candidates[j].object = nullptr;
            }
            if (parts.size() < 2) continue;
            const SceneObject& first = *parts.front();
            std::stable_sort(parts.begin(), parts.end(), [](const SceneObject* a, const SceneObject* b) {
                return a->meshSourceIndex < b->meshSourceIndex;
            });
            Group group;
            const std::string reason = Decide(parts, group);
            if (reason.empty()) plan.groups.push_back(std::move(group));
            else plan.skipped.push_back({first.meshPath, first.name, first.id, reason});
        }
    }
    return plan;
}

void Apply(std::vector<SceneObject>& objects, const std::vector<Group>& groups,
           const std::function<std::string(const SceneObject&)>& slotMaterial,
           std::unordered_map<int, int>& idMap) {
    std::unordered_map<int, size_t> indexById;
    indexById.reserve(objects.size());
    for (size_t i = 0; i < objects.size(); ++i) indexById[objects[i].id] = i;
    std::unordered_map<int, std::vector<int>> childrenOf;
    for (const SceneObject& obj : objects) {
        if (obj.parentId >= 0) childrenOf[obj.parentId].push_back(obj.id);
    }

    idMap.clear();
    for (const Group& group : groups) {
        std::vector<const SceneObject*> parts;
        for (int id : group.partIds) {
            const auto found = indexById.find(id);
            if (found != indexById.end()) parts.push_back(&objects[found->second]);
        }
        const auto keptIt = indexById.find(group.keptId);
        if (parts.size() != group.partIds.size() || parts.size() < 2 || keptIt == indexById.end()) continue;

        SceneObject merged = objects[keptIt->second];
        CopyMaterial(merged, *parts.front());
        merged.meshParts.clear();
        merged.materialTags.assign(parts.size(), std::string());
        merged.additionalMaterialPaths.clear();
        merged.meshSourceIndex = parts.front()->meshSourceIndex;
        merged.meshId = -1;
        for (size_t slot = 0; slot < parts.size(); ++slot) {
            const SceneObject& part = *parts[slot];
            merged.meshParts.push_back(part.meshSourceIndex);
            if (slot > 0) merged.additionalMaterialPaths.push_back(slotMaterial(part));
            // A part nothing can touch only keeps a tag somebody gave it.
            if (part.tag != merged.tag && (part.hasCollider || !IsUntagged(part.tag))) {
                merged.materialTags[slot] = part.tag.empty() ? "Untagged" : part.tag;
            }
            merged.IsInvariable = merged.IsInvariable || part.IsInvariable;
            if (part.hasSkeletalAnimation && !merged.hasSkeletalAnimation) {
                merged.hasSkeletalAnimation = true;
                merged.skeletal = part.skeletal;
            }
            merged.skeletal.alwaysRender = merged.skeletal.alwaysRender || part.skeletal.alwaysRender;
            merged.skeletal.maxBones = std::max(merged.skeletal.maxBones, part.skeletal.maxBones);
            for (const BlendShapeWeight& shape : part.blendShapes) {
                AssignBlendShapeWeight(merged.blendShapes, shape.name, shape.weight);
            }
            if (part.id == merged.id) continue;
            idMap[part.id] = merged.id;
            for (int childId : childrenOf[part.id]) {
                if (std::find(merged.childIds.begin(), merged.childIds.end(), childId) == merged.childIds.end()) {
                    merged.childIds.push_back(childId);
                }
            }
        }
        while (!merged.materialTags.empty() && merged.materialTags.back().empty()) merged.materialTags.pop_back();
        if (merged.hasCollider) merged.collider.materialSlot = group.colliderSlot;
        objects[keptIt->second] = std::move(merged);
    }
    if (idMap.empty()) return;

    objects.erase(std::remove_if(objects.begin(), objects.end(),
                                 [&](const SceneObject& obj) { return idMap.count(obj.id) > 0; }),
                  objects.end());

    const auto remap = [&](int& id) {
        const auto found = idMap.find(id);
        if (found != idMap.end()) id = found->second;
    };
    for (SceneObject& obj : objects) {
        remap(obj.parentId);
        obj.childIds.erase(std::remove_if(obj.childIds.begin(), obj.childIds.end(),
                                          [&](int id) { return idMap.count(id) > 0; }),
                           obj.childIds.end());
        remap(obj.ui.linkedObjectId);
        remap(obj.videoPlayer.outputAudioSourceObjectId);
        remap(obj.cameraFollow2D.targetId);
        remap(obj.aiAgent.targetId);
        remap(obj.xrGrabInteractable.attachTransformId);
        for (InstancerPrototype& prototype : obj.instancer.prototypes) {
            remap(prototype.sourceObjectId);
            remap(prototype.lodSourceObjectId);
        }
        for (BakeConfigVariant& variant : obj.bakeConfig.variants) remap(variant.conditionObjectId);
        remap(obj.skeletal.skeletonRootId);
        for (int& id : obj.skeletal.boneNodeIds) remap(id);
        for (int& id : obj.skeletal.armatureNodeIds) remap(id);
    }
    RigSetupTransfer::RemapRefsOutside(objects, -1, idMap);
}

} // namespace MaterialMerge
