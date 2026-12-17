#pragma once
// Chimpville-style large-world geography: a deterministic, seeded, pure-function description of the
// ground. No GL, no scene access, no allocation per query, so it compiles into the editor and the player
// and can be driven by an offline tool.
//
// Layers are kept SEPARATE on purpose:
//   * coastline polygon  -> land / ocean (political region colours never drive terrain)
//   * regions            -> political / named areas (metadata only)
//   * mountain ranges, rivers, sand zones, reservations -> editable shaping layers
// Height(x, z) depends only on the Definition (seed + layers), never on the loaded sectors or on the
// world extent, so sector seams are exact by construction and enlarging the world never changes an
// existing location.
//
// World space: metres, +X east, +Z south (map-down), +Y up. The origin is the existing Recharge mall.
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace World {

struct Vec2d {
    double x = 0.0, z = 0.0;
};

struct Region {
    std::string id;
    std::string name;
    int developmentLevel = 0;               // 0 foundation .. 4 handcrafted (see spec section 8)
    std::vector<Vec2d> polygon;             // closed implicitly
};

// Flat, protected area (mall, The Waking Soul construction ground, lobbies...).
struct Reservation {
    std::string id;
    std::string region;
    Vec2d center;
    Vec2d halfSize{400.0, 400.0};           // metres, before rotation
    double rotationDegrees = 0.0;
    double baseHeight = 0.0;                // world Y of the flat core (when !useNaturalHeight)
    bool useNaturalHeight = false;          // keep the generated height at the centre instead
    double blend = 1000.0;                  // metres of smooth falloff outside the box
    double exclusionMargin = 40.0;          // extra metres kept free of vegetation / roads / structures
    bool protectedZone = true;              // generators must never place content inside
};

struct MountainRange {
    std::string id;
    std::vector<Vec2d> spine;
    double radius = 1500.0;                 // metres half-width
    double height = 200.0;                  // metres above the surrounding land
};

struct River {
    std::string id;
    std::vector<Vec2d> points;              // source -> mouth
    double width = 22.0;                    // metres (bed)
    double depth = 6.0;                     // metres carved below the surrounding ground
};

// Road centreline. The terrain is carved to a smooth, slope-limited profile along it (see Generator::Height);
// the road surface, markings and lights are placed on the tiles by World::GenerateVegetation (props).
struct Road {
    std::string id;
    int roadClass = 1;                      // 0 highway, 1 main, 2 minor, 3 gravel, 4 trail
    double width = 10.0;                    // metres, surface
    bool lit = false;                       // streetlights along it
    std::vector<Vec2d> points;
};

// Spawn points, lobbies and quick-travel destinations. Heights come from the generator (Generator::Height).
struct PointOfInterest {
    std::string id;
    std::string kind;                       // spawn, lobby, landmark, ...
    Vec2d position;
    double yawDegrees = 0.0;
    double radius = 60.0;                   // flat / clear area suggestion for later development
    bool quickTravel = true;
};

struct SandZone {
    std::string id;
    Vec2d center;
    double radius = 600.0;
};

struct Definition {
    uint32_t version = 1;
    uint32_t seed = 1337;
    double sectorSize = 256.0;
    // Playable footprint (configurable, default 32 x 32 km). Only a window onto the continent: the land
    // polygon continues far outside it, so the inland edges are NOT coastlines.
    Vec2d boundsMin{-12000.0, -12000.0};
    Vec2d boundsMax{20000.0, 20000.0};
    double seaLevel = -22.0;                // world Y of the ocean surface (mall floor stays at Y 0)
    double coastWobble = 380.0;             // metres of fractal irregularity added to the base coastline
    std::vector<Vec2d> coastline;           // LAND polygon (counter-clockwise or clockwise, closed implicitly)
    std::vector<Region> regions;
    std::vector<Reservation> reservations;
    std::vector<MountainRange> mountains;
    std::vector<River> rivers;
    std::vector<SandZone> sandZones;
    std::vector<Road> roads;
    std::vector<PointOfInterest> pois;

    double footprintWidth() const { return boundsMax.x - boundsMin.x; }
    double footprintDepth() const { return boundsMax.z - boundsMin.z; }
};

// The canonical Chimpville slice (see CHIMPVILLE_TASKS.md "Geography Notes").
Definition DefaultChimpville();

// Text format `.moduworld`; Save returns false on I/O failure, Load fills `error` on parse failure.
std::string Serialize(const Definition& def);
bool Parse(const std::string& text, Definition& out, std::string* error = nullptr);
bool SaveFile(const Definition& def, const std::string& path);
bool LoadFile(const std::string& path, Definition& out, std::string* error = nullptr);

struct Sample {
    double height = 0.0;        // world Y of the ground
    double coastDistance = 0.0; // signed metres, > 0 inland, < 0 offshore
    double natural = 0.0;       // height before reservations were applied
    float sand = 0.0f;          // surface weights, not normalised
    float grass = 0.0f;
    float forestFloor = 0.0f;
    float rock = 0.0f;
    float forestDensity = 0.0f; // 0..1 suggestion for the vegetation pass
    float river = 0.0f;         // 0..1 river-bed weight
    float exclusion = 0.0f;     // 0 free .. 1 inside a protected reservation (+margin)
    float road = 0.0f;          // 0 .. 1 on / next to a road (surface + shoulder)
    int region = -1;            // index into Definition::regions, -1 none
};

struct RoadHit {
    bool valid = false;
    int road = -1;                // index into Definition::roads
    double lateral = 1.0e9;       // metres from the centreline
    double halfWidth = 0.0;
    double elevation = 0.0;       // road surface height at the closest point
    double along = 0.0;           // arc length from the road start
    Vec2d tangent{1.0, 0.0};
};

struct ResampledRoad {
    int definitionIndex = 0;
    std::vector<Vec2d> points;    // ~20 m spacing
    std::vector<double> elevation;
    std::vector<double> arc;
};

class Generator {
public:
    explicit Generator(const Definition& definition);

    const Definition& definition() const { return mDef; }

    double Height(double x, double z) const;               // final ground height, world Y
    double NaturalHeight(double x, double z) const;        // before reservations (used to anchor them)
    double CoastDistance(double x, double z) const;        // signed, > 0 inland
    bool IsLand(double x, double z) const { return Height(x, z) > mDef.seaLevel; }
    // Full surface description; the slope comes from finite differences of Height().
    Sample Evaluate(double x, double z) const;
    double Slope(double x, double z, double step = 4.0) const;   // rise / run
    // Surface weights for a point whose height and slope are already known (tile builder: the slope comes
    // from the tile's own height grid, so a splat texel costs one coast query instead of seven).
    Sample EvaluateKnown(double x, double z, double height, double slope) const;
    // 0 free .. 1 blocked by a protected reservation; `outIndex` receives the reservation (or -1).
    // Nearest road within its carved corridor (surface + shoulder); `valid` false when none.
    RoadHit RoadAt(double x, double z) const;
    const std::vector<ResampledRoad>& roads() const { return mRoads; }
    double BaseHeight(double x, double z) const;           // natural + reservations, before roads
    double ExclusionAt(double x, double z, int* outIndex = nullptr) const;
    int RegionAt(double x, double z) const;
    double RiverAt(double x, double z) const;              // 0..1 river-bed weight (cheap, no height query)

    // Stable sector addressing (sectorSize metres, sector (0,0) starts at world (0,0)).
    struct SectorId { int32_t x = 0, z = 0; };
    SectorId SectorAt(double x, double z) const;
    uint64_t SectorKey(SectorId id) const;                // seed-independent, unique per (x, z)

private:
    double reservationTarget(const Reservation& r) const;
    double smoothCoast(double x, double z) const;

    Definition mDef;
    struct RoadSeg { int road; int seg; };
    std::vector<ResampledRoad> mRoads;
    std::unordered_map<int64_t, std::vector<RoadSeg>> mRoadGrid;
    void buildRoads();
    std::vector<double> mReservationTarget;   // resolved flat-core heights, parallel to reservations
};

// One streamed tile: a square of `size` metres centred on (cx, cz) with res x res height samples (sample
// (i, j) at x = cx - size/2 + i*size/(res-1)) and a splatRes x splatRes RGBA8 surface map
// (R grass, G forest floor, B sand, A rock; texel centres). Heights are normalised 0..1 between minHeight and
// maxHeight so they drop straight into a TerrainComponent. Pure function of (definition, tile).
struct TileData {
    std::vector<float> heights;
    std::vector<uint8_t> splat;
    float minHeight = 0.0f;
    float maxHeight = 1.0f;
};
void BuildTile(const Generator& generator, double cx, double cz, double size, int res, int splatRes, TileData& out);

}  // namespace World
