#pragma once
// Impostor ("billboard") trees: which atlas image and what world size each tree type uses.
// The atlases are the 8-view albedo billboards that ship with the approved Oak Trees package (rendered from the
// original Oak models), nothing is synthesised.
#include <cstdint>
#include <string>
#include <vector>

namespace World {

struct BillboardType {
    std::string atlasPath;          // 4 x 2 grid of views, RGBA (alpha = leaf mask)
    float width = 12.0f;            // world size of the unscaled tree (from the mesh bounds)
    float height = 16.0f;
};

struct BillboardParams {
    bool enabled = false;
    std::vector<BillboardType> types;
    float meshFullDistance = 45.0f;     // below this every tree is a mesh
    float meshEndDistance = 150.0f;     // beyond this no mesh trees (impostors only)
    float maxDistance = 14000.0f;       // impostors beyond this are skipped
    uint64_t version = 0;               // bump to reload atlases
};

}  // namespace World
