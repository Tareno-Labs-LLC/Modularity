#include "WorldStreamer.h"

#include "../IPhysicsBackend.h"
#include "../InstancerRuntime.h"
#include "../../include/Platform/AssetSource.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <sstream>
#include <unordered_set>

namespace World {
namespace {
using Clock = std::chrono::steady_clock;
constexpr int kBaseObjectId = 1900000000;   // streamed tiles live far above any scene object id
constexpr int kSlotCapacity = 1100;
std::atomic<uint64_t> nextGridVersion{1};
}  // namespace

Streamer::Streamer() = default;
Streamer::~Streamer() { shutdown(); }

void Streamer::tileRect(const Key& k, double& x0, double& z0, double& x1, double& z1) {
    const double s = tileSize(k.level);
    x0 = k.ix * s;
    z0 = k.iz * s;
    x1 = x0 + s;
    z1 = z0 + s;
}

double Streamer::distanceToRect(const glm::dvec3& p, double x0, double z0, double x1, double z1) const {
    const double dx = std::max({x0 - p.x, 0.0, p.x - x1});
    const double dz = std::max({z0 - p.z, 0.0, p.z - z1});
    // Flying high lowers the detail the ground needs: the vertical offset above ~60 m counts at half weight.
    const double dy = std::max(0.0, p.y - 60.0) * 0.5;
    return std::sqrt(dx * dx + dz * dz + dy * dy);
}

bool Streamer::tileIsOpenOcean(const Key& k) const {
    if (!mGenerator || k.level < 2) return false;
    double x0, z0, x1, z1;
    tileRect(k, x0, z0, x1, z1);
    const double s = x1 - x0;
    const double xs[3] = {x0, 0.5 * (x0 + x1), x1};
    const double zs[3] = {z0, 0.5 * (z0 + z1), z1};
    for (double x : xs)
        for (double z : zs)
            if (mGenerator->CoastDistance(x, z) > -(s + 800.0)) return false;
    return true;
}

// ---- configuration -----------------------------------------------------------------------------------
bool Streamer::configure(const WorldComponent& cfg) {
    const bool layoutChanged = !mConfigured || cfg.definitionPath != mConfig.definitionPath ||
        cfg.fineResolution != mConfig.fineResolution || cfg.workerThreads != mConfig.workerThreads ||
        cfg.overrideMall != mConfig.overrideMall || (cfg.overrideMall && (cfg.mallCenter != mConfig.mallCenter ||
        cfg.mallHalfSize != mConfig.mallHalfSize || cfg.mallRotationDegrees != mConfig.mallRotationDegrees));
    if (!layoutChanged) {
        if (!mGenerator) return false;
        // Soft settings only: apply layers to live tiles when they changed.
        bool layersChanged = false;
        for (int i = 0; i < 4; ++i) {
            const TerrainLayer& a = mConfig.layers[i];
            const TerrainLayer& b = cfg.layers[i];
            if (a.albedoPath != b.albedoPath || a.normalPath != b.normalPath || a.tiling != b.tiling ||
                a.normalStrength != b.normalStrength || a.tint != b.tint) layersChanged = true;
        }
        if (cfg.viewDistance != mConfig.viewDistance || cfg.splitFactor != mConfig.splitFactor)
            mLastSelectFocus = glm::dvec3(1.0e18, 0.0, 0.0);
        mConfig = cfg;
        if (layersChanged) {
            for (SceneObject& o : mObjects)
                for (int i = 0; i < 4; ++i) o.terrain.layers[i] = cfg.layers[i];
        }
        return true;
    }

    shutdown();
    mConfig = cfg;
    mConfigured = true;
    Definition def;
    std::string error;
    bool loaded = false;
    if (!cfg.definitionPath.empty()) {
        const std::vector<uint8_t> bytes = Modularity::Platform::GetAssetSource().ReadAll(cfg.definitionPath);
        if (!bytes.empty()) {
            try {
                loaded = Parse(std::string(bytes.begin(), bytes.end()), def, &error);
            } catch (const std::exception& e) {
                error = e.what();
            }
        } else {
            error = "could not read " + cfg.definitionPath;
        }
    } else {
        error = "no definition path";
    }
    if (!loaded) {
        std::fprintf(stderr, "[World] '%s': %s\n", cfg.definitionPath.c_str(), error.c_str());
        return false;
    }
    if (cfg.overrideMall) {
        for (Reservation& r : def.reservations) {
            if (r.id == "mall") {
                r.center = {cfg.mallCenter.x, cfg.mallCenter.y};
                r.halfSize = {cfg.mallHalfSize.x, cfg.mallHalfSize.y};
                r.rotationDegrees = cfg.mallRotationDegrees;
            }
        }
    }

    mTileRes = cfg.fineResolution;
    mGenerator.reset(new Generator(def));
    mLastSelectFocus = glm::dvec3(1.0e18, 0.0, 0.0);

    if (mObjects.empty()) {
        mObjects.reserve(kSlotCapacity);
        for (int i = 0; i < kSlotCapacity; ++i) {
            mObjects.emplace_back("World Tile", ObjectType::Empty, kBaseObjectId + i);
            mObjects.back().hasTerrain = true;
            mObjects.back().terrain.enabled = false;
        }
    }
    mFreeSlots.clear();
    for (int i = kSlotCapacity - 1; i >= 0; --i) mFreeSlots.push_back(i);
    startWorkers(std::max(1, cfg.workerThreads));
    std::fprintf(stderr, "[World] '%s' loaded: seed %u, footprint %.0f x %.0f m, %zu regions, %zu reservations\n",
                 cfg.definitionPath.c_str(), def.seed, def.footprintWidth(), def.footprintDepth(), def.regions.size(),
                 def.reservations.size());
    return true;
}

void Streamer::invalidateAll() {
    for (auto& kv : mTiles) {
        if (kv.second.slot >= 0) {
            mObjects[static_cast<size_t>(kv.second.slot)].terrain.enabled = false;
        }
    }
    // Colliders are released on the next update (collider flags are cleared by freeing slots there).
    mPendingInvalidate = true;
    mLastSelectFocus = glm::dvec3(1.0e18, 0.0, 0.0);
}

void Streamer::shutdown() {
    stopWorkers();
    waitOceanJobs();
    mNearGrid.reset();
    mFarGrid.reset();
    for (const auto& entry : mTiles) freeSlot(entry.second.slot, mPhysics);
    mTiles.clear();
    mDesired.clear();
    mGenerator.reset();
    mQueue.clear();
    mResults.clear();
    mConfigured = false;
    mPendingInvalidate = false;
    mHavePhysicsEpoch = false;
    mPhysics = nullptr;
    mSpeed = 0.0;
    mLastUpdateTime = 0.0;
    mBuildNanos = 0;
    mBuildCount = 0;
    mStats = StreamerStats();
}

// ---- workers ------------------------------------------------------------------------------------------
void Streamer::startWorkers(int count) {
    mStop = false;
    for (int i = 0; i < count; ++i) mWorkers.emplace_back([this] { workerMain(); });
}

void Streamer::stopWorkers() {
    {
        std::lock_guard<std::mutex> lock(mMutex);
        mStop = true;
    }
    mWake.notify_all();
    for (std::thread& t : mWorkers)
        if (t.joinable()) t.join();
    mWorkers.clear();
    std::lock_guard<std::mutex> lock(mMutex);
    mInFlight.clear();
}

void Streamer::workerMain() {
    for (;;) {
        Job job;
        uint64_t generation = 0;
        const Generator* gen = nullptr;
        int res = 129;
        {
            std::unique_lock<std::mutex> lock(mMutex);
            mWake.wait(lock, [this] { return mStop.load() || !mQueue.empty(); });
            if (mStop) return;
            size_t best = 0;
            for (size_t i = 1; i < mQueue.size(); ++i)
                if (mQueue[i].priority < mQueue[best].priority) best = i;
            job = mQueue[best];
            mQueue[best] = mQueue.back();
            mQueue.pop_back();
            mInFlight.insert(job.key);
            generation = mGeneration;
            gen = mGenerator.get();
            res = mTileRes.load();
        }
        std::vector<VegetationProto> kinds;
        PropsSettings vegSettings;
        {
            std::lock_guard<std::mutex> lock(mMutex);
            kinds = mVegKinds;
            vegSettings = mVegSettings;
        }
        Result r;
        r.key = job.key;
        r.generation = generation;
        const auto t0 = Clock::now();
        double x0, z0, x1, z1;
        tileRect(job.key, x0, z0, x1, z1);
        // Splat detail: 1 m texels on the finest level, never fewer than 128 per tile.
        const int splatRes = job.key.level == 0 ? 256 : 128;
        BuildTile(*gen, 0.5 * (x0 + x1), 0.5 * (z0 + z1), x1 - x0, res, splatRes, r.data);
        if (!kinds.empty()) GenerateTileProps(*gen, r.data, res, 0.5 * (x0 + x1), 0.5 * (z0 + z1), x1 - x0, job.key.level, kinds, vegSettings, r.props);
        r.ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
        mBuildNanos += static_cast<uint64_t>(r.ms * 1.0e6);
        ++mBuildCount;
        {
            std::lock_guard<std::mutex> lock(mMutex);
            // The key stays in mInFlight until integrate() takes the result, so select()
            // does not queue a second build of a tile whose result is already waiting.
            mResults.push_back(std::move(r));
        }
    }
}

// ---- selection ----------------------------------------------------------------------------------------
void Streamer::visit(const Key& k, const glm::dvec3& focus, std::vector<Key>& out) {
    double x0, z0, x1, z1;
    tileRect(k, x0, z0, x1, z1);
    const double dist = distanceToRect(focus, x0, z0, x1, z1);
    if (dist > mConfig.viewDistance) return;
    if (tileIsOpenOcean(k)) return;
    const double size = x1 - x0;
    if (k.level > 0 && dist < mConfig.splitFactor * size) {
        for (int dz = 0; dz < 2; ++dz)
            for (int dx = 0; dx < 2; ++dx) visit(Key{k.level - 1, k.ix * 2 + dx, k.iz * 2 + dz}, focus, out);
        return;
    }
    out.push_back(k);
}

void Streamer::select(const glm::dvec3& focus) {
    const auto t0 = Clock::now();
    mDesired.clear();
    const double rootSize = tileSize(kMaxLevel);
    const double view = mConfig.viewDistance;
    const int ix0 = static_cast<int>(std::floor((focus.x - view) / rootSize));
    const int ix1 = static_cast<int>(std::floor((focus.x + view) / rootSize));
    const int iz0 = static_cast<int>(std::floor((focus.z - view) / rootSize));
    const int iz1 = static_cast<int>(std::floor((focus.z + view) / rootSize));
    for (int iz = iz0; iz <= iz1; ++iz)
        for (int ix = ix0; ix <= ix1; ++ix) visit(Key{kMaxLevel, ix, iz}, focus, mDesired);

    // Flight-aware prefetch: when the viewer is fast, also want the tiles around where it will be in
    // `predictSeconds` (clamped), so detail is built before it arrives. Union with the current set.
    if (mPredictSeconds > 0.0 && mSpeed > 25.0) {
        const double lead = std::min(mSpeed * mPredictSeconds, 3000.0);
        const glm::dvec3 ahead = focus + mVelocityDir * lead;
        std::unordered_set<Key, KeyHash> have(mDesired.begin(), mDesired.end());
        std::vector<Key> extra;
        const int jx0 = static_cast<int>(std::floor((ahead.x - view) / rootSize)), jx1 = static_cast<int>(std::floor((ahead.x + view) / rootSize));
        const int jz0 = static_cast<int>(std::floor((ahead.z - view) / rootSize)), jz1 = static_cast<int>(std::floor((ahead.z + view) / rootSize));
        for (int iz = jz0; iz <= jz1; ++iz)
            for (int ix = jx0; ix <= jx1; ++ix) visit(Key{kMaxLevel, ix, iz}, ahead, extra);
        // Only the fine tiles (levels 0-2) of the prediction are worth building early; coarse ones come with the view.
        for (const Key& k : extra)
            if (k.level <= 2 && have.insert(k).second) mDesired.push_back(k);
    }

    ++mFrame;
    std::unordered_set<Key, KeyHash> wanted;
    wanted.reserve(mDesired.size() * 2);
    for (const Key& k : mDesired) wanted.insert(k);

    std::lock_guard<std::mutex> lock(mMutex);
    mQueue.clear();
    for (const Key& k : mDesired) {
        auto it = mTiles.find(k);
        double x0, z0, x1, z1;
        tileRect(k, x0, z0, x1, z1);
        const float dist = static_cast<float>(distanceToRect(focus, x0, z0, x1, z1));
        if (it == mTiles.end()) {
            Tile t;
            t.priority = dist;
            t.lastWanted = mFrame;
            mTiles.emplace(k, t);
            it = mTiles.find(k);
        }
        it->second.lastWanted = mFrame;
        it->second.priority = dist;
        if (it->second.state != State::Ready && mInFlight.count(k) == 0) {
            // Nearest tiles first; finer tiles break ties so the ground under the viewer wins.
            mQueue.push_back(Job{k, dist + static_cast<float>(k.level) * 0.01f});
        }
    }
    // Cancel obsolete requests: tiles that were queued, are no longer wanted and are not being built.
    for (auto it = mTiles.begin(); it != mTiles.end();) {
        if (it->second.state != State::Ready && wanted.count(it->first) == 0 && mInFlight.count(it->first) == 0)
            it = mTiles.erase(it);
        else
            ++it;
    }
    if (!mQueue.empty()) mWake.notify_all();
    mStats.selectMs = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
}

// ---- integration --------------------------------------------------------------------------------------
int Streamer::allocSlot() {
    if (mFreeSlots.empty()) return -1;
    const int s = mFreeSlots.back();
    mFreeSlots.pop_back();
    return s;
}

void Streamer::freeSlot(int slot, IPhysicsBackend* physics) {
    if (slot < 0) return;
    SceneObject& o = mObjects[static_cast<size_t>(slot)];
    if (physics) physics->removeStreamedTerrain(o.id);
    o.terrain.enabled = false;
    o.terrain.heights.reset();
    o.terrain.splat.reset();
    o.hasInstancer = false;
    o.instancer.instances.reset();
    o.terrain.billboards.reset();
    o.terrain.billboardRevision = TerrainComponent::NextRevision();
    mFreeSlots.push_back(slot);
}

void Streamer::fillObject(SceneObject& obj, const Key& k, TileData&& data, PropsOutput&& props, int slot) {
    (void)slot;
    double x0, z0, x1, z1;
    tileRect(k, x0, z0, x1, z1);
    const double size = x1 - x0;
    const int res = mConfig.fineResolution;
    obj.enabled = true;
    obj.hierarchyEnabled = true;
    obj.name = "World Tile L" + std::to_string(k.level) + " " + std::to_string(k.ix) + "," + std::to_string(k.iz);
    obj.position = glm::vec3(static_cast<float>(0.5 * (x0 + x1)), 0.0f, static_cast<float>(0.5 * (z0 + z1)));
    obj.rotation = glm::vec3(0.0f);
    obj.scale = glm::vec3(1.0f);
    TerrainComponent& t = obj.terrain;
    t.enabled = false;                       // visibility pass turns it on
    t.size = static_cast<float>(size);
    t.resolution = res;
    t.splatResolution = k.level == 0 ? 256 : 128;
    t.heightOffset = data.minHeight;
    t.heightScale = std::max(1.0f, data.maxHeight - data.minHeight);
    t.castShadows = k.level <= 1;
    t.collision = k.level == 0;
    t.lodDistance = static_cast<float>(std::max(150.0, size * 0.6));
    t.grassEnabled = k.level == 0;
    t.grassDistance = mConfig.grassDistance;
    t.grassDensityScale = mConfig.grassDensityScale;
    t.grassBaseColor = mConfig.grassBaseColor;
    t.grassTipColor = mConfig.grassTipColor;
    t.grassDryColor = mConfig.grassDryColor;
    t.waterEnabled = false;
    t.ponds.clear();
    t.clearings.clear();
    for (int i = 0; i < 4; ++i) t.layers[i] = mConfig.layers[i];
    if (mConfig.showTileBounds) {
        static const glm::vec3 kLevelTint[6] = {{1, 1, 1}, {1, 0.4f, 0.4f}, {0.4f, 1, 0.4f}, {0.4f, 0.4f, 1}, {1, 1, 0.3f}, {1, 0.3f, 1}};
        for (int i = 0; i < 4; ++i) t.layers[i].tint = kLevelTint[std::min(k.level, 5)];
    }
    t.heights = std::make_shared<std::vector<float>>(std::move(data.heights));
    t.splat = std::make_shared<std::vector<uint8_t>>(std::move(data.splat));
    t.grassDensity.reset();
    t.markAllChanged();
    t.savedHeightRevision = t.heightRevision;   // never a candidate for the sidecar writer
    t.savedSplatRevision = t.splatRevision;
    t.dataPath.clear();
    // Mesh props ride on the same object (an Instancer component drawn by the normal instancer path); impostor
    // trees are a compact buffer on the terrain component (RenderBillboards.cpp).
    if (!props.instances.empty()) {
        std::lock_guard<std::mutex> lock(mMutex);
        obj.hasInstancer = true;
        obj.instancer.enabled = true;
        obj.instancer.prototypes = mVegPrototypes;
        obj.instancer.setInstances(std::move(props.instances));
    } else {
        obj.hasInstancer = false;
        obj.instancer.instances.reset();
        obj.instancer.touch();
    }
    if (!props.billboards.empty()) {
        t.billboards = std::make_shared<const std::vector<BillboardInstance>>(std::move(props.billboards));
    } else {
        t.billboards.reset();
    }
    t.billboardRevision = TerrainComponent::NextRevision();
}

void Streamer::integrate(int budget) {
    int done = 0;
    while (done < budget) {
        Result r;
        {
            std::lock_guard<std::mutex> lock(mMutex);
            if (mResults.empty()) break;
            r = std::move(mResults.front());
            mResults.pop_front();
            mInFlight.erase(r.key);
        }
        if (r.generation != mGeneration) {
            // Selection may have skipped this tile while an old job still held it.
            mLastSelectFocus = glm::dvec3(1.0e18, 0.0, 0.0);
            continue;
        }
        auto it = mTiles.find(r.key);
        if (it == mTiles.end() || it->second.state == State::Ready) continue;
        int slot = allocSlot();
        if (slot < 0) {
            evictOne(mPhysics);
            slot = allocSlot();
            if (slot < 0) {
                std::lock_guard<std::mutex> lock(mMutex);
                mInFlight.insert(r.key);
                mResults.push_front(std::move(r));
                break;
            }
        }
        fillObject(mObjects[static_cast<size_t>(slot)], r.key, std::move(r.data), std::move(r.props), slot);
        it->second.slot = slot;
        it->second.state = State::Ready;
        ++mStats.tilesBuilt;
        ++done;
    }
    mStats.integratedThisFrame = done;
}

bool Streamer::evictOne(IPhysicsBackend* physics) {
    // Oldest hidden tile that is not wanted right now.
    Key victim;
    uint64_t oldest = ~0ULL;
    bool found = false;
    for (const auto& kv : mTiles) {
        const Tile& t = kv.second;
        if (t.state != State::Ready || t.visible || t.lastWanted == mFrame) continue;
        if (t.lastWanted < oldest) { oldest = t.lastWanted; victim = kv.first; found = true; }
    }
    if (!found) return false;
    Tile& t = mTiles[victim];
    freeSlot(t.slot, physics);
    mTiles.erase(victim);
    ++mStats.tilesEvicted;
    return true;
}

void Streamer::updateVisibility(const glm::dvec3& focus, bool wantCollision, IPhysicsBackend* physics) {
    std::unordered_set<Key, KeyHash> wanted;
    wanted.reserve(mDesired.size() * 2);
    for (const Key& k : mDesired) wanted.insert(k);

    struct Rect { double x0, z0, x1, z1; };
    std::vector<Rect> missing;
    for (const Key& k : mDesired) {
        auto it = mTiles.find(k);
        if (it == mTiles.end() || it->second.state != State::Ready) {
            Rect r;
            tileRect(k, r.x0, r.z0, r.x1, r.z1);
            missing.push_back(r);
        }
    }

    int visible = 0, ready = 0, collisionTiles = 0;
    size_t instanceTotal = 0, billboardTotal = 0;
    int levelCounts[8] = {0};
    size_t bytes = 0;
    for (auto& kv : mTiles) {
        Tile& t = kv.second;
        if (t.state != State::Ready) continue;
        ++ready;
        SceneObject& obj = mObjects[static_cast<size_t>(t.slot)];
        bool show = wanted.count(kv.first) != 0;
        bool fallback = false;
        if (!show && !missing.empty()) {
            Rect r;
            tileRect(kv.first, r.x0, r.z0, r.x1, r.z1);
            for (const Rect& m : missing) {
                if (m.x0 < r.x1 && m.x1 > r.x0 && m.z0 < r.z1 && m.z1 > r.z0) { show = true; fallback = true; break; }
            }
        }
        t.visible = show;
        t.fallback = fallback;
        obj.terrain.enabled = show;
        obj.instancer.enabled = show && !fallback;
        if (show && obj.hasInstancer && obj.instancer.instances) instanceTotal += obj.instancer.instances->size();
        if (show && obj.terrain.billboards) billboardTotal += obj.terrain.billboards->size();
        obj.position.y = fallback ? -0.35f * static_cast<float>(kv.first.level + 1) : 0.0f;
        bytes += (obj.terrain.heights ? obj.terrain.heights->size() * sizeof(float) : 0) +
                 (obj.terrain.splat ? obj.terrain.splat->size() : 0);
        if (show) {
            ++visible;
            if (kv.first.level < 8) ++levelCounts[kv.first.level];
        }

        // Collision: finest tiles near the viewer, with hysteresis, independent of render distance.
        if (kv.first.level == 0) {
            double x0, z0, x1, z1;
            tileRect(kv.first, x0, z0, x1, z1);
            const double dx = std::max({x0 - focus.x, 0.0, focus.x - x1});
            const double dz = std::max({z0 - focus.z, 0.0, focus.z - z1});
            const double dist = std::sqrt(dx * dx + dz * dz);
            if (t.collider && (!wantCollision || dist > mConfig.collisionDistance * 1.3 || fallback)) {
                if (physics) physics->removeStreamedTerrain(obj.id);
                t.collider = false;
            }
            if (!t.collider && wantCollision && physics && show && !fallback && dist <= mConfig.collisionDistance &&
                mCollidersAddedThisFrame < 2 && countColliders() < mConfig.maxCollisionTiles) {
                obj.terrain.enabled = true;
                t.collider = physics->addStreamedTerrain(obj);
                ++mCollidersAddedThisFrame;
            }
        }
        if (t.collider) ++collisionTiles;
    }
    mStats.visibleTiles = visible;
    mStats.readyTiles = ready;
    mStats.pendingTiles = static_cast<int>(missing.size());
    mStats.collisionTiles = collisionTiles;
    mStats.tileMemoryBytes = bytes;
    mStats.instances = instanceTotal;
    mStats.billboards = billboardTotal;
    for (int i = 0; i < 8; ++i) mStats.levelCounts[i] = levelCounts[i];

    // Keep the hidden cache bounded.
    int hidden = 0;
    for (const auto& kv : mTiles)
        if (kv.second.state == State::Ready && !kv.second.visible) ++hidden;
    while (hidden > mConfig.tileCacheSize && evictOne(physics)) --hidden;
}

int Streamer::countColliders() const {
    int n = 0;
    for (const auto& kv : mTiles) n += kv.second.collider ? 1 : 0;
    return n;
}

void Streamer::setVegetation(const std::vector<InstancerPrototype>& prototypes, const std::vector<VegetationProto>& kinds, const PropsSettings& settings) {
    uint64_t h = InstancerRuntime::HashPrototypes(prototypes) ^ (static_cast<uint64_t>(kinds.size()) << 48) ^
                 static_cast<uint64_t>(settings.density * 1000.0f) ^ (static_cast<uint64_t>(settings.maxTreesPerHectare) << 20) ^
                 (static_cast<uint64_t>(settings.maxBillboardLevel) << 40);
    for (const VegetationProto& k : kinds)
        h = h * 1099511628211ULL + static_cast<uint64_t>(k.kind) * 31u + static_cast<uint64_t>(k.weight * 100.0f) + static_cast<uint64_t>(k.billboardType + 2) * 7u;
    {
        std::lock_guard<std::mutex> lock(mMutex);
        if (h == mVegHash) return;
        mVegHash = h;
        mVegPrototypes = prototypes;
        mVegKinds = kinds;
        mVegSettings = settings;
    }
    if (mGenerator) invalidateAll();
}

void Streamer::waitOceanJobs() {
    if (mNearJob.valid()) mNearJob.wait();
    if (mFarJob.valid()) mFarJob.wait();
    mNearJob = std::future<std::shared_ptr<const HeightGrid>>();
    mFarJob = std::future<std::shared_ptr<const HeightGrid>>();
}

std::shared_ptr<const HeightGrid> Streamer::bakeGrid(double cx, double cz, double size, int res) {
    auto grid = std::make_shared<HeightGrid>();
    grid->x0 = cx - size * 0.5;
    grid->z0 = cz - size * 0.5;
    grid->size = size;
    grid->res = res;
    grid->heights.resize(static_cast<size_t>(res) * static_cast<size_t>(res));
    const double step = size / static_cast<double>(res - 1);
    const Generator* gen = mGenerator.get();
    for (int j = 0; j < res; ++j)
        for (int i = 0; i < res; ++i)
            grid->heights[static_cast<size_t>(j) * res + i] = static_cast<float>(gen->Height(grid->x0 + i * step, grid->z0 + j * step));
    grid->version = nextGridVersion++;
    return grid;
}

void Streamer::updateOceanGrids(const glm::dvec3& focus) {
    using namespace std::chrono_literals;
    if (mFarJob.valid() && mFarJob.wait_for(0s) == std::future_status::ready) mFarGrid = mFarJob.get();
    if (mNearJob.valid() && mNearJob.wait_for(0s) == std::future_status::ready) mNearGrid = mNearJob.get();
    const Definition& def = mGenerator->definition();
    if (!mFarGrid && !mFarJob.valid()) {
        const double cx = 0.5 * (def.boundsMin.x + def.boundsMax.x), cz = 0.5 * (def.boundsMin.z + def.boundsMax.z);
        const double size = std::max(def.footprintWidth(), def.footprintDepth()) * 1.6;
        mFarJob = std::async(std::launch::async, [this, cx, cz, size] { return bakeGrid(cx, cz, size, 1024); });
    }
    if (!mNearJob.valid()) {
        const double snap = 256.0;
        const double cx = std::floor(focus.x / snap) * snap, cz = std::floor(focus.z / snap) * snap;
        bool need = !mNearGrid;
        if (mNearGrid) {
            const double gx = mNearGrid->x0 + mNearGrid->size * 0.5, gz = mNearGrid->z0 + mNearGrid->size * 0.5;
            need = std::max(std::abs(focus.x - gx), std::abs(focus.z - gz)) > mNearGrid->size * 0.25;
        }
        if (need) mNearJob = std::async(std::launch::async, [this, cx, cz] { return bakeGrid(cx, cz, 2048.0, 513); });
    }
}

void Streamer::update(const glm::dvec3& focus, bool wantCollision, IPhysicsBackend* physics) {
    if (!mGenerator) return;
    mPhysics = physics;
    mFocus = focus;
    mWantCollision = wantCollision;
    mCollidersAddedThisFrame = 0;

    // Play start / stop rebuilds every physics body: re-register colliders from scratch.
    if (physics) {
        const uint32_t epoch = physics->playEpoch();
        if (!mHavePhysicsEpoch || epoch != mPhysicsEpoch) {
            mPhysicsEpoch = epoch;
            mHavePhysicsEpoch = true;
            for (auto& kv : mTiles) kv.second.collider = false;
        }
    }
    if (mPendingInvalidate) {
        mPendingInvalidate = false;
        for (auto& kv : mTiles) freeSlot(kv.second.slot, physics);
        mTiles.clear();
        mDesired.clear();
        std::lock_guard<std::mutex> lock(mMutex);
        ++mGeneration;
        mQueue.clear();
        for (const Result& dropped : mResults) mInFlight.erase(dropped.key);
        mResults.clear();
    }

    {
        const double now = std::chrono::duration<double>(Clock::now().time_since_epoch()).count();
        if (mLastUpdateTime > 0.0) {
            const double dt = std::max(now - mLastUpdateTime, 1e-4);
            const glm::dvec3 v = (focus - mLastFocus) / dt;
            const double sp = glm::length(v);
            // Smoothed so one teleport frame does not look like a 40 km/s flight.
            if (sp < 400.0) { mSpeed = mSpeed * 0.85 + sp * 0.15; if (sp > 1.0) mVelocityDir = glm::normalize(mVelocityDir * 0.8 + (v / sp) * 0.2); }
            else mSpeed = 0.0;
        }
        mLastUpdateTime = now;
        mLastFocus = focus;
    }
    const double moved = std::sqrt((focus.x - mLastSelectFocus.x) * (focus.x - mLastSelectFocus.x) +
                                   (focus.z - mLastSelectFocus.z) * (focus.z - mLastSelectFocus.z) +
                                   (focus.y - mLastSelectFocus.y) * (focus.y - mLastSelectFocus.y));
    if (moved > (mSpeed > 25.0 ? 8.0 : 16.0) || mDesired.empty()) {
        select(focus);
        mLastSelectFocus = focus;
    }
    if (mConfig.oceanEnabled) updateOceanGrids(focus);
    const auto t0 = Clock::now();
    integrate(std::max(1, mConfig.tilesPerFrame));
    updateVisibility(focus, wantCollision, physics);
    mStats.integrateMs = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
    const uint64_t n = mBuildCount.load();
    if (n > 0) mStats.avgBuildMs = static_cast<double>(mBuildNanos.load()) / 1.0e6 / static_cast<double>(n);
}

bool Streamer::collisionReadyAt(double x, double z, double radius) const {
    if (!mGenerator) return true;
    const double s = tileSize(0);
    const int ix0 = static_cast<int>(std::floor((x - radius) / s)), ix1 = static_cast<int>(std::floor((x + radius) / s));
    const int iz0 = static_cast<int>(std::floor((z - radius) / s)), iz1 = static_cast<int>(std::floor((z + radius) / s));
    for (int iz = iz0; iz <= iz1; ++iz) {
        for (int ix = ix0; ix <= ix1; ++ix) {
            auto it = mTiles.find(Key{0, ix, iz});
            if (it == mTiles.end() || it->second.state != State::Ready) return false;
            if (mWantCollision && !it->second.collider) return false;
        }
    }
    return true;
}

std::string Streamer::describe() const {
    std::ostringstream o;
    o << "tiles visible " << mStats.visibleTiles << " (L0.." << "";
    for (int i = 0; i <= kMaxLevel; ++i) o << (i ? "/" : "") << mStats.levelCounts[i];
    o << ") meshes " << mStats.instances << " impostors " << mStats.billboards << " ready " << mStats.readyTiles << " pending " << mStats.pendingTiles << " colliders " << mStats.collisionTiles
      << " mem " << (mStats.tileMemoryBytes >> 20) << " MB build " << mStats.avgBuildMs << " ms select " << mStats.selectMs
      << " ms integrate " << mStats.integrateMs << " ms";
    return o.str();
}

}  // namespace World
