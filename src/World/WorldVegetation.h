#pragma once
// Deterministic prop placement for world tiles: pure functions of (definition, world position), so a tree stands
// in the same place whichever tile level or load order produced it. Placement follows the geography: forest
// density regions (trees per hectare), slope, coast / sand, rivers, protected reservations and roads.
//
// Output per tile:
//  * `instances`   (level 0 only): Instancer instances for the library prototypes (full meshes, road segments,
//                  streetlights ...). Mesh trees carry a per-instance rank in `tint` so the renderer can thin them
//                  smoothly with distance.
//  * `billboards`  (levels 0..maxBillboardLevel): impostor trees. Level 0 duplicates the mesh trees (flagged
//                  hasMesh, drawn only where the mesh is not); coarser tiles hold fewer, larger impostors.
#include "../SceneObject.h"
#include "WorldGenerator.h"

#include <string>
#include <vector>

namespace World {

enum class VegetationKind { Tree = 0, Bush, Fern, Rock, Log, RoadHighway, RoadMain, RoadMinor, Streetlight, Count };

// One entry of the vegetation library (an Instancer prototype of the library object, classified by its template's name).
struct VegetationProto {
    VegetationKind kind = VegetationKind::Tree;
    float weight = 1.0f;
    float scaleMin = 0.8f, scaleMax = 1.25f;
    bool young = false;                     // saplings / small trees: favoured at forest edges
    int billboardType = -1;                 // index into the billboard type table, -1 = none
};

VegetationKind ClassifyVegetationName(const std::string& templateName);

struct PropsOutput {
    std::vector<InstancerInstance> instances;
    std::vector<BillboardInstance> billboards;
};

struct PropsSettings {
    float density = 1.0f;                   // multiplier on trees per hectare (quality tier)
    float maxTreesPerHectare = 1100.0f;     // density 1.0 of the forest mask
    int maxBillboardLevel = 3;              // finest level that still gets impostors (0 = only mesh-tree tiles)
};

// `heights` are the tile's normalised samples (res x res) between minHeight and maxHeight (as TileData).
void GenerateTileProps(const Generator& gen, const TileData& tile, int res, double cx, double cz, double size, int level,
                       const std::vector<VegetationProto>& protos, const PropsSettings& settings, PropsOutput& out);

// Trees per hectare the forest mask gives at a point (before groves / clearings noise), for tools and tests.
double TreesPerHectareAt(const Generator& gen, double x, double z, float density);

}  // namespace World
