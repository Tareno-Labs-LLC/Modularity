#pragma once
// Turns the objects of a model that was imported as one object per material into one object with
// a material slot each. Pure scene data, no ImGui or GL: Tools > Merge Material Objects drives it.
#include "SceneObject.h"

#include <functional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace MaterialMerge {

struct Group {
    std::string meshPath;
    std::vector<int> partIds;    // slot order, which is the model's own order
    int keptId = -1;             // the part that stays; carries scripts and colliders
    int colliderSlot = -1;       // for a mesh collider on the kept part
    bool ownTags = false;        // parts have different tags, so slots get their own
    bool turnsInvariable = false;   // only some parts were Invariable; the whole model will be
};

struct Skipped {
    std::string meshPath;
    std::string objectName;
    int objectId = -1;
    std::string reason;
};

struct Plan {
    std::vector<Group> groups;
    std::vector<Skipped> skipped;
};

// Finds the mergeable groups. With `scope`, only objects in it are considered.
Plan Scan(const std::vector<SceneObject>& objects, const std::unordered_set<int>* scope = nullptr);

// Merges the groups in `objects` and points every object id a removed part had at the kept one.
// `slotMaterial` gives the .mat a part's look is stored in, for the slots after the first.
// Mesh ids are left for the caller to resolve; `idMap` gets removed id -> kept id.
void Apply(std::vector<SceneObject>& objects, const std::vector<Group>& groups,
           const std::function<std::string(const SceneObject&)>& slotMaterial,
           std::unordered_map<int, int>& idMap);

} // namespace MaterialMerge
