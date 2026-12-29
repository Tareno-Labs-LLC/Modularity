// Refresh a rigged model's scene hierarchy from its re-exported source file.
//
// Re-exporting a character (bones renamed, weights repainted) leaves the scene holding the
// hierarchy of the *old* export: skinning binds bones by name, finds none of them and the mesh
// detaches from its rig. Re-importing fixes the hierarchy but throws away everything the scene
// layered on top: IK / dynamic-bone scripts, hand targets and poles parented under the model,
// material overrides, "never cull". This carries all of that across.
//
//   Begin   import a fresh instance beside the old one; the inspector shows the bone pairing
//   Finish  move scripts, extras and per-mesh settings onto the fresh instance, repoint refs,
//           put it where the old one was and delete the old one
//   Cancel  delete the fresh instance
#include "Engine.h"
#include "ModelLoader.h"

#include <algorithm>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace {

std::vector<int> CollectSubtree(Engine& engine, int rootId) {
    std::vector<int> ids;
    std::unordered_set<int> seen;
    std::vector<int> stack{rootId};
    while (!stack.empty()) {
        const int id = stack.back();
        stack.pop_back();
        if (!seen.insert(id).second) continue;
        const SceneObject* obj = engine.findObjectById(id);
        if (!obj) continue;
        ids.push_back(id);
        for (auto it = obj->childIds.rbegin(); it != obj->childIds.rend(); ++it) stack.push_back(*it);
    }
    return ids;
}

bool IsModelMesh(const SceneObject& obj, const std::string& modelPath) {
    return obj.hasRenderer && obj.renderType == RenderType::Model && obj.meshPath == modelPath;
}

} // namespace

void Engine::processRigRefreshCommand() {
    RigRefreshCommand cmd = std::move(rigRefreshCommand);
    rigRefreshCommand = RigRefreshCommand{};
    if (cmd.kind == RigRefreshCommand::Kind::None) return;

    if (cmd.kind == RigRefreshCommand::Kind::Begin) {
        if (rigRefreshSession.active) return;
        const SceneObject* mesh = findObjectById(cmd.meshObjectId);
        if (!mesh || !mesh->hasSkeletalAnimation || mesh->meshPath.empty()) return;
        const int oldRootId = mesh->skeletal.skeletonRootId;
        const SceneObject* oldRoot = findObjectById(oldRootId);
        if (!oldRoot) {
            showEditorToast("This mesh has no model root to refresh.", ConsoleMessageType::Warning, 2.5);
            return;
        }
        const std::string modelPath = mesh->meshPath;
        const std::string oldName = oldRoot->name;

        getModelLoader().invalidateSceneCache(modelPath);
        const size_t before = sceneObjects.size();
        // One object per material in the scene (an import from before material slots) stays that way.
        bool separateMaterials = true;
        for (int id : CollectSubtree(*this, oldRootId)) {
            const SceneObject* part = findObjectById(id);
            if (part && IsModelMesh(*part, modelPath) && IsMultiMaterialModel(*part)) separateMaterials = false;
        }
        importModelToScene(modelPath, oldName + " (refreshing)", separateMaterials);
        const int newRootId = selectedObjectId;
        if (sceneObjects.size() <= before || newRootId < 0 || newRootId == oldRootId || !findObjectById(newRootId)) {
            showEditorToast("Could not re-import " + modelPath + ".", ConsoleMessageType::Error, 3.0);
            return;
        }
        rigRefreshSession.active = true;
        rigRefreshSession.oldRootId = oldRootId;
        rigRefreshSession.newRootId = newRootId;
        rigRefreshSession.modelPath = modelPath;
        return;
    }

    if (!rigRefreshSession.active) return;
    const int oldRootId = rigRefreshSession.oldRootId;
    const int newRootId = rigRefreshSession.newRootId;
    const std::string modelPath = rigRefreshSession.modelPath;
    rigRefreshSession = RigRefreshSession{};

    if (cmd.kind == RigRefreshCommand::Kind::Cancel) {
        if (findObjectById(newRootId)) {
            resetSelection(newRootId);
            deleteSelected();
        }
        if (findObjectById(oldRootId)) resetSelection(oldRootId);
        return;
    }

    // Finish.
    if (!findObjectById(oldRootId) || !findObjectById(newRootId)) {
        showEditorToast("The old or new model instance no longer exists.", ConsoleMessageType::Error, 3.0);
        return;
    }
    recordState("Refresh Rig From Model");

    const std::vector<int> oldIds = CollectSubtree(*this, oldRootId);
    const std::vector<int> newIds = CollectSubtree(*this, newRootId);

    // 1. Extras: children of the old root that are not part of the model (hand poles, targets).
    //    They move under the new root first, so refs to them are no longer "inside the old rig".
    {
        SceneObject* oldRoot = findObjectById(oldRootId);
        SceneObject* newRoot = findObjectById(newRootId);
        std::unordered_set<std::string> modelChildNames;
        for (int childId : newRoot->childIds) {
            if (const SceneObject* c = findObjectById(childId)) {
                modelChildNames.insert(std::string(StripDuplicateNameSuffixes(c->name)));
            }
        }
        std::vector<int> keep;
        std::vector<int> moved;
        for (int childId : oldRoot->childIds) {
            const SceneObject* child = findObjectById(childId);
            if (!child) continue;
            bool modelOwned = modelChildNames.count(std::string(StripDuplicateNameSuffixes(child->name))) > 0;
            if (!modelOwned) {
                for (int id : CollectSubtree(*this, childId)) {
                    const SceneObject* d = findObjectById(id);
                    if (d && IsModelMesh(*d, modelPath)) { modelOwned = true; break; }
                }
            }
            (modelOwned ? keep : moved).push_back(childId);
        }
        oldRoot->childIds = keep;
        for (int childId : moved) {
            if (SceneObject* extra = findObjectById(childId)) {
                extra->parentId = newRootId;
                newRoot->childIds.push_back(childId);
            }
        }
    }

    // 2. Scripts (IK, dynamic bones, ...) onto the paired bones.
    const RigSetupTransfer::Report report =
        RigSetupTransfer::Apply(sceneObjects, oldRootId, newRootId, cmd.pairs, cmd.options);
    for (const std::string& note : report.notes) logToConsole("[Rig Refresh] " + note);

    // 3. Per-mesh settings: material overrides, never-cull, skinning flags. The fresh instance
    //    keeps its own transforms, ids and bone binding.
    std::unordered_map<int, int> idMap;
    idMap[oldRootId] = newRootId;
    for (const RigSetupTransfer::BonePair& pair : cmd.pairs) {
        if (pair.enabled && pair.sourceBoneId >= 0 && pair.targetBoneId >= 0) idMap[pair.sourceBoneId] = pair.targetBoneId;
    }
    {
        auto gatherMeshes = [&](const std::vector<int>& ids) {
            std::unordered_map<std::string, std::vector<int>> byName;
            for (int id : ids) {
                const SceneObject* obj = findObjectById(id);
                if (obj && IsModelMesh(*obj, modelPath)) {
                    byName[std::string(StripDuplicateNameSuffixes(obj->name))].push_back(id);
                }
            }
            return byName;
        };
        const auto oldMeshes = gatherMeshes(oldIds);
        const auto newMeshes = gatherMeshes(newIds);
        int adopted = 0;
        for (const auto& [name, oldList] : oldMeshes) {
            auto found = newMeshes.find(name);
            if (found == newMeshes.end()) continue;
            for (size_t i = 0; i < oldList.size() && i < found->second.size(); ++i) {
                const SceneObject* oldMesh = findObjectById(oldList[i]);
                SceneObject* newMesh = findObjectById(found->second[i]);
                if (!oldMesh || !newMesh) continue;
                const SceneObject fresh = *newMesh;
                const SceneObject previous = *oldMesh;
                *newMesh = previous;
                newMesh->id = fresh.id;
                newMesh->name = fresh.name;
                newMesh->parentId = fresh.parentId;
                newMesh->childIds = fresh.childIds;
                newMesh->meshPath = fresh.meshPath;
                newMesh->meshId = fresh.meshId;
                newMesh->meshSourceIndex = fresh.meshSourceIndex;
                newMesh->meshParts = fresh.meshParts;
                // Materials follow their slot; slots the new export added get its own.
                const size_t slots = fresh.meshParts.empty() ? 1 : fresh.meshParts.size();
                newMesh->additionalMaterialPaths.resize(fresh.meshParts.empty()
                    ? previous.additionalMaterialPaths.size() : slots - 1);
                for (size_t slot = previous.additionalMaterialPaths.size(); slot + 1 < slots; ++slot) {
                    newMesh->additionalMaterialPaths[slot] = fresh.additionalMaterialPaths[slot];
                }
                newMesh->materialTags.resize(std::min(previous.materialTags.size(), slots));
                if (newMesh->collider.materialSlot >= static_cast<int>(slots)) newMesh->collider.materialSlot = -1;
                newMesh->position = fresh.position;
                newMesh->rotation = fresh.rotation;
                newMesh->scale = fresh.scale;
                newMesh->localPosition = fresh.localPosition;
                newMesh->localRotation = fresh.localRotation;
                newMesh->localScale = fresh.localScale;
                newMesh->localInitialized = fresh.localInitialized;
                SkeletalAnimationComponent skeletal = fresh.skeletal;
                skeletal.enabled = previous.skeletal.enabled;
                skeletal.useGpuSkinning = previous.skeletal.useGpuSkinning;
                skeletal.allowCpuFallback = previous.skeletal.allowCpuFallback;
                skeletal.useAnimation = previous.skeletal.useAnimation;
                skeletal.clipIndex = previous.skeletal.clipIndex;
                skeletal.playSpeed = previous.skeletal.playSpeed;
                skeletal.loop = previous.skeletal.loop;
                skeletal.maxBones = previous.skeletal.maxBones;
                skeletal.alwaysRender = previous.skeletal.alwaysRender;
                newMesh->skeletal = std::move(skeletal);
                newMesh->hasSkeletalAnimation = fresh.hasSkeletalAnimation;
                idMap[oldList[i]] = fresh.id;
                ++adopted;
            }
        }
        if (adopted == 0) logToConsole("[Rig Refresh] No mesh matched by name; materials were not carried over.");
    }

    // 4. The new root takes the old root's place: name, transform, parent, components.
    {
        SceneObject* oldRoot = findObjectById(oldRootId);
        SceneObject* newRoot = findObjectById(newRootId);
        const SceneObject fresh = *newRoot;
        const SceneObject previous = *oldRoot;
        *newRoot = previous;
        newRoot->id = fresh.id;
        newRoot->childIds = fresh.childIds;
        newRoot->animation = fresh.animation;
        newRoot->hasAnimation = fresh.hasAnimation;
        newRoot->parentId = previous.parentId;
        if (SceneObject* parent = findObjectById(previous.parentId)) {
            auto pos = std::find(parent->childIds.begin(), parent->childIds.end(), oldRootId);
            if (pos != parent->childIds.end()) *pos = newRootId;
            else parent->childIds.push_back(newRootId);
        }
        for (int childId : newRoot->childIds) {
            if (SceneObject* child = findObjectById(childId)) child->parentId = newRootId;
        }
    }

    // 5. Scripts elsewhere in the scene that pointed into the old instance follow it.
    const int remapped = RigSetupTransfer::RemapRefsOutside(sceneObjects, oldRootId, idMap);

    // 6. Remove the old instance and rebind skinning against the fresh hierarchy.
    {
        SceneObject* oldRoot = findObjectById(oldRootId);
        if (oldRoot) oldRoot->parentId = -1;  // already replaced in the parent's child list
        resetSelection(oldRootId);
        deleteSelected();
    }
    rebuildSkeletalBindings();
    markRuntimeScriptBindingsDirty();
    updateHierarchyWorldTransforms();
    resetSelection(newRootId);
    if (projectManager.currentProject.isLoaded) projectManager.currentProject.hasUnsavedChanges = true;

    showEditorToast("Rig refreshed: " + std::to_string(report.scriptsAdded) + " scripts added, " +
                    std::to_string(report.scriptsUpdated) + " updated, " +
                    std::to_string(report.refsRemapped + remapped) + " refs remapped.",
                    ConsoleMessageType::Success, 3.0);
}
