#pragma once
// Carries the script setup of one rigged model (IK, dynamic bones, ...) onto a re-exported
// version of the same character. Pure scene-data logic with no ImGui or GL, so the inspector
// and tooling share one implementation.
//
// Bones cannot be matched by name alone: Blender renumbers "Bone.003" when a bone is inserted
// earlier in the chain, so the same physical bone gets a different name after a re-export.
// Matching therefore scores subtree shape first (descendant count, depth, end-bone leaves),
// then name, then sibling order, and the result is an editable list of pairs rather than a
// final answer.
#include "SceneObject.h"

#include <string>
#include <unordered_map>
#include <vector>

namespace RigSetupTransfer {

enum class ConflictPolicy {
    PreferSource = 0,  // the old rig's tuned values win over the same keys on the new rig
    PreferTarget = 1   // values already on the new rig win; only missing keys are filled in
};

struct BonePair {
    int sourceBoneId = -1;   // bone in the old rig that carries scripts
    int targetBoneId = -1;   // proposed bone in the new rig (-1 = no match, skipped)
    int score = 0;           // match confidence, higher is better (diagnostic)
    bool enabled = true;
};

struct Options {
    ConflictPolicy policy = ConflictPolicy::PreferSource;
    bool addMissingScripts = true;  // add scripts the new bone does not have yet
};

struct Report {
    int pairsApplied = 0;
    int scriptsAdded = 0;
    int scriptsUpdated = 0;
    int settingsWritten = 0;
    int refsRemapped = 0;
    std::vector<std::string> notes;
};

// Roots of rigged models: the objects that own the skeleton of at least one skinned mesh.
std::vector<int> FindRigRoots(const std::vector<SceneObject>& objects);

// Scripted bones under `sourceRootId`, each with the best guess for its counterpart under
// `targetRootId`. Two source bones never claim the same target bone.
std::vector<BonePair> ProposePairs(const std::vector<SceneObject>& objects,
                                   int sourceRootId,
                                   int targetRootId);

// Copy scripts across the given pairs. Object refs that point inside the old rig are rewritten
// to the paired bone; refs that point anywhere else (hand targets, poles) are kept as-is.
Report Apply(std::vector<SceneObject>& objects,
             int sourceRootId,
             int targetRootId,
             const std::vector<BonePair>& pairs,
             const Options& options);

// Rewrite "Object.ID-N" refs in every script outside the subtree of `excludeRootId` through
// `idMap` (old id -> new id). Used when a rig is replaced, so scripts elsewhere in the scene
// that pointed at the old bones or meshes follow them. Returns the number of refs rewritten.
int RemapRefsOutside(std::vector<SceneObject>& objects,
                     int excludeRootId,
                     const std::unordered_map<int, int>& idMap);

// "Armature/Bone/Bone.001" style label for a bone, relative to the rig root.
std::string BoneLabel(const std::vector<SceneObject>& objects, int boneId, int rootId);

} // namespace RigSetupTransfer
