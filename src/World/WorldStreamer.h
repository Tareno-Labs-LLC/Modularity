#pragma once
// Streams a World::Definition into the engine as a quadtree of temporary Terrain tiles.
//
//  * Tiles are ordinary SceneObjects with a TerrainComponent, held in the streamer's own pool (never in the
//    scene, never serialised) and handed to the renderer through Renderer::setStreamedTerrain().
//  * A tile at level L is 256 * 2^L metres wide and always has the same sample count, so detail halves with
//    each level: fine tiles around the viewer, 8 km tiles at the horizon. Neighbouring tiles of one level
//    share exact edge samples because heights are a pure function of world position.
//  * Tile data is generated on worker threads (no GL, no scene access). The main thread only integrates
//    finished tiles (budgeted per frame) and registers / removes Jolt heightfields.
//  * A tile that is being replaced stays visible until everything that replaces it is ready (no holes);
//    replaced-but-still-needed tiles are pushed down a little so they never z-fight the new ones.
#include "SceneObject.h"
#include "OceanTypes.h"
#include "WorldGenerator.h"
#include "WorldVegetation.h"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

class IPhysicsBackend;

namespace World {

struct StreamerStats {
    int visibleTiles = 0;        // tiles drawn this frame
    int readyTiles = 0;          // built tiles in the pool (visible + cached)
    int pendingTiles = 0;        // wanted but not built yet (queued + building)
    int collisionTiles = 0;      // registered heightfields
    int integratedThisFrame = 0;
    int levelCounts[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    double selectMs = 0.0;       // last tile selection
    double integrateMs = 0.0;    // last integration + physics work
    double avgBuildMs = 0.0;     // mean worker time per tile
    uint64_t tilesBuilt = 0;
    uint64_t tilesEvicted = 0;
    size_t instances = 0;        // mesh-tree / prop instances on visible tiles
    size_t billboards = 0;       // impostor trees on visible tiles
    size_t tileMemoryBytes = 0;
};

class Streamer {
public:
    Streamer();
    ~Streamer();
    Streamer(const Streamer&) = delete;
    Streamer& operator=(const Streamer&) = delete;

    // (Re)loads the definition named by `cfg` through the asset source. Cheap when
    // nothing changed; drops every tile when the definition or tile layout changed. False = no definition.
    bool configure(const WorldComponent& cfg);
    void shutdown();                // stops workers, removes colliders, frees tiles
    bool active() const { return mGenerator != nullptr; }

    // Call once per frame before rendering. `focus` is the viewer position in world metres.
    void update(const glm::dvec3& focus, bool wantCollision, IPhysicsBackend* physics);

    const std::vector<SceneObject>& tiles() const { return mObjects; }
    const Generator* generator() const { return mGenerator.get(); }
    const StreamerStats& stats() const { return mStats; }
    const WorldComponent& config() const { return mConfig; }

    // Ground-height grids for the ocean shader (baked on background threads; null until the first bake lands).
    std::shared_ptr<const HeightGrid> oceanNearGrid() const { return mNearGrid; }
    std::shared_ptr<const HeightGrid> oceanFarGrid() const { return mFarGrid; }
    double viewerSpeed() const { return mSpeed; }
    const std::vector<PointOfInterest>& pois() const { return mGenerator->definition().pois; }
    double seaLevel() const { return mGenerator ? mGenerator->definition().seaLevel : 0.0; }

    // Vegetation library (from the scene's library Instancer): prototypes copied onto every fine tile, plus the
    // placement kinds. Changing it rebuilds the fine tiles.
    void setVegetation(const std::vector<InstancerPrototype>& prototypes, const std::vector<VegetationProto>& kinds, const PropsSettings& settings);
    size_t instanceCount() const { return mStats.instances; }

    // True when every fine tile within `radius` of (x, z) is built and (if wantCollision) has a collider.
    bool collisionReadyAt(double x, double z, double radius) const;
    // Drops all built tiles (e.g. after editing the definition) and rebuilds them around the viewer.
    void invalidateAll();
    std::string describe() const;

    static constexpr double kBaseTileSize = 256.0;
    static constexpr int kMaxLevel = 5;

private:
    struct Key {
        int level = 0, ix = 0, iz = 0;
        bool operator==(const Key& o) const { return level == o.level && ix == o.ix && iz == o.iz; }
    };
    struct KeyHash {
        size_t operator()(const Key& k) const {
            uint64_t h = static_cast<uint64_t>(k.level) * 0x9e3779b97f4a7c15ULL;
            h ^= (static_cast<uint64_t>(static_cast<uint32_t>(k.ix)) << 21) ^ static_cast<uint64_t>(static_cast<uint32_t>(k.iz));
            h *= 0xff51afd7ed558ccdULL;
            return static_cast<size_t>(h ^ (h >> 32));
        }
    };
    enum class State { Queued, Building, Ready };
    struct Tile {
        State state = State::Queued;
        int slot = -1;               // index into mObjects once ready
        bool visible = false;
        bool fallback = false;       // shown only because its replacement is not ready
        bool collider = false;
        uint64_t lastWanted = 0;
        float priority = 0.0f;
    };
    struct Job {
        Key key;
        float priority = 0.0f;
    };
    struct Result {
        Key key;
        TileData data;
        PropsOutput props;
        double ms = 0.0;
        uint64_t generation = 0;
    };

    static double tileSize(int level) { return kBaseTileSize * static_cast<double>(1 << level); }
    static void tileRect(const Key& k, double& x0, double& z0, double& x1, double& z1);
    double distanceToRect(const glm::dvec3& p, double x0, double z0, double x1, double z1) const;
    bool tileIsOpenOcean(const Key& k) const;
    void select(const glm::dvec3& focus);
    void visit(const Key& k, const glm::dvec3& focus, std::vector<Key>& out);
    void workerMain();
    void startWorkers(int count);
    void stopWorkers();
    void integrate(int budget);
    int allocSlot();
    void freeSlot(int slot, IPhysicsBackend* physics);
    void fillObject(SceneObject& obj, const Key& k, TileData&& data, PropsOutput&& props, int slot);
    void updateVisibility(const glm::dvec3& focus, bool wantCollision, IPhysicsBackend* physics);
    bool evictOne(IPhysicsBackend* physics);
    int countColliders() const;

    WorldComponent mConfig;
    bool mConfigured = false;
    std::unique_ptr<Generator> mGenerator;

    std::vector<SceneObject> mObjects;      // fixed capacity: slots are reused, never erased
    std::vector<int> mFreeSlots;
    std::unordered_map<Key, Tile, KeyHash> mTiles;
    std::vector<Key> mDesired;
    glm::dvec3 mLastSelectFocus{1.0e18, 0.0, 0.0};
    uint64_t mFrame = 0;
    uint64_t mGeneration = 1;               // bumped by invalidateAll(); stale results are discarded
    uint32_t mPhysicsEpoch = 0;
    bool mHavePhysicsEpoch = false;
    bool mWantCollision = false;
    glm::dvec3 mFocus{0.0};
    glm::dvec3 mLastFocus{0.0};
    glm::dvec3 mVelocityDir{0.0, 0.0, 1.0};
    double mSpeed = 0.0, mLastUpdateTime = 0.0;
    double mPredictSeconds = 4.0;       // lookahead for flight-aware prefetch
    IPhysicsBackend* mPhysics = nullptr;
    // Ocean ground grids.
    std::shared_ptr<const HeightGrid> mNearGrid, mFarGrid;
    std::future<std::shared_ptr<const HeightGrid>> mNearJob, mFarJob;
    void updateOceanGrids(const glm::dvec3& focus);
    void waitOceanJobs();
    std::shared_ptr<const HeightGrid> bakeGrid(double cx, double cz, double size, int res);
    bool mPendingInvalidate = false;
    int mCollidersAddedThisFrame = 0;
    std::unordered_set<Key, KeyHash> mInFlight;   // keys a worker is building (guarded by mMutex)
    StreamerStats mStats;

    // Worker plumbing.
    std::vector<std::thread> mWorkers;
    std::mutex mMutex;
    std::condition_variable mWake;
    std::vector<Job> mQueue;                // unordered; workers take the lowest priority value
    std::deque<Result> mResults;
    std::atomic<bool> mStop{false};
    std::atomic<int> mTileRes{129};
    // Vegetation library (guarded by mMutex; workers take a copy per job).
    std::vector<InstancerPrototype> mVegPrototypes;
    std::vector<VegetationProto> mVegKinds;
    PropsSettings mVegSettings;
    uint64_t mVegHash = 0;
    std::atomic<int> mBuilding{0};
    std::atomic<uint64_t> mBuildNanos{0};
    std::atomic<uint64_t> mBuildCount{0};
};

}  // namespace World
