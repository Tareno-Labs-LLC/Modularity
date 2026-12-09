#include "RigSetupTransfer.h"

#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <functional>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

namespace RigSetupTransfer {
namespace {

struct Scene {
    const std::vector<SceneObject>& objects;
    std::unordered_map<int, size_t> index;

    explicit Scene(const std::vector<SceneObject>& objs) : objects(objs) {
        index.reserve(objs.size());
        for (size_t i = 0; i < objs.size(); ++i) index[objs[i].id] = i;
    }
    const SceneObject* find(int id) const {
        auto it = index.find(id);
        return it == index.end() ? nullptr : &objects[it->second];
    }
};

struct NodeInfo {
    int id = -1;
    int parent = -1;       // parent inside the subtree, -1 for the root
    int depth = 0;
    int descendants = 0;   // nodes below this one
    int height = 0;        // longest chain below this one
    int shapeRank = 0;     // order among preorder nodes sharing this shape
    std::string shape;     // canonical child-order-independent subtree shape
    std::string name;      // name without " (Copy)" suffixes
};

struct Subtree {
    std::vector<NodeInfo> nodes;                  // preorder
    std::unordered_map<int, size_t> byId;
    const NodeInfo* get(int id) const {
        auto it = byId.find(id);
        return it == byId.end() ? nullptr : &nodes[it->second];
    }
};

Subtree BuildSubtree(const Scene& scene, int rootId) {
    Subtree tree;
    std::unordered_set<int> seen;
    std::function<void(int, int, int)> visit = [&](int id, int parent, int depth) {
        const SceneObject* obj = scene.find(id);
        if (!obj || !seen.insert(id).second) return;
        NodeInfo info;
        info.id = id;
        info.parent = parent;
        info.depth = depth;
        info.name = std::string(StripDuplicateNameSuffixes(obj->name));
        tree.byId[id] = tree.nodes.size();
        tree.nodes.push_back(std::move(info));
        for (int child : obj->childIds) visit(child, id, depth + 1);
    };
    visit(rootId, -1, 0);

    // Children come after their parent in preorder, so one reverse pass sees every child
    // finished before the parent that needs it.
    std::vector<std::vector<size_t>> kids(tree.nodes.size());
    for (size_t i = 0; i < tree.nodes.size(); ++i) {
        if (tree.nodes[i].parent >= 0) kids[tree.byId[tree.nodes[i].parent]].push_back(i);
    }
    for (size_t i = tree.nodes.size(); i-- > 0;) {
        std::vector<std::string> childShapes;
        int desc = 0;
        int height = 0;
        for (size_t k : kids[i]) {
            childShapes.push_back(tree.nodes[k].shape);
            desc += 1 + tree.nodes[k].descendants;
            height = std::max(height, 1 + tree.nodes[k].height);
        }
        std::sort(childShapes.begin(), childShapes.end());
        std::string shape = "(";
        for (const std::string& s : childShapes) shape += s;
        shape += ")";
        tree.nodes[i].shape = std::move(shape);
        tree.nodes[i].descendants = desc;
        tree.nodes[i].height = height;
    }
    std::unordered_map<std::string, int> rankCounter;
    for (NodeInfo& node : tree.nodes) node.shapeRank = rankCounter[node.shape]++;
    return tree;
}

bool HasScripts(const Scene& scene, int id) {
    const SceneObject* obj = scene.find(id);
    return obj && !obj->scripts.empty();
}

const ScriptSetting* FindSetting(const ScriptComponent& script, const std::string& key) {
    for (const ScriptSetting& s : script.settings) {
        if (s.key == key) return &s;
    }
    return nullptr;
}

// How well source node `s` and target node `t` look like the same physical bone.
int ScorePair(const Scene& scene, const Subtree& src, const Subtree& dst,
              const NodeInfo& s, const NodeInfo& t) {
    int score = 0;
    if (s.shape == t.shape) {
        score += 100;
    } else {
        const int descDiff = std::abs(s.descendants - t.descendants);
        const int heightDiff = std::abs(s.height - t.height);
        score += std::max(0, 40 - 4 * descDiff) + std::max(0, 20 - 5 * heightDiff);
    }
    if (s.name == t.name) score += 30;

    // Context: a chain bone is the same bone when the things above it look the same too.
    const NodeInfo* sp = s.parent >= 0 ? src.get(s.parent) : nullptr;
    const NodeInfo* tp = t.parent >= 0 ? dst.get(t.parent) : nullptr;
    if (sp && tp) {
        if (sp->shape == tp->shape) score += 20;
        if (sp->name == tp->name) score += 8;
        const NodeInfo* sg = sp->parent >= 0 ? src.get(sp->parent) : nullptr;
        const NodeInfo* tg = tp->parent >= 0 ? dst.get(tp->parent) : nullptr;
        if (sg && tg && sg->shape == tg->shape) score += 10;
    }

    // Mirrored bones (left/right arm) share a shape. Preorder rank among same-shaped bones is
    // the cheap tiebreak; the editable pair list covers the cases it gets backwards.
    score -= std::min(5, std::abs(s.shapeRank - t.shapeRank));

    // Respect wiring already present on the new rig: a bone that already carries the same
    // script with the same target (the left or right hand) is almost certainly the counterpart.
    const SceneObject* so = scene.find(s.id);
    const SceneObject* to = scene.find(t.id);
    if (so && to) {
        for (const ScriptComponent& ss : so->scripts) {
            for (const ScriptComponent& ts : to->scripts) {
                if (ss.path != ts.path) continue;
                score += 15;
                const ScriptSetting* a = FindSetting(ss, "targetRef");
                const ScriptSetting* b = FindSetting(ts, "targetRef");
                if (a && b && a->value == b->value && !a->value.empty()) score += 40;
            }
        }
    }
    return score;
}

constexpr int kMinMatchScore = 45;

// Rewrites "Object.ID-N" tokens through `resolve` (returns -1 for an id that has no home in the
// new rig). Ids that do not belong to the old rig are not touched. Returns false when a ref to
// the old rig could not be resolved; `value` is left unchanged in that case.
bool RewriteRefs(std::string& value,
                 const std::function<bool(int)>& isSourceId,
                 const std::function<int(int)>& resolve,
                 int* remapped) {
    constexpr std::string_view kPrefix = "Object.ID-";
    std::string out;
    size_t copied = 0;
    int count = 0;
    size_t pos = value.find(kPrefix);
    while (pos != std::string::npos) {
        const size_t digitsBegin = pos + kPrefix.size();
        size_t digitsEnd = digitsBegin;
        while (digitsEnd < value.size() && std::isdigit(static_cast<unsigned char>(value[digitsEnd]))) ++digitsEnd;
        int id = -1;
        const auto parsed = std::from_chars(value.data() + digitsBegin, value.data() + digitsEnd, id);
        if (digitsEnd > digitsBegin && parsed.ec == std::errc() && isSourceId(id)) {
            const int mapped = resolve(id);
            if (mapped < 0) return false;
            out.append(value, copied, digitsBegin - copied);
            out += std::to_string(mapped);
            copied = digitsEnd;
            ++count;
        }
        pos = value.find(kPrefix, digitsEnd);
    }
    if (count > 0) {
        out.append(value, copied, std::string::npos);
        value = std::move(out);
        if (remapped) *remapped += count;
    }
    return true;
}

} // namespace

std::vector<int> FindRigRoots(const std::vector<SceneObject>& objects) {
    std::vector<int> roots;
    std::unordered_set<int> seen;
    for (const SceneObject& obj : objects) {
        if (!obj.hasSkeletalAnimation) continue;
        const int root = obj.skeletal.skeletonRootId;
        if (root >= 0 && seen.insert(root).second) roots.push_back(root);
    }
    return roots;
}

int RemapRefsOutside(std::vector<SceneObject>& objects,
                     int excludeRootId,
                     const std::unordered_map<int, int>& idMap) {
    int rewritten = 0;
    if (idMap.empty()) return 0;
    std::unordered_set<int> excluded;
    {
        Scene scene(objects);
        const Subtree tree = BuildSubtree(scene, excludeRootId);
        for (const NodeInfo& n : tree.nodes) excluded.insert(n.id);
    }
    auto isMapped = [&](int id) { return idMap.count(id) > 0; };
    auto lookup = [&](int id) { auto it = idMap.find(id); return it == idMap.end() ? -1 : it->second; };
    for (SceneObject& obj : objects) {
        if (excluded.count(obj.id)) continue;
        for (ScriptComponent& script : obj.scripts) {
            for (ScriptSetting& setting : script.settings) {
                RewriteRefs(setting.value, isMapped, lookup, &rewritten);
            }
        }
    }
    return rewritten;
}

std::string BoneLabel(const std::vector<SceneObject>& objects, int boneId, int rootId) {
    Scene scene(objects);
    std::vector<std::string> parts;
    int cursor = boneId;
    for (int guard = 0; guard < 128 && cursor >= 0; ++guard) {
        const SceneObject* obj = scene.find(cursor);
        if (!obj) break;
        parts.push_back(std::string(StripDuplicateNameSuffixes(obj->name)));
        if (cursor == rootId) break;
        cursor = obj->parentId;
    }
    std::string label;
    // Root name is noise, and a full chain is too long to read: show the last three bones.
    const size_t last = parts.size() > 1 ? parts.size() - 1 : parts.size();
    // parts[0] is the bone itself, parts[last] the root.
    const size_t shown = std::min<size_t>(3, last);
    for (size_t i = shown; i-- > 0;) {
        label += parts[i];
        if (i > 0) label += "/";
    }
    return label.empty() ? std::string("?") : label;
}

std::vector<BonePair> ProposePairs(const std::vector<SceneObject>& objects,
                                   int sourceRootId,
                                   int targetRootId) {
    Scene scene(objects);
    const Subtree src = BuildSubtree(scene, sourceRootId);
    const Subtree dst = BuildSubtree(scene, targetRootId);

    std::vector<const NodeInfo*> scripted;
    for (const NodeInfo& n : src.nodes) {
        if (HasScripts(scene, n.id)) scripted.push_back(&n);
    }

    // Greedy, best pair first, but re-scored after every accepted pair: a bone is far more likely
    // to be the counterpart when it sits where the already-matched bones around it say it should.
    // That is what survives a re-export that added or dropped bones (Bone.003 -> Bone.004, a
    // shorter hair chain, an extra spine bone) where subtree shape alone points the wrong way.
    std::vector<std::vector<int>> base(scripted.size(), std::vector<int>(dst.nodes.size(), 0));
    for (size_t si = 0; si < scripted.size(); ++si) {
        for (size_t ti = 0; ti < dst.nodes.size(); ++ti) {
            base[si][ti] = dst.nodes[ti].id == targetRootId
                               ? -1000
                               : ScorePair(scene, src, dst, *scripted[si], dst.nodes[ti]);
        }
    }

    std::vector<BonePair> pairs(scripted.size());
    for (size_t i = 0; i < scripted.size(); ++i) pairs[i].sourceBoneId = scripted[i]->id;
    std::unordered_map<int, int> acceptedTarget;  // source bone id -> target bone id
    std::unordered_map<int, int> parentMap;       // source ancestor id -> target ancestor id
    std::unordered_set<int> claimedTargets;

    auto isAncestor = [&](const Subtree& tree, int ancestorId, int nodeId) {
        const NodeInfo* n = tree.get(nodeId);
        for (int guard = 0; n && n->parent >= 0 && guard < 256; ++guard) {
            if (n->parent == ancestorId) return true;
            n = tree.get(n->parent);
        }
        return false;
    };
    auto depthBetween = [&](const Subtree& tree, int ancestorId, int nodeId) {
        const NodeInfo* a = tree.get(ancestorId);
        const NodeInfo* n = tree.get(nodeId);
        return (a && n) ? n->depth - a->depth : 0;
    };
    auto contextBonus = [&](size_t si, size_t ti) {
        const NodeInfo& s = *scripted[si];
        const NodeInfo& t = dst.nodes[ti];
        int bonus = 0;
        // Nearest already-matched ancestor in the old rig, and where it landed in the new one.
        const NodeInfo* cursor = s.parent >= 0 ? src.get(s.parent) : nullptr;
        for (int guard = 0; cursor && guard < 256; ++guard) {
            auto hit = acceptedTarget.find(cursor->id);
            if (hit != acceptedTarget.end()) {
                if (isAncestor(dst, hit->second, t.id)) {
                    bonus += 60;
                    if (depthBetween(src, cursor->id, s.id) == depthBetween(dst, hit->second, t.id)) bonus += 20;
                } else {
                    bonus -= 30;
                }
                break;
            }
            cursor = cursor->parent >= 0 ? src.get(cursor->parent) : nullptr;
        }
        if (s.parent >= 0 && t.parent >= 0) {
            auto pm = parentMap.find(s.parent);
            if (pm != parentMap.end() && pm->second == t.parent) bonus += 50;
        }
        return bonus;
    };

    for (;;) {
        int bestScore = kMinMatchScore - 1;
        size_t bestS = scripted.size();
        size_t bestT = 0;
        for (size_t si = 0; si < scripted.size(); ++si) {
            if (acceptedTarget.count(scripted[si]->id)) continue;
            for (size_t ti = 0; ti < dst.nodes.size(); ++ti) {
                if (claimedTargets.count(dst.nodes[ti].id)) continue;
                const int score = base[si][ti] + contextBonus(si, ti);
                if (score > bestScore) { bestScore = score; bestS = si; bestT = ti; }
            }
        }
        if (bestS == scripted.size()) break;
        const int sId = scripted[bestS]->id;
        const int tId = dst.nodes[bestT].id;
        acceptedTarget[sId] = tId;
        claimedTargets.insert(tId);
        pairs[bestS].targetBoneId = tId;
        pairs[bestS].score = bestScore;
        // Remember how the chains above this pair line up, a few levels up.
        const NodeInfo* sp = src.get(sId);
        const NodeInfo* tp = dst.get(tId);
        sp = sp && sp->parent >= 0 ? src.get(sp->parent) : nullptr;
        tp = tp && tp->parent >= 0 ? dst.get(tp->parent) : nullptr;
        for (int level = 0; sp && tp && level < 4; ++level) {
            parentMap.emplace(sp->id, tp->id);
            sp = sp->parent >= 0 ? src.get(sp->parent) : nullptr;
            tp = tp->parent >= 0 ? dst.get(tp->parent) : nullptr;
        }
    }
    for (BonePair& p : pairs) p.enabled = p.targetBoneId >= 0;
    return pairs;
}

Report Apply(std::vector<SceneObject>& objects,
             int sourceRootId,
             int targetRootId,
             const std::vector<BonePair>& pairs,
             const Options& options) {
    Report report;
    Scene scene(objects);
    const Subtree src = BuildSubtree(scene, sourceRootId);
    const Subtree dst = BuildSubtree(scene, targetRootId);

    std::unordered_map<int, int> boneMap;
    for (const BonePair& p : pairs) {
        if (p.enabled && p.sourceBoneId >= 0 && p.targetBoneId >= 0 && dst.get(p.targetBoneId)) {
            boneMap[p.sourceBoneId] = p.targetBoneId;
        }
    }

    // A ref may name a bone that carries no scripts (an IK tip, say). Find it through the
    // closest paired ancestor and the same child-index path below it in the new rig.
    std::unordered_map<int, int> resolved = boneMap;
    auto resolve = [&](int srcId) -> int {
        auto cached = resolved.find(srcId);
        if (cached != resolved.end()) return cached->second;
        std::vector<int> indexPath;
        int cursor = srcId;
        int anchor = -1;
        for (int guard = 0; guard < 128 && cursor >= 0; ++guard) {
            auto it = boneMap.find(cursor);
            if (it != boneMap.end()) { anchor = it->second; break; }
            const SceneObject* node = scene.find(cursor);
            const SceneObject* parent = node ? scene.find(node->parentId) : nullptr;
            if (!node || !parent) break;
            auto pos = std::find(parent->childIds.begin(), parent->childIds.end(), cursor);
            if (pos == parent->childIds.end()) break;
            indexPath.push_back(static_cast<int>(pos - parent->childIds.begin()));
            cursor = parent->id;
        }
        int result = -1;
        if (anchor >= 0) {
            result = anchor;
            for (size_t i = indexPath.size(); i-- > 0 && result >= 0;) {
                const SceneObject* node = scene.find(result);
                result = (node && indexPath[i] < static_cast<int>(node->childIds.size()))
                             ? node->childIds[indexPath[i]] : -1;
            }
        }
        resolved[srcId] = result;
        return result;
    };
    auto isSourceId = [&](int id) { return src.get(id) != nullptr; };

    std::unordered_map<int, size_t> writable;
    for (size_t i = 0; i < objects.size(); ++i) writable[objects[i].id] = i;

    for (const BonePair& p : pairs) {
        if (!p.enabled || p.sourceBoneId < 0 || p.targetBoneId < 0) continue;
        auto srcIt = writable.find(p.sourceBoneId);
        auto dstIt = writable.find(p.targetBoneId);
        if (srcIt == writable.end() || dstIt == writable.end() || srcIt->second == dstIt->second) continue;
        // Copy first: adding scripts below can invalidate nothing here, but the source
        // list must not alias the target when both bones are the same object.
        const std::vector<ScriptComponent> sourceScripts = objects[srcIt->second].scripts;
        SceneObject& target = objects[dstIt->second];
        const std::string boneName = target.name;
        bool touched = false;

        for (const ScriptComponent& sourceScript : sourceScripts) {
            ScriptComponent incoming = sourceScript;
            std::vector<ScriptSetting> usable;
            for (ScriptSetting setting : incoming.settings) {
                std::string value = setting.value;
                if (!RewriteRefs(value, isSourceId, resolve, &report.refsRemapped)) {
                    report.notes.push_back(boneName + ": skipped \"" + setting.key +
                                           "\" (points at an old bone with no match)");
                    continue;
                }
                setting.value = std::move(value);
                usable.push_back(std::move(setting));
            }

            ScriptComponent* existing = nullptr;
            for (ScriptComponent& candidate : target.scripts) {
                if (candidate.path == sourceScript.path && candidate.language == sourceScript.language) {
                    existing = &candidate;
                    break;
                }
            }
            if (!existing) {
                if (!options.addMissingScripts) continue;
                incoming.settings = std::move(usable);
                incoming.inspectorId = 0;
                incoming.lastBinaryPath.clear();
                incoming.lastBinaryVerified = false;
                incoming.activeIEnums.clear();
                report.settingsWritten += static_cast<int>(incoming.settings.size());
                target.scripts.push_back(std::move(incoming));
                ++report.scriptsAdded;
                touched = true;
                continue;
            }

            int written = 0;
            for (const ScriptSetting& setting : usable) {
                bool found = false;
                for (ScriptSetting& have : existing->settings) {
                    if (have.key != setting.key) continue;
                    found = true;
                    if (options.policy == ConflictPolicy::PreferSource && have.value != setting.value) {
                        have.value = setting.value;
                        ++written;
                    }
                    break;
                }
                if (!found) {
                    existing->settings.push_back(setting);
                    ++written;
                }
            }
            if (existing->enabled != sourceScript.enabled && options.policy == ConflictPolicy::PreferSource) {
                existing->enabled = sourceScript.enabled;
                ++written;
            }
            if (written > 0) {
                report.settingsWritten += written;
                ++report.scriptsUpdated;
                touched = true;
            }
        }
        if (touched) {
            EnsureInspectorComponentMetadata(target);
            ++report.pairsApplied;
        }
    }
    return report;
}

} // namespace RigSetupTransfer
