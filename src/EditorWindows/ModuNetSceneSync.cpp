// ModuNet scene sync: live object-level editing between collaborators.
//
// Model
//   The host's scene is the truth. A joiner asks the host for a full snapshot, loads it
//   through the normal deferred scene load, and from then on every editor streams its
//   own changes to everyone else (RelayChannel::kSceneOps):
//
//     Upsert      whole objects, as one-object scene text (SceneSerializer::writeSceneText,
//                 the same flat format every scene save is built from)
//     Transforms  local position/rotation/scale only - gizmo drags at 20 Hz
//     Delete      ids
//
//   Every op carries the host's scene epoch, bumped whenever the host changes scene, so
//   an op can never land in a different scene than the one it was made in.
//
// Change detection
//   Nothing in the editor reports edits object by object (undo is whole-scene snapshots),
//   so changes are found by comparison against a per-object baseline:
//     - local transforms of every object, compared exactly, 20 times a second;
//     - object content (serialized text, transforms zeroed) hashed for the selection
//       10 times a second, plus a time-budgeted sweep over the whole scene that speeds up
//       after undo/redo or a new undo step;
//     - ids that appeared or vanished.
//   Applying a remote op updates the baseline too, so nothing is echoed back.
//
// Object ids
//   Each member allocates new ids from its own range (host: [0, 2^20), joiner k:
//   [(colour+1) * 2^20, ...)), enforced on nextObjectId, so two people creating objects
//   at the same moment never collide. Ids are only map keys in the engine, so large
//   values are safe. When the session ends nextObjectId goes back to max id + 1.
//
// Undo
//   Remote changes are patched into every undo/redo snapshot as well, so Ctrl+Z only
//   ever reverts your own work and never a collaborator's.
//
// Not synced yet: terrain heightmaps and other sidecar files (phase 3, file sync).

#include "Engine.h"

#if !MODULARITY_RUNTIME_ONLY

#include "ModuNet/ModuNetProtocol.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <ctime>
#include <deque>
#include <fstream>
#include <unordered_map>
#include <unordered_set>

namespace {

namespace SceneOp {
constexpr uint8_t kSnapshot = 1;         // host -> joiner: string sceneName, string sceneText
constexpr uint8_t kRequestSnapshot = 2;  // joiner -> host
constexpr uint8_t kUpsert = 3;           // u32 count, string objectText * count
constexpr uint8_t kDelete = 4;           // u32 count, i32 id * count
constexpr uint8_t kTransforms = 5;       // u32 count, (i32 id, vec3 localPos, localRot, localScale) * count
constexpr uint8_t kTerrain = 6;          // i32 id, u8 parts, [heights], [splat], [grass] - see WriteTerrainPatch
constexpr uint8_t kEnabled = 7;          // u32 count, (i32 id, u8 enabled) * count
constexpr uint8_t kEnvironment = 8;      // blob: scene text header (time of day, skybox, fog...), no objects
}  // namespace SceneOp

// Terrain sculpting lives in buffers the scene text does not carry (they are saved to a
// sidecar file), so it travels as patches of the touched rectangle, at most this often.
constexpr double kTerrainSendInterval = 0.2;

constexpr int kIdRangeSize = 1 << 20;
constexpr double kTransformScanInterval = 1.0 / 20.0;
constexpr double kSelectionScanInterval = 1.0 / 10.0;
constexpr double kSweepBudgetMs = 0.75;
constexpr double kFullSweepBudgetMs = 6.0;
constexpr size_t kMaxPendingOps = 20000;
constexpr size_t kMaxUpsertBytes = 4u << 20;  // per relay message

double NowSeconds() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

uint64_t Fnv1a(const std::string& s) {
    uint64_t h = 1469598103934665603ull;
    for (unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ull;
    }
    return h;
}

struct Baseline {
    uint64_t content = 0;
    glm::vec3 localPosition = glm::vec3(0.0f);
    glm::vec3 localRotation = glm::vec3(0.0f);
    glm::vec3 localScale = glm::vec3(1.0f);
    uint64_t heightRevision = 0;
    uint64_t splatRevision = 0;
    double terrainSentAt = 0.0;
    bool enabled = true;
};

// A remote move being eased in: the object glides to `target` instead of jumping 20 times
// a second. Until it lands it is left out of change detection (it is not our edit).
struct Smoothing {
    glm::vec3 position = glm::vec3(0.0f);
    glm::vec3 rotation = glm::vec3(0.0f);
    glm::vec3 scale = glm::vec3(1.0f);
};

struct PendingOp {
    ModuNet::ClientId from = ModuNet::kInvalidClientId;
    std::vector<uint8_t> payload;
};

struct SceneSyncState {
    std::string session;          // repo this state belongs to; empty = idle
    bool ready = false;           // baselines built: changes flow both ways
    bool awaitingSnapshot = false;
    bool loadingSnapshot = false; // our deferred scene load is running
    uint32_t epoch = 0;
    uint32_t snapshotEpoch = 0;   // epoch of the snapshot being loaded
    std::string sceneName;

    std::unordered_map<int, Baseline> baselines;
    std::deque<PendingOp> pending;
    std::vector<uint8_t> deferredSnapshot;  // arrived while playing / loading
    ModuNet::ClientId deferredSnapshotFrom = ModuNet::kInvalidClientId;

    std::vector<int> sweepOrder;
    size_t sweepCursor = 0;
    bool fullSweep = false;

    double lastTransformScan = 0.0;
    double lastSelectionScan = 0.0;
    double lastSnapshotRequest = -100.0;
    uint32_t generation = 0;          // ModuNet::Client::sessionGeneration seen last
    bool skipBackupOnce = false;      // rejoin: our changes were already sent
    std::vector<ModuNet::ClientId> snapshotRequests;  // waiting for their file transfer
    std::unordered_map<int, Smoothing> smoothing;
    uint64_t environmentHash = 0;
    double lastEnvironmentCheck = 0.0;
    double lastSmoothStep = 0.0;
    uint32_t restoreSeen = 0;
    uint32_t undoPushSeen = 0;
    bool wasLoading = false;
    std::string lastSceneName;
    uint32_t switchSeen = 0;  // Engine::sceneSwitchCounter at our last look

    std::string scratch;
};

SceneSyncState& Sync() {
    static SceneSyncState state;
    return state;
}

void WriteVec3(Net::Writer& w, const glm::vec3& v) {
    const float f[3] = {v.x, v.y, v.z};
    w.writeVec3(f);
}

glm::vec3 ReadVec3(Net::Reader& r) {
    float f[3] = {0.0f, 0.0f, 0.0f};
    r.readVec3(f);
    return glm::vec3(f[0], f[1], f[2]);
}

// Scene text goes as a length-prefixed blob, never through writeString/readString: those
// cap a string at 1 MiB (Net::kMaxSerializedElements) and silently cut the rest, which
// truncated large scenes (a 9 MB scene arrived as its first few hundred objects).
void WriteBlob(Net::Writer& w, const std::string& text) {
    w.writeUInt32(static_cast<uint32_t>(text.size()));
    if (!text.empty()) w.writeBytes(text.data(), text.size());
}

bool ReadBlob(Net::Reader& r, std::string& out) {
    const uint32_t size = r.readUInt32();
    if (r.failed() || size > r.bytesRemaining()) return false;
    out.resize(size);
    return size == 0 || r.readBytes(&out[0], size);
}

Net::Writer BeginOp(uint8_t op, uint32_t epoch) {
    Net::Writer w;
    w.writeUInt8(op);
    w.writeUInt32(epoch);
    return w;
}

bool NeedsMesh(const SceneObject& obj) {
    return obj.hasRenderer && !obj.meshPath.empty() &&
           (obj.renderType == RenderType::OBJMesh || obj.renderType == RenderType::Model);
}

}  // namespace

// Everything here needs Engine internals; Engine befriends this struct (Engine.h).
struct ModuNetSceneSyncAccess {
    // --- Fingerprints -----------------------------------------------------------------

    static uint64_t ContentHash(const SceneObject& obj, std::string& scratch) {
        // Transforms travel separately (and far more often), so they are left out here.
        std::vector<SceneObject> one(1, obj);
        SceneObject& copy = one.front();
        copy.position = copy.rotation = glm::vec3(0.0f);
        copy.scale = glm::vec3(1.0f);
        copy.localPosition = copy.localRotation = glm::vec3(0.0f);
        copy.localScale = glm::vec3(1.0f);
        copy.enabled = true;  // toggling travels as its own tiny op, not a whole-object upsert
        if (!SceneSerializer::writeSceneText(scratch, one, 0, 0.5f, SkyboxSettings{})) return 0;
        return Fnv1a(scratch);
    }

    static Baseline MakeBaseline(const SceneObject& obj, std::string& scratch) {
        Baseline b;
        b.content = ContentHash(obj, scratch);
        b.localPosition = obj.localPosition;
        b.localRotation = obj.localRotation;
        b.localScale = obj.localScale;
        b.enabled = obj.enabled;
        if (obj.hasTerrain) {
            b.heightRevision = obj.terrain.heightRevision;
            b.splatRevision = obj.terrain.splatRevision;
        }
        return b;
    }

    // --- Terrain ----------------------------------------------------------------------

    static void WriteRect(Net::Writer& w, const TerrainRect& r) {
        w.writeInt32(r.minX);
        w.writeInt32(r.minZ);
        w.writeInt32(r.maxX);
        w.writeInt32(r.maxZ);
    }

    static TerrainRect ReadRect(Net::Reader& r) {
        TerrainRect rect;
        rect.minX = r.readInt32();
        rect.minZ = r.readInt32();
        rect.maxX = r.readInt32();
        rect.maxZ = r.readInt32();
        return rect;
    }

    static TerrainRect Clamp(TerrainRect r, int resolution) {
        r.minX = std::max(r.minX, 0);
        r.minZ = std::max(r.minZ, 0);
        r.maxX = std::min(r.maxX, resolution - 1);
        r.maxZ = std::min(r.maxZ, resolution - 1);
        return r;
    }

    // `full` sends whole buffers; otherwise the dirty rectangles since the baseline revisions,
    // falling back to whole buffers when the baseline is older than the dirty-rect window.
    static bool WriteTerrainPatch(Net::Writer& w, const SceneObject& obj, const Baseline* since, bool full) {
        const TerrainComponent& t = obj.terrain;
        if (!t.hasData()) return false;
        const int res = t.resolution, splatRes = t.splatResolution;
        const TerrainRect fullHeights{0, 0, res - 1, res - 1};
        const TerrainRect fullSplat{0, 0, splatRes - 1, splatRes - 1};
        const bool heightsChanged = full || !since || since->heightRevision != t.heightRevision;
        const bool splatChanged = full || !since || since->splatRevision != t.splatRevision;
        if (!heightsChanged && !splatChanged) return false;
        TerrainRect hr = fullHeights, sr = fullSplat;
        if (!full && since) {
            if (since->heightRevision >= t.heightDirtyBase && !t.heightDirty.empty()) hr = Clamp(t.heightDirty, res);
            if (since->splatRevision >= t.splatDirtyBase && !t.splatDirty.empty()) sr = Clamp(t.splatDirty, splatRes);
        }
        const bool grass = splatChanged && t.grassDensity && t.grassDensity->size() == size_t(splatRes) * splatRes;
        w.writeInt32(obj.id);
        w.writeUInt8(static_cast<uint8_t>((heightsChanged ? 1 : 0) | (splatChanged ? 2 : 0) | (grass ? 4 : 0)));
        if (heightsChanged) {
            w.writeInt32(res);
            WriteRect(w, hr);
            const std::vector<float>& h = *t.heights;
            for (int z = hr.minZ; z <= hr.maxZ; ++z) {
                w.writeBytes(&h[size_t(z) * res + hr.minX], sizeof(float) * size_t(hr.maxX - hr.minX + 1));
            }
        }
        if (splatChanged) {
            w.writeInt32(splatRes);
            WriteRect(w, sr);
            const std::vector<uint8_t>& sp = *t.splat;
            for (int z = sr.minZ; z <= sr.maxZ; ++z) {
                w.writeBytes(&sp[(size_t(z) * splatRes + sr.minX) * 4], 4 * size_t(sr.maxX - sr.minX + 1));
            }
            if (grass) {
                const std::vector<uint8_t>& g = *t.grassDensity;
                for (int z = sr.minZ; z <= sr.maxZ; ++z) {
                    w.writeBytes(&g[size_t(z) * splatRes + sr.minX], size_t(sr.maxX - sr.minX + 1));
                }
            }
        }
        return true;
    }

    static void SendTerrain(Engine& e, const SceneObject& obj, const Baseline* since, bool full,
                            ModuNet::RelayTarget target = ModuNet::RelayTarget::Others,
                            ModuNet::ClientId to = ModuNet::kInvalidClientId) {
        Net::Writer w = BeginOp(SceneOp::kTerrain, Sync().epoch);
        if (WriteTerrainPatch(w, obj, since, full)) Send(e, w, target, to);
    }

    static void ApplyTerrain(Engine& e, Net::Reader& r) {
        SceneSyncState& s = Sync();
        const int id = r.readInt32();
        const uint8_t parts = r.readUInt8();
        if (r.failed()) return;
        SceneObject* obj = e.findObjectById(id);
        if (!obj || !obj->hasTerrain) return;
        TerrainComponent& t = obj->terrain;
        auto readRegion = [&](int expectedRes, size_t bytesPerTexel, std::vector<uint8_t>* bytes,
                              std::vector<float>* floats, TerrainRect& rect) {
            const int res = r.readInt32();
            rect = ReadRect(r);
            if (r.failed() || res != expectedRes || rect.empty() || rect.minX < 0 || rect.minZ < 0 ||
                rect.maxX >= res || rect.maxZ >= res) {
                return false;
            }
            const size_t rowBytes = bytesPerTexel * size_t(rect.maxX - rect.minX + 1);
            for (int z = rect.minZ; z <= rect.maxZ; ++z) {
                const size_t offset = size_t(z) * res + rect.minX;
                void* dst = floats ? static_cast<void*>(&(*floats)[offset]) : static_cast<void*>(&(*bytes)[offset * bytesPerTexel]);
                if (!r.readBytes(dst, rowBytes)) return false;
            }
            return true;
        };
        // Sizes must match ours; a resolution change arrives with the object itself first.
        const size_t heightCount = size_t(t.resolution) * t.resolution;
        const size_t splatCount = size_t(t.splatResolution) * t.splatResolution;
        if (parts & 1) {
            if (!t.heights || t.heights->size() != heightCount) return;
            TerrainRect rect;
            if (!readRegion(t.resolution, sizeof(float), nullptr, &t.mutableHeights(), rect)) return;
            t.markHeightsChanged(rect, false);
        }
        if (parts & 2) {
            if (!t.splat || t.splat->size() != splatCount * 4) return;
            TerrainRect rect;
            if (!readRegion(t.splatResolution, 4, &t.mutableSplat(), nullptr, rect)) return;
            if (parts & 4) {
                if (!t.grassDensity || t.grassDensity->size() != splatCount) {
                    t.grassDensity = std::make_shared<std::vector<uint8_t>>(splatCount, uint8_t(255));
                } else if (t.grassDensity.use_count() > 1) {
                    t.grassDensity = std::make_shared<std::vector<uint8_t>>(*t.grassDensity);
                }
                const size_t rowBytes = size_t(rect.maxX - rect.minX + 1);
                for (int z = rect.minZ; z <= rect.maxZ; ++z) {
                    if (!r.readBytes(&(*t.grassDensity)[size_t(z) * t.splatResolution + rect.minX], rowBytes)) break;
                }
            }
            t.markSplatChanged(rect, false);
        }
        auto b = s.baselines.find(id);
        if (b != s.baselines.end()) {
            b->second.heightRevision = t.heightRevision;
            b->second.splatRevision = t.splatRevision;
        }
        e.projectManager.currentProject.hasUnsavedChanges = true;
    }

    // Scene-wide settings (Environment window: sky, sun, fog, weather, time of day) live in the
    // scene header, not on any object; they sync as that header.
    static std::string EnvironmentText(Engine& e) {
        std::string text;
        const std::vector<SceneObject> none;
        SceneSerializer::writeSceneText(text, none, 0, e.getSceneTimeOfDay(), e.getSceneSkyboxSettings());
        return text;
    }

    static void ApplyEnvironment(Engine& e, Net::Reader& r) {
        std::string text;
        if (!ReadBlob(r, text)) return;
        std::vector<SceneObject> none;
        int nextId = 0;
        float timeOfDay = -1.0f;
        SkyboxSettings sky;
        if (!SceneSerializer::readSceneText(text, none, nextId, &timeOfDay, &sky, true)) return;
        e.applySceneSkyboxSettings(sky);
        if (timeOfDay >= 0.0f) e.applySceneTimeOfDay(timeOfDay);
        Sync().environmentHash = Fnv1a(EnvironmentText(e));
        e.projectManager.currentProject.hasUnsavedChanges = true;
    }

    static void RebuildBaselines(Engine& e) {
        SceneSyncState& s = Sync();
        s.environmentHash = Fnv1a(EnvironmentText(e));
        s.baselines.clear();
        s.baselines.reserve(e.sceneObjects.size());
        for (const SceneObject& obj : e.sceneObjects) s.baselines[obj.id] = MakeBaseline(obj, s.scratch);
        s.sweepOrder.clear();
        s.sweepCursor = 0;
        s.fullSweep = false;
        s.restoreSeen = e.sceneRestoreCounter;
        s.undoPushSeen = e.undoPushCounter;
    }

    // --- Id ranges --------------------------------------------------------------------

    static int RangeBase(const Engine& e) {
        return e.moduNet.isHost() ? 0 : (static_cast<int>(e.moduNet.localColor() % ModuNet::kPaletteSize) + 1) * kIdRangeSize;
    }

    static void EnforceIdRange(Engine& e) {
        const int base = RangeBase(e);
        if (e.nextObjectId >= base && e.nextObjectId < base + kIdRangeSize) return;
        int next = base;
        for (const SceneObject& obj : e.sceneObjects) {
            if (obj.id >= base && obj.id < base + kIdRangeSize) next = std::max(next, obj.id + 1);
        }
        e.nextObjectId = next;
    }

    static void RestoreIdCounter(Engine& e) {
        int next = 0;
        for (const SceneObject& obj : e.sceneObjects) next = std::max(next, obj.id + 1);
        e.nextObjectId = std::max(e.nextObjectId, next);
    }

    // --- Sending ----------------------------------------------------------------------

    static void Send(Engine& e, const Net::Writer& w, ModuNet::RelayTarget target = ModuNet::RelayTarget::Others,
                     ModuNet::ClientId to = ModuNet::kInvalidClientId) {
        e.moduNet.sendRelay(target, to, ModuNet::RelayChannel::kSceneOps, w.data());
    }

    static void SendSnapshot(Engine& e, ModuNet::RelayTarget target, ModuNet::ClientId to) {
        SceneSyncState& s = Sync();
        // While the host is in play mode the live scene is runtime state; send what play
        // mode will restore instead.
        const bool playing = e.isPlaying && e.playModeSnapshot.valid;
        const std::vector<SceneObject>& objects = playing ? e.playModeSnapshot.scene.objects : e.sceneObjects;
        const int nextId = playing ? e.playModeSnapshot.scene.nextId : e.nextObjectId;
        std::string text;
        if (!SceneSerializer::writeSceneText(text, objects, nextId, e.getSceneTimeOfDay(), e.getSceneSkyboxSettings())) {
            e.addConsoleMessage("ModuNet: could not serialize the scene for a collaborator.", ConsoleMessageType::Error);
            return;
        }
        Net::Writer w = BeginOp(SceneOp::kSnapshot, s.epoch);
        w.writeString(e.projectManager.currentProject.currentSceneName);
        WriteBlob(w, text);
        Send(e, w, target, to);
        // The heightmaps as they are now: the joiner's sidecar files lag unsaved sculpting.
        for (const SceneObject& obj : objects) {
            if (obj.hasTerrain) SendTerrain(e, obj, nullptr, true, target, to);
        }
    }

    static void SendUpserts(Engine& e, const std::vector<const SceneObject*>& objects) {
        SceneSyncState& s = Sync();
        size_t i = 0;
        std::vector<SceneObject> one;
        one.reserve(1);
        while (i < objects.size()) {
            std::vector<std::string> texts;
            size_t bytes = 0;
            while (i < objects.size() && (texts.empty() || bytes < kMaxUpsertBytes)) {
                one.clear();
                one.push_back(*objects[i++]);
                std::string text;
                if (!SceneSerializer::writeSceneText(text, one, 0, 0.5f, SkyboxSettings{})) continue;
                bytes += text.size();
                texts.push_back(std::move(text));
            }
            if (texts.empty()) continue;
            Net::Writer w = BeginOp(SceneOp::kUpsert, s.epoch);
            w.writeUInt32(static_cast<uint32_t>(texts.size()));
            for (const std::string& t : texts) WriteBlob(w, t);
            Send(e, w);
        }
    }

    // --- Change detection -------------------------------------------------------------

    static void Scan(Engine& e, double now, bool flushAll = false) {
        SceneSyncState& s = Sync();
        if (flushAll) {
            // Everything, now: used before a rejoin replaces the scene.
            s.lastTransformScan = 0.0;
            s.fullSweep = true;
            s.sweepOrder.clear();
            s.sweepCursor = 0;
        }

        // Undo/redo/play-stop replace the whole scene, and a new undo step means an edit is
        // under way somewhere: either way, re-check every object soon.
        if (s.restoreSeen != e.sceneRestoreCounter || s.undoPushSeen != e.undoPushCounter) {
            s.restoreSeen = e.sceneRestoreCounter;
            s.undoPushSeen = e.undoPushCounter;
            s.fullSweep = true;
            s.sweepOrder.clear();
            s.sweepCursor = 0;
            s.lastTransformScan = 0.0;  // and look at transforms right now
        }

        std::unordered_map<int, size_t> indexById;
        auto buildIndex = [&]() {
            if (!indexById.empty() || e.sceneObjects.empty()) return;
            indexById.reserve(e.sceneObjects.size());
            for (size_t i = 0; i < e.sceneObjects.size(); ++i) indexById[e.sceneObjects[i].id] = i;
        };

        std::vector<const SceneObject*> upserts;
        std::unordered_set<int> upserted;
        auto markUpsert = [&](const SceneObject& obj, Baseline b) {
            if (!upserted.insert(obj.id).second) return;
            s.baselines[obj.id] = b;
            upserts.push_back(&obj);
        };

        // 1. Structure and transforms, for every object.
        if (now - s.lastTransformScan >= kTransformScanInterval) {
            s.lastTransformScan = now;
            Net::Writer transforms = BeginOp(SceneOp::kTransforms, s.epoch);
            std::vector<int> movedIds;
            std::vector<std::pair<int, bool>> toggled;
            size_t matched = 0;
            for (const SceneObject& obj : e.sceneObjects) {
                auto it = s.baselines.find(obj.id);
                if (it == s.baselines.end()) {
                    markUpsert(obj, MakeBaseline(obj, s.scratch));
                    continue;
                }
                ++matched;
                Baseline& b = it->second;
                if (obj.enabled != b.enabled) {
                    b.enabled = obj.enabled;
                    toggled.emplace_back(obj.id, obj.enabled);
                }
                if (s.smoothing.count(obj.id)) continue;  // a remote move still landing
                if (obj.hasTerrain && (obj.terrain.heightRevision != b.heightRevision ||
                                       obj.terrain.splatRevision != b.splatRevision) &&
                    now - b.terrainSentAt >= kTerrainSendInterval) {
                    SendTerrain(e, obj, &b, false);
                    b.heightRevision = obj.terrain.heightRevision;
                    b.splatRevision = obj.terrain.splatRevision;
                    b.terrainSentAt = now;
                }
                if (obj.localPosition != b.localPosition || obj.localRotation != b.localRotation ||
                    obj.localScale != b.localScale) {
                    b.localPosition = obj.localPosition;
                    b.localRotation = obj.localRotation;
                    b.localScale = obj.localScale;
                    movedIds.push_back(obj.id);
                }
            }
            if (!toggled.empty()) {
                Net::Writer w = BeginOp(SceneOp::kEnabled, s.epoch);
                w.writeUInt32(static_cast<uint32_t>(toggled.size()));
                for (const auto& t : toggled) {
                    w.writeInt32(t.first);
                    w.writeUInt8(t.second ? 1 : 0);
                }
                Send(e, w);
            }
            if (!movedIds.empty()) {
                buildIndex();
                transforms.writeUInt32(static_cast<uint32_t>(movedIds.size()));
                for (int id : movedIds) {
                    const SceneObject& obj = e.sceneObjects[indexById[id]];
                    transforms.writeInt32(id);
                    WriteVec3(transforms, obj.localPosition);
                    WriteVec3(transforms, obj.localRotation);
                    WriteVec3(transforms, obj.localScale);
                }
                Send(e, transforms);
            }
            if (matched < s.baselines.size()) {
                buildIndex();
                std::vector<int> removed;
                for (const auto& kv : s.baselines) {
                    if (indexById.find(kv.first) == indexById.end()) removed.push_back(kv.first);
                }
                if (!removed.empty()) {
                    Net::Writer w = BeginOp(SceneOp::kDelete, s.epoch);
                    w.writeUInt32(static_cast<uint32_t>(removed.size()));
                    for (int id : removed) {
                        w.writeInt32(id);
                        s.baselines.erase(id);
                    }
                    Send(e, w);
                }
            }
        }

        // 2. Content of the selection: inspector edits land here first.
        auto checkContent = [&](const SceneObject& obj) {
            if (upserted.count(obj.id)) return;
            auto it = s.baselines.find(obj.id);
            if (it == s.baselines.end()) return;
            const uint64_t h = ContentHash(obj, s.scratch);
            if (h == it->second.content) return;
            Baseline b = it->second;
            b.content = h;
            markUpsert(obj, b);
        };
        if (now - s.lastSelectionScan >= kSelectionScanInterval && !e.selectedObjectIds.empty()) {
            s.lastSelectionScan = now;
            buildIndex();
            for (int id : e.selectedObjectIds) {
                auto it = indexById.find(id);
                if (it != indexById.end()) checkContent(e.sceneObjects[it->second]);
            }
        }

        // 3. Everything else, a slice per frame within a time budget.
        if (!e.sceneObjects.empty()) {
            if (s.sweepCursor >= s.sweepOrder.size()) {
                s.sweepOrder.clear();
                s.sweepOrder.reserve(e.sceneObjects.size());
                for (const SceneObject& obj : e.sceneObjects) s.sweepOrder.push_back(obj.id);
                s.sweepCursor = 0;
                if (s.fullSweep && s.sweepOrder.empty()) s.fullSweep = false;
            }
            const double budget = flushAll ? 1e9 : (s.fullSweep ? kFullSweepBudgetMs : kSweepBudgetMs) / 1000.0;
            const double start = NowSeconds();
            buildIndex();
            while (s.sweepCursor < s.sweepOrder.size() && NowSeconds() - start < budget) {
                const int id = s.sweepOrder[s.sweepCursor++];
                auto it = indexById.find(id);
                if (it != indexById.end()) checkContent(e.sceneObjects[it->second]);
            }
            if (s.sweepCursor >= s.sweepOrder.size()) s.fullSweep = false;
        }

        if (!upserts.empty()) SendUpserts(e, upserts);

        // 4. Environment settings, twice a second.
        if (now - s.lastEnvironmentCheck >= 0.5) {
            s.lastEnvironmentCheck = now;
            const std::string env = EnvironmentText(e);
            const uint64_t h = Fnv1a(env);
            if (h != s.environmentHash) {
                s.environmentHash = h;
                Net::Writer w = BeginOp(SceneOp::kEnvironment, s.epoch);
                WriteBlob(w, env);
                Send(e, w);
            }
        }
    }

    // --- Applying remote changes ------------------------------------------------------

    template <typename Fn>
    static void ForEachUndoScene(Engine& e, Fn fn) {
        for (auto& snap : e.undoStack) {
            if (snap.kind == Engine::SceneSnapshot::Kind::Scene) fn(snap.objects);
        }
        for (auto& snap : e.redoStack) {
            if (snap.kind == Engine::SceneSnapshot::Kind::Scene) fn(snap.objects);
        }
    }

    static void AfterSceneEdit(Engine& e, bool skinned) {
        e.sceneObjectIndexById.clear();
        e.sceneObjectIndexData = nullptr;
        e.sceneObjectIndexCount = 0;
        e.markRuntimeScriptBindingsDirty();
        e.updateHierarchyWorldTransforms(true);
        if (skinned) e.rebuildSkeletalBindings();
        e.projectManager.currentProject.hasUnsavedChanges = true;
    }

    static bool DraggingLocally(Engine& e, int id) {
        if (!ImGuizmo::IsUsing()) return false;
        return std::find(e.selectedObjectIds.begin(), e.selectedObjectIds.end(), id) != e.selectedObjectIds.end();
    }

    static void ApplyUpserts(Engine& e, Net::Reader& r) {
        SceneSyncState& s = Sync();
        const uint32_t count = r.readUInt32();
        if (r.failed() || count > 1000000) return;
        std::unordered_map<int, size_t> indexById;
        indexById.reserve(e.sceneObjects.size());
        for (size_t i = 0; i < e.sceneObjects.size(); ++i) indexById[e.sceneObjects[i].id] = i;

        bool skinned = false;
        bool changed = false;
        for (uint32_t n = 0; n < count && !r.failed(); ++n) {
            std::string text;
            if (!ReadBlob(r, text)) break;
            std::vector<SceneObject> parsed;
            int ignoredNextId = 0;
            if (!SceneSerializer::readSceneText(text, parsed, ignoredNextId, nullptr, nullptr, true)) continue;
            for (SceneObject& obj : parsed) {
                auto it = indexById.find(obj.id);
                SceneObject* local = it != indexById.end() ? &e.sceneObjects[it->second] : nullptr;
                if (local && DraggingLocally(e, obj.id)) {
                    // Keep our drag; take the rest of their change.
                    obj.localPosition = local->localPosition;
                    obj.localRotation = local->localRotation;
                    obj.localScale = local->localScale;
                }
                // Reuse the loaded mesh when it did not change; load it otherwise. The sender's
                // transform wins over any root transform the model would apply on load.
                if (local && local->meshPath == obj.meshPath && local->renderType == obj.renderType &&
                    local->meshSourceIndex == obj.meshSourceIndex) {
                    obj.meshId = local->meshId;
                } else if (NeedsMesh(obj)) {
                    const glm::vec3 lp = obj.localPosition, lr = obj.localRotation, ls = obj.localScale;
                    const glm::vec3 wp = obj.position, wr = obj.rotation, ws = obj.scale;
                    const bool li = obj.localInitialized;
                    e.loadSceneObjectMesh(obj);
                    obj.localPosition = lp;
                    obj.localRotation = lr;
                    obj.localScale = ls;
                    obj.position = wp;
                    obj.rotation = wr;
                    obj.scale = ws;
                    obj.localInitialized = li;
                }
                skinned |= obj.hasSkeletalAnimation;
                // Terrain buffers are not in the text: loading reread them from the sidecar on
                // disk, which lags any unsaved sculpting. Keep ours; sculpts arrive as patches.
                if (local && local->hasTerrain && obj.hasTerrain && local->terrain.hasData() &&
                    local->terrain.resolution == obj.terrain.resolution &&
                    local->terrain.splatResolution == obj.terrain.splatResolution) {
                    obj.terrain.heights = local->terrain.heights;
                    obj.terrain.splat = local->terrain.splat;
                    obj.terrain.grassDensity = local->terrain.grassDensity;
                    obj.terrain.heightRevision = local->terrain.heightRevision;
                    obj.terrain.splatRevision = local->terrain.splatRevision;
                    obj.terrain.heightDirty = local->terrain.heightDirty;
                    obj.terrain.splatDirty = local->terrain.splatDirty;
                    obj.terrain.heightDirtyBase = local->terrain.heightDirtyBase;
                    obj.terrain.splatDirtyBase = local->terrain.splatDirtyBase;
                    obj.terrain.savedHeightRevision = local->terrain.savedHeightRevision;
                    obj.terrain.savedSplatRevision = local->terrain.savedSplatRevision;
                }

                const int id = obj.id;
                s.smoothing.erase(id);
                ForEachUndoScene(e, [&](std::vector<SceneObject>& objects) {
                    auto at = std::find_if(objects.begin(), objects.end(), [id](const SceneObject& o) { return o.id == id; });
                    if (at != objects.end()) *at = obj;
                    else objects.push_back(obj);
                });
                if (local) {
                    *local = std::move(obj);
                } else {
                    indexById[id] = e.sceneObjects.size();
                    e.sceneObjects.push_back(std::move(obj));
                }
                const SceneObject& applied = e.sceneObjects[indexById[id]];
                s.baselines[id] = MakeBaseline(applied, s.scratch);
                changed = true;
            }
        }
        if (changed) AfterSceneEdit(e, skinned);
    }

    static void ApplyDeletes(Engine& e, Net::Reader& r) {
        SceneSyncState& s = Sync();
        const uint32_t count = r.readUInt32();
        if (r.failed() || count > 1000000) return;
        std::unordered_set<int> ids;
        for (uint32_t n = 0; n < count && !r.failed(); ++n) ids.insert(r.readInt32());
        if (ids.empty()) return;
        auto doomed = [&ids](const SceneObject& o) { return ids.count(o.id) != 0; };
        const size_t before = e.sceneObjects.size();
        e.sceneObjects.erase(std::remove_if(e.sceneObjects.begin(), e.sceneObjects.end(), doomed), e.sceneObjects.end());
        ForEachUndoScene(e, [&](std::vector<SceneObject>& objects) {
            objects.erase(std::remove_if(objects.begin(), objects.end(), doomed), objects.end());
        });
        e.selectedObjectIds.erase(std::remove_if(e.selectedObjectIds.begin(), e.selectedObjectIds.end(),
                                                 [&ids](int id) { return ids.count(id) != 0; }),
                                  e.selectedObjectIds.end());
        if (ids.count(e.selectedObjectId)) {
            e.selectedObjectId = e.selectedObjectIds.empty() ? -1 : e.selectedObjectIds.back();
        }
        for (int id : ids) {
            s.baselines.erase(id);
            s.smoothing.erase(id);
        }
        if (e.sceneObjects.size() != before) AfterSceneEdit(e, false);
    }

    static void ApplyTransforms(Engine& e, Net::Reader& r) {
        SceneSyncState& s = Sync();
        const uint32_t count = r.readUInt32();
        if (r.failed() || count > 1000000) return;
        std::unordered_map<int, size_t> indexById;
        indexById.reserve(e.sceneObjects.size());
        for (size_t i = 0; i < e.sceneObjects.size(); ++i) indexById[e.sceneObjects[i].id] = i;

        bool changed = false;
        for (uint32_t n = 0; n < count && !r.failed(); ++n) {
            const int id = r.readInt32();
            const glm::vec3 lp = ReadVec3(r), lr = ReadVec3(r), ls = ReadVec3(r);
            if (r.failed()) break;
            auto it = indexById.find(id);
            if (it == indexById.end() || DraggingLocally(e, id)) continue;
            // Eased in by StepSmoothing; undo history and the baseline take the final pose.
            Smoothing& target = s.smoothing[id];
            target.position = lp;
            target.rotation = lr;
            target.scale = ls;
            ForEachUndoScene(e, [&](std::vector<SceneObject>& objects) {
                for (SceneObject& o : objects) {
                    if (o.id != id) continue;
                    o.localPosition = lp;
                    o.localRotation = lr;
                    o.localScale = ls;
                    o.localInitialized = true;
                    break;
                }
            });
            auto b = s.baselines.find(id);
            if (b != s.baselines.end()) {
                b->second.localPosition = lp;
                b->second.localRotation = lr;
                b->second.localScale = ls;
            }
            changed = true;
        }
        if (changed) e.projectManager.currentProject.hasUnsavedChanges = true;
    }

    static float WrapDegrees(float d) {
        // Values come from the network; a loop never ends for inf or huge
        // values, so guard non-finite input and wrap in one step.
        if (!std::isfinite(d)) return 0.0f;
        d = std::fmod(d, 360.0f);
        if (d > 180.0f) d -= 360.0f;
        else if (d < -180.0f) d += 360.0f;
        return d;
    }

    // Every frame: move eased objects a step toward their targets, snapping exactly onto
    // the target once close so the baseline matches and nothing is echoed back.
    static void StepSmoothing(Engine& e, double now) {
        SceneSyncState& s = Sync();
        const float dt = s.lastSmoothStep > 0.0 ? static_cast<float>(std::min(0.1, now - s.lastSmoothStep)) : 0.0f;
        s.lastSmoothStep = now;
        if (s.smoothing.empty()) return;
        const float blend = 1.0f - std::exp(-dt * 16.0f);
        bool moved = false;
        for (auto it = s.smoothing.begin(); it != s.smoothing.end();) {
            SceneObject* obj = e.findObjectById(it->first);
            if (!obj || DraggingLocally(e, it->first)) {
                it = s.smoothing.erase(it);
                continue;
            }
            const Smoothing& t = it->second;
            glm::vec3 rotDelta = t.rotation - obj->localRotation;
            for (int i = 0; i < 3; ++i) rotDelta[i] = WrapDegrees(rotDelta[i]);
            const bool close = glm::length(t.position - obj->localPosition) < 1e-4f &&
                               glm::length(rotDelta) < 1e-3f && glm::length(t.scale - obj->localScale) < 1e-4f;
            if (close || blend <= 0.0f) {
                if (close) {
                    obj->localPosition = t.position;
                    obj->localRotation = t.rotation;
                    obj->localScale = t.scale;
                    obj->localInitialized = true;
                    moved = true;
                    it = s.smoothing.erase(it);
                    continue;
                }
                ++it;
                continue;
            }
            obj->localPosition += (t.position - obj->localPosition) * blend;
            obj->localRotation += rotDelta * blend;
            obj->localScale += (t.scale - obj->localScale) * blend;
            obj->localInitialized = true;
            moved = true;
            ++it;
        }
        if (!moved) return;
        e.sceneObjectIndexById.clear();
        e.sceneObjectIndexData = nullptr;
        e.sceneObjectIndexCount = 0;
        e.updateHierarchyWorldTransforms(true);
    }

    static void ApplyEnabled(Engine& e, Net::Reader& r) {
        SceneSyncState& s = Sync();
        const uint32_t count = r.readUInt32();
        if (r.failed() || count > 1000000) return;
        bool changed = false;
        for (uint32_t n = 0; n < count && !r.failed(); ++n) {
            const int id = r.readInt32();
            const bool enabled = r.readUInt8() != 0;
            if (r.failed()) break;
            SceneObject* obj = e.findObjectById(id);
            if (!obj) continue;
            obj->enabled = enabled;
            ForEachUndoScene(e, [&](std::vector<SceneObject>& objects) {
                for (SceneObject& o : objects) {
                    if (o.id == id) {
                        o.enabled = enabled;
                        break;
                    }
                }
            });
            auto b = s.baselines.find(id);
            if (b != s.baselines.end()) b->second.enabled = enabled;
            changed = true;
        }
        if (!changed) return;
        // Children's effective state follows the parent; no reload, no re-parse.
        e.sceneObjectIndexById.clear();
        e.sceneObjectIndexData = nullptr;
        e.sceneObjectIndexCount = 0;
        e.updateHierarchyWorldTransforms(true);
        e.projectManager.currentProject.hasUnsavedChanges = true;
    }

    static void ApplyOp(Engine& e, const std::vector<uint8_t>& payload) {
        SceneSyncState& s = Sync();
        Net::Reader r(payload);
        const uint8_t op = r.readUInt8();
        const uint32_t epoch = r.readUInt32();
        if (r.failed() || epoch != s.epoch) return;  // made in another scene
        switch (op) {
            case SceneOp::kUpsert: ApplyUpserts(e, r); break;
            case SceneOp::kDelete: ApplyDeletes(e, r); break;
            case SceneOp::kTransforms: ApplyTransforms(e, r); break;
            case SceneOp::kTerrain: ApplyTerrain(e, r); break;
            case SceneOp::kEnabled: ApplyEnabled(e, r); break;
            case SceneOp::kEnvironment: ApplyEnvironment(e, r); break;
            default: break;
        }
    }

    // --- Snapshots --------------------------------------------------------------------

    static void RequestSnapshot(Engine& e, double now) {
        SceneSyncState& s = Sync();
        if (now - s.lastSnapshotRequest < 3.0) return;
        s.lastSnapshotRequest = now;
        s.awaitingSnapshot = true;
        s.ready = false;
        Net::Writer w = BeginOp(SceneOp::kRequestSnapshot, 0);
        Send(e, w, ModuNet::RelayTarget::Host);
    }

    // Joiner: replace the scene with the host's, through the normal deferred scene load so
    // meshes stream in over a few frames behind the loading screen.
    static void BeginSnapshotLoad(Engine& e, const std::vector<uint8_t>& payload) {
        SceneSyncState& s = Sync();
        Net::Reader r(payload);
        r.readUInt8();
        const uint32_t epoch = r.readUInt32();
        const std::string sceneName = r.readString();
        std::string text;
        if (r.failed() || !ReadBlob(r, text)) {
            e.addConsoleMessage("ModuNet: the host's scene arrived incomplete.", ConsoleMessageType::Error);
            return;
        }

        std::vector<SceneObject> objects;
        int nextId = 0;
        float timeOfDay = -1.0f;
        SkyboxSettings skybox;
        if (!SceneSerializer::readSceneText(text, objects, nextId, &timeOfDay, &skybox, true)) {
            e.addConsoleMessage("ModuNet: the host's scene could not be read.", ConsoleMessageType::Error);
            return;
        }

        // The host's scene replaces ours. Unsaved local edits would vanish with it, so they
        // go to a backup scene file first.
        const bool skipBackup = s.skipBackupOnce;
        s.skipBackupOnce = false;
        if (!skipBackup && e.projectManager.currentProject.hasUnsavedChanges && !e.sceneObjects.empty()) {
            std::string backup;
            const fs::path dir = e.projectManager.currentProject.projectPath / ".modunet" / "backups";
            const std::string stem = e.projectManager.currentProject.currentSceneName.empty()
                                         ? std::string("scene")
                                         : e.projectManager.currentProject.currentSceneName;
            const fs::path file = dir / (stem + "-" + std::to_string(static_cast<long long>(std::time(nullptr))) + ".scene");
            std::error_code ec;
            fs::create_directories(dir, ec);
            if (SceneSerializer::writeSceneText(backup, e.sceneObjects, e.nextObjectId, e.getSceneTimeOfDay(),
                                                e.getSceneSkyboxSettings())) {
                std::ofstream out(file, std::ios::binary | std::ios::trunc);
                out << backup;
                if (out) {
                    e.addConsoleMessage("ModuNet: your unsaved scene changes were backed up to " + file.string(),
                                        ConsoleMessageType::Warning);
                }
            }
        }

        e.sceneObjects.clear();
        e.clearSelection();
        e.nextObjectId = 0;
        e.undoStack.clear();
        e.redoStack.clear();

        e.sceneLoadInProgress = true;
        e.sceneLoadProgress = 0.0f;
        e.sceneLoadStatus = "Loading " + sceneName + " from the host...";
        e.sceneLoadSceneName = sceneName;
        e.sceneLoadObjects = std::move(objects);
        e.sceneLoadAssetIndices.clear();
        e.sceneLoadAssetsDone = 0;
        e.sceneLoadNextId = nextId;
        e.sceneLoadVersion = 28;  // flat text: local transforms are stored
        e.sceneLoadMetadata = SceneSerializer::Metadata{};
        e.sceneLoadMetadata.version = 29;
        e.sceneLoadMetadata.fileFormat = SceneSerializer::FileFormat::ModularNodes;
        e.sceneLoadMetadata.sourcePath = e.projectManager.currentProject.getSceneFilePath(sceneName);
        e.sceneLoadTimeOfDay = timeOfDay;
        e.sceneLoadSkyboxSettings = skybox;
        e.showLauncher = true;
        for (size_t i = 0; i < e.sceneLoadObjects.size(); ++i) {
            if (NeedsMesh(e.sceneLoadObjects[i])) e.sceneLoadAssetIndices.push_back(i);
        }

        s.loadingSnapshot = true;
        s.awaitingSnapshot = false;
        s.snapshotEpoch = epoch;
        s.sceneName = sceneName;
        if (e.sceneLoadAssetIndices.empty()) {
            e.sceneLoadProgress = 1.0f;
            e.finalizeDeferredSceneLoad();
        }
    }

    static void FinishSnapshotLoad(Engine& e) {
        SceneSyncState& s = Sync();
        s.loadingSnapshot = false;
        s.epoch = s.snapshotEpoch;
        s.lastSceneName = e.projectManager.currentProject.currentSceneName;
        s.switchSeen = e.sceneSwitchCounter;  // our own load is not a scene switch
        EnforceIdRange(e);
        RebuildBaselines(e);
        s.ready = true;
        e.addConsoleMessage("ModuNet: in sync with the host (" + s.sceneName + ").", ConsoleMessageType::Success);
        DrainPending(e);
    }

    static void DrainPending(Engine& e) {
        SceneSyncState& s = Sync();
        while (!s.pending.empty() && s.ready && !e.isPlaying && !e.sceneLoadInProgress) {
            PendingOp op = std::move(s.pending.front());
            s.pending.pop_front();
            ApplyOp(e, op.payload);
        }
    }

    // --- Lifecycle --------------------------------------------------------------------

    static void Reset(Engine& e) {
        SceneSyncState& s = Sync();
        if (!s.session.empty()) RestoreIdCounter(e);
        s = SceneSyncState();
    }

    static void Update(Engine& e) {
        SceneSyncState& s = Sync();
        if (!e.moduNet.inSession()) {
            // A dropped connection that will rejoin this session keeps everything: baselines,
            // epoch, id range. Local edits made meanwhile are found and sent after the rejoin.
            if (!s.session.empty() && e.moduNet.rejoinTarget() != s.session) Reset(e);
            return;
        }
        const double now = NowSeconds();

        // Back in the same session after a drop.
        if (s.session == e.moduNet.session() && s.generation != e.moduNet.sessionGeneration()) {
            s.generation = e.moduNet.sessionGeneration();
            if (!e.moduNet.isHost() && s.ready && !e.isPlaying && !e.sceneLoadInProgress &&
                !e.moduNet.lastJoinResumed()) {
                // Others kept editing while we were away. Send what we changed, then take the
                // host's scene (which by then includes it) instead of guessing what we missed.
                Scan(e, now, true);
                s.skipBackupOnce = true;
                s.lastSnapshotRequest = -100.0;
                RequestSnapshot(e, now);
            }
        }

        // Entering a session.
        if (s.session != e.moduNet.session()) {
            Reset(e);
            s.session = e.moduNet.session();
            s.generation = e.moduNet.sessionGeneration();
            s.wasLoading = e.sceneLoadInProgress;
            s.lastSceneName = e.projectManager.currentProject.currentSceneName;
            s.switchSeen = e.sceneSwitchCounter;
            if (e.moduNet.isHost()) {
                s.epoch = 1;
                EnforceIdRange(e);
                RebuildBaselines(e);
                s.ready = true;
            } else {
                RequestSnapshot(e, now);
            }
        }

        // Scene loads: ours finishing, or someone switching scenes.
        // (A snapshot with no meshes to load finishes inside BeginSnapshotLoad, so the end of
        // our load is a state, not an edge. Runtime scene switches in play mode are ignored.)
        const bool loading = e.sceneLoadInProgress;
        s.wasLoading = loading;
        if (s.loadingSnapshot) {
            if (!loading) FinishSnapshotLoad(e);
        } else if (!loading && !e.isPlaying && s.switchSeen != e.sceneSwitchCounter) {
            // A different scene was opened. (Saving rewrites the scene name too, so the name
            // is no signal; this counter moves only on real switches.)
            s.switchSeen = e.sceneSwitchCounter;
            s.lastSceneName = e.projectManager.currentProject.currentSceneName;
            if (e.moduNet.isHost()) {
                // The host opened another scene: everyone follows.
                ++s.epoch;
                EnforceIdRange(e);
                RebuildBaselines(e);
                s.ready = true;
                SendSnapshot(e, ModuNet::RelayTarget::Others, ModuNet::kInvalidClientId);
            } else {
                // A joiner works in the host's scene; opening another one pulls it back.
                s.ready = false;
                s.lastSnapshotRequest = -100.0;
                RequestSnapshot(e, now);
            }
        }

        if (loading) return;

        // A snapshot that arrived during play mode or a load.
        if (!s.deferredSnapshot.empty() && !e.isPlaying) {
            std::vector<uint8_t> snapshot;
            snapshot.swap(s.deferredSnapshot);
            BeginSnapshotLoad(e, snapshot);
            return;
        }
        if (s.awaitingSnapshot && now - s.lastSnapshotRequest > 10.0) RequestSnapshot(e, now);  // host missed it

        // Joiners whose file transfer has finished get their scene now (files first, so the
        // meshes and textures the scene refers to are on their disk when it loads).
        if (e.moduNet.isHost() && s.ready && !s.snapshotRequests.empty()) {
            std::vector<ModuNet::ClientId> waiting;
            waiting.swap(s.snapshotRequests);
            for (ModuNet::ClientId id : waiting) {
                if (e.moduNetFilesPendingFor(id)) s.snapshotRequests.push_back(id);
                else SendSnapshot(e, ModuNet::RelayTarget::Client, id);
            }
        }

        if (!s.ready || e.isPlaying) return;
        EnforceIdRange(e);
        DrainPending(e);
        StepSmoothing(e, now);
        // While the host is away nothing is sent, so nobody misses anything; local edits are
        // picked up by the scan once it is back.
        if (e.moduNet.hostAway() && !e.moduNet.isHost()) return;
        Scan(e, now);
    }

    static void Handle(Engine& e, ModuNet::ClientId from, const std::vector<uint8_t>& payload) {
        SceneSyncState& s = Sync();
        if (payload.size() < 5 || s.session.empty()) return;
        const uint8_t op = payload[0];

        if (op == SceneOp::kRequestSnapshot) {
            if (!e.moduNet.isHost()) return;
            if (s.ready && !e.moduNetFilesPendingFor(from)) {
                SendSnapshot(e, ModuNet::RelayTarget::Client, from);
            } else if (std::find(s.snapshotRequests.begin(), s.snapshotRequests.end(), from) ==
                       s.snapshotRequests.end()) {
                s.snapshotRequests.push_back(from);
            }
            return;
        }
        if (op == SceneOp::kSnapshot) {
            if (e.moduNet.isHost() || from != e.moduNet.sessionHostId()) return;
            if (e.isPlaying || e.sceneLoadInProgress) {
                s.deferredSnapshot = payload;
                s.deferredSnapshotFrom = from;
                return;
            }
            // Ops buffered so far either predate this snapshot (harmless to replay) or
            // follow it; keep them for after the load.
            BeginSnapshotLoad(e, payload);
            return;
        }

        // A member in play mode is editing runtime state; none of it belongs in the scene.
        if (const ModuNet::Client::RemoteMember* m = e.moduNet.findMember(from)) {
            if (m->hasPresence && m->presence.action == ModuNet::Action::Playing) return;
        }

        if (!s.ready || e.isPlaying || e.sceneLoadInProgress) {
            if (s.pending.size() >= kMaxPendingOps) {
                // Too far behind to catch up op by op: start over from a fresh snapshot.
                s.pending.clear();
                if (!e.moduNet.isHost()) {
                    s.lastSnapshotRequest = -100.0;
                    RequestSnapshot(e, NowSeconds());
                }
                return;
            }
            PendingOp pending;
            pending.from = from;
            pending.payload = payload;
            s.pending.push_back(std::move(pending));
            return;
        }
        ApplyOp(e, payload);
    }
};

void Engine::updateModuNetSceneSync() { ModuNetSceneSyncAccess::Update(*this); }

void Engine::handleModuNetSceneOps(ModuNet::ClientId from, const std::vector<uint8_t>& payload) {
    ModuNetSceneSyncAccess::Handle(*this, from, payload);
}

void Engine::resetModuNetSceneSync() { ModuNetSceneSyncAccess::Reset(*this); }

#endif  // !MODULARITY_RUNTIME_ONLY
