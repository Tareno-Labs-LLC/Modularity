#include "WorldVegetation.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <string_view>

namespace World {
namespace {
inline uint32_t mixHash(uint32_t h) {
    h ^= h >> 16; h *= 0x7feb352dU; h ^= h >> 15; h *= 0x846ca68bU; h ^= h >> 16;
    return h;
}
inline uint32_t cellHash(int32_t gx, int32_t gz, uint32_t seed, uint32_t salt) {
    uint32_t h = seed * 0x9e3779b1U + salt * 0x85ebca6bU;
    h = mixHash(h ^ static_cast<uint32_t>(gx) * 0x27d4eb2dU);
    h = mixHash(h ^ static_cast<uint32_t>(gz) * 0x165667b1U);
    return h;
}
inline float unit(uint32_t h) { return static_cast<float>(h & 0xFFFFFFu) / 16777216.0f; }
// Smooth value noise on a coarse lattice: groves and clearings at tens of metres.
float clumpNoise(double x, double z, double scale, uint32_t seed) {
    const double fx = x / scale, fz = z / scale;
    const int ix = static_cast<int>(std::floor(fx)), iz = static_cast<int>(std::floor(fz));
    const float tx = static_cast<float>(fx - ix), tz = static_cast<float>(fz - iz);
    const float sx = tx * tx * (3.0f - 2.0f * tx), sz = tz * tz * (3.0f - 2.0f * tz);
    const float a = unit(cellHash(ix, iz, seed, 90)), b = unit(cellHash(ix + 1, iz, seed, 90));
    const float c = unit(cellHash(ix, iz + 1, seed, 90)), d = unit(cellHash(ix + 1, iz + 1, seed, 90));
    return (a + (b - a) * sx) + ((c + (d - c) * sx) - (a + (b - a) * sx)) * sz;
}
}  // namespace

VegetationKind ClassifyVegetationName(const std::string& name) {
    auto has = [&](std::string_view text) {
        return std::search(name.begin(), name.end(), text.begin(), text.end(),
            [](unsigned char candidate, char lower) { return std::tolower(candidate) == lower; }) != name.end();
    };
    if (has("streetlight") || has("street light") || has("lamp")) return VegetationKind::Streetlight;
    if (has("road_highway") || has("highway")) return VegetationKind::RoadHighway;
    if (has("road_main")) return VegetationKind::RoadMain;
    if (has("road_minor") || has("road_")) return VegetationKind::RoadMinor;
    if (has("fern")) return VegetationKind::Fern;
    if (has("bush") || has("shrub")) return VegetationKind::Bush;
    if (has("rock") || has("boulder") || has("stone")) return VegetationKind::Rock;
    if (has("log") || has("stump") || has("branch")) return VegetationKind::Log;
    return VegetationKind::Tree;
}

namespace {
struct TileGround {
    const TileData* tile = nullptr;
    int res = 2;
    double x0 = 0.0, z0 = 0.0, size = 1.0;
    double height(double x, double z) const {
        const double fx = std::min(std::max((x - x0) / size, 0.0), 1.0) * (res - 1);
        const double fz = std::min(std::max((z - z0) / size, 0.0), 1.0) * (res - 1);
        const int ix = std::min(static_cast<int>(fx), res - 2), iz = std::min(static_cast<int>(fz), res - 2);
        const double tx = fx - ix, tz = fz - iz;
        const std::vector<float>& h = tile->heights;
        auto at = [&](int i, int j) { return static_cast<double>(h[static_cast<size_t>(j) * res + i]); };
        const double v = (at(ix, iz) * (1 - tx) + at(ix + 1, iz) * tx) * (1 - tz) + (at(ix, iz + 1) * (1 - tx) + at(ix + 1, iz + 1) * tx) * tz;
        return tile->minHeight + v * (tile->maxHeight - tile->minHeight);
    }
    double slope(double x, double z) const {
        const double cell = size / (res - 1);
        const double dx = (height(x + cell, z) - height(x - cell, z)) / (2.0 * cell);
        const double dz = (height(x, z + cell) - height(x, z - cell)) / (2.0 * cell);
        return std::sqrt(dx * dx + dz * dz);
    }
};

// Coarse forest mask over the tile: trees per hectare (0 = blocked) per cell, bilinearly sampled per candidate.
struct ForestMask {
    int n = 1;
    double x0 = 0.0, z0 = 0.0, cell = 16.0;
    std::vector<float> tph;
    float at(double x, double z) const {
        const double fx = std::min(std::max((x - x0) / cell - 0.5, 0.0), n - 1.001);
        const double fz = std::min(std::max((z - z0) / cell - 0.5, 0.0), n - 1.001);
        const int ix = static_cast<int>(fx), iz = static_cast<int>(fz);
        const float tx = static_cast<float>(fx - ix), tz = static_cast<float>(fz - iz);
        auto v = [&](int i, int j) { return tph[static_cast<size_t>(j) * n + i]; };
        // Blocked cells (0) must stay blocked: take the minimum with the nearest cell so edges do not bleed trees.
        const float a = v(ix, iz), b = v(ix + 1, iz), c = v(ix, iz + 1), d = v(ix + 1, iz + 1);
        const float lerped = (a * (1 - tx) + b * tx) * (1 - tz) + (c * (1 - tx) + d * tx) * tz;
        const float nearest = v(tx < 0.5f ? ix : ix + 1, tz < 0.5f ? iz : iz + 1);
        return nearest <= 0.0f ? 0.0f : lerped;
    }
};
}  // namespace

double TreesPerHectareAt(const Generator& gen, double x, double z, float density) {
    const double ground = gen.Height(x, z);
    const Sample s = gen.EvaluateKnown(x, z, ground, gen.Slope(x, z, 3.0));
    return 1100.0 * std::pow(std::max(0.0, static_cast<double>(s.forestDensity)), 1.25) * density;
}

void GenerateTileProps(const Generator& gen, const TileData& tile, int res, double cx, double cz, double size, int level,
                       const std::vector<VegetationProto>& protos, const PropsSettings& settings, PropsOutput& out) {
    out.instances.clear();
    out.billboards.clear();
    if (protos.empty()) return;
    const uint32_t seed = gen.definition().seed;
    const double seaLevel = gen.definition().seaLevel;
    const double x0 = cx - size * 0.5, z0 = cz - size * 0.5;
    TileGround ground;
    ground.tile = &tile; ground.res = res; ground.x0 = x0; ground.z0 = z0; ground.size = size;

    constexpr int kKinds = static_cast<int>(VegetationKind::Count);
    std::vector<int> byKind[kKinds];
    for (size_t i = 0; i < protos.size(); ++i) {
        if (protos[i].kind != VegetationKind::Count)
            byKind[static_cast<int>(protos[i].kind)].push_back(static_cast<int>(i));
    }
    // Weighted pick among tree prototypes; young trees gain weight toward the forest edge (`youth` 0..1).
    auto pickTree = [&](float u, float youth) -> int {
        const std::vector<int>& list = byKind[0];
        if (list.empty()) return -1;
        float total = 0.0f;
        float w[64];
        const size_t n = std::min<size_t>(list.size(), 64);
        for (size_t i = 0; i < n; ++i) {
            const VegetationProto& p = protos[static_cast<size_t>(list[i])];
            w[i] = std::max(p.weight, 0.0001f) * (p.young ? 0.4f + 3.2f * youth : 1.0f - 0.35f * youth);
            total += w[i];
        }
        float t = u * total;
        for (size_t i = 0; i < n; ++i) { t -= w[i]; if (t <= 0.0f) return list[i]; }
        return list[n - 1];
    };

    // ---- forest mask -------------------------------------------------------------------------------------------
    const bool wantTrees = !byKind[0].empty() && settings.density > 0.0f && level <= settings.maxBillboardLevel;
    ForestMask mask;
    if (wantTrees) {
        mask.cell = std::max(16.0, size / 96.0);
        mask.n = std::max(2, static_cast<int>(std::ceil(size / mask.cell)));
        mask.x0 = x0; mask.z0 = z0;
        mask.tph.assign(static_cast<size_t>(mask.n) * mask.n, 0.0f);
        for (int j = 0; j < mask.n; ++j) {
            for (int i = 0; i < mask.n; ++i) {
                const double x = x0 + (i + 0.5) * mask.cell, z = z0 + (j + 0.5) * mask.cell;
                const double gh = ground.height(x, z);
                if (gh < seaLevel + 1.5) continue;
                const double slope = ground.slope(x, z);
                if (slope > 0.62) continue;
                const Sample s = gen.EvaluateKnown(x, z, gh, slope);
                if (s.exclusion > 0.01f || s.river > 0.15f || s.road > 0.04f || s.sand > 0.35f) continue;
                // Groves and clearings: 28 m and 75 m value noise modulate the regional density.
                const float clump = 0.30f + 1.15f * (0.6f * clumpNoise(x, z, 28.0, seed) + 0.4f * clumpNoise(x, z, 75.0, seed + 5));
                const float d = std::min(1.0f, s.forestDensity * clump);
                mask.tph[static_cast<size_t>(j) * mask.n + i] = static_cast<float>(settings.maxTreesPerHectare * std::pow(d, 1.25f) * settings.density);
            }
        }

        // ---- tree candidates ------------------------------------------------------------------------------------
        static const double kSpacing[4] = {1.0, 2.2, 4.8, 10.0};    // k_L: candidate spacing multiplier
        static const float kScale[4] = {1.0f, 1.25f, 2.7f, 5.8f};   // impostor scale
        const int lv = std::min(level, 3);
        const double g = 3.0 * kSpacing[lv];
        const double refArea = 9.0;                                  // m^2 per candidate at k = 1 -> 1111 trees / ha
        const int gx0 = static_cast<int>(std::floor(x0 / g)), gx1 = static_cast<int>(std::floor((x0 + size) / g));
        const int gz0 = static_cast<int>(std::floor(z0 / g)), gz1 = static_cast<int>(std::floor((z0 + size) / g));
        for (int gz = gz0; gz <= gz1; ++gz) {
            for (int gx = gx0; gx <= gx1; ++gx) {
                const uint32_t salt = static_cast<uint32_t>(lv) * 977u;
                const double x = (gx + unit(cellHash(gx, gz, seed, 1 + salt))) * g;
                const double z = (gz + unit(cellHash(gx, gz, seed, 2 + salt))) * g;
                if (x < x0 || x >= x0 + size || z < z0 || z >= z0 + size) continue;
                const float tph = mask.at(x, z);
                if (tph <= 0.0f) continue;
                const float p0 = tph * static_cast<float>(refArea) / 10000.0f;     // acceptance at spacing 3 m
                if (unit(cellHash(gx, gz, seed, 3 + salt)) >= p0) continue;
                if (gen.ExclusionAt(x, z) > 0.01) continue;
                if (level == 0) {
                    const RoadHit rh = gen.RoadAt(x, z);
                    if (rh.valid && rh.lateral < rh.halfWidth + 7.0) continue;
                    if (gen.RiverAt(x, z) > 0.1) continue;
                }
                const float youth = std::max(0.0f, 1.0f - p0 * 1.4f);              // sparse = edge = young
                const int proto = pickTree(unit(cellHash(gx, gz, seed, 4 + salt)), youth);
                if (proto < 0) continue;
                const VegetationProto& vp = protos[static_cast<size_t>(proto)];
                const float u = unit(cellHash(gx, gz, seed, 8 + salt));
                float scale = vp.scaleMin + (vp.scaleMax - vp.scaleMin) * u;
                if (youth > 0.3f && !vp.young) scale *= 0.75f + 0.25f * (1.0f - youth);
                const float yaw = unit(cellHash(gx, gz, seed, 7 + salt)) * 360.0f;
                const int rank = static_cast<int>(unit(cellHash(gx, gz, seed, 11 + salt)) * 254.0f);
                const double gy = ground.height(x, z);
                if (level == 0) {
                    InstancerInstance inst;
                    inst.position = glm::vec3(static_cast<float>(x - cx), static_cast<float>(gy), static_cast<float>(z - cz));
                    inst.yawDegrees = yaw;
                    inst.scale = scale;
                    inst.prototype = static_cast<uint16_t>(proto);
                    inst.tint = static_cast<uint8_t>(rank);
                    out.instances.push_back(inst);
                }
                if (vp.billboardType >= 0 && out.billboards.size() < 24000) {
                    BillboardInstance b;
                    b.x = static_cast<float>(x - cx); b.y = static_cast<float>(gy); b.z = static_cast<float>(z - cz);
                    b.packed = BillboardInstance::Pack(scale * kScale[lv], vp.billboardType, yaw, rank, level == 0);
                    out.billboards.push_back(b);
                }
            }
        }
    }
    if (level != 0) return;
    // ---- Understory and ground clutter (ferns, bushes, rocks, stumps / logs): fine tiles only --------------------------
    if (wantTrees) {
        struct Scatter { VegetationKind kind; double spacing; float base, perDensity; float scaleLo, scaleHi; uint32_t salt; bool needsForest; };
        static const Scatter kScatter[] = {
            {VegetationKind::Fern, 2.6, 0.0f, 0.55f, 0.85f, 1.45f, 101, true},
            {VegetationKind::Bush, 6.5, 0.02f, 0.30f, 0.9f, 1.7f, 202, false},
            {VegetationKind::Rock, 13.0, 0.05f, 0.18f, 0.7f, 2.2f, 303, false},
            {VegetationKind::Log, 22.0, 0.0f, 0.22f, 0.9f, 1.3f, 404, true},
        };
        for (const Scatter& sc : kScatter) {
            const std::vector<int>& list = byKind[static_cast<int>(sc.kind)];
            if (list.empty()) continue;
            const int cx0 = static_cast<int>(std::floor(x0 / sc.spacing)), cx1 = static_cast<int>(std::floor((x0 + size) / sc.spacing));
            const int cz0 = static_cast<int>(std::floor(z0 / sc.spacing)), cz1 = static_cast<int>(std::floor((z0 + size) / sc.spacing));
            for (int gz = cz0; gz <= cz1; ++gz) {
                for (int gx = cx0; gx <= cx1; ++gx) {
                    const double x = (gx + unit(cellHash(gx, gz, seed, sc.salt + 1))) * sc.spacing;
                    const double z = (gz + unit(cellHash(gx, gz, seed, sc.salt + 2))) * sc.spacing;
                    if (x < x0 || x >= x0 + size || z < z0 || z >= z0 + size) continue;
                    const float tph = mask.at(x, z);
                    const float d = std::min(1.0f, tph / std::max(1.0f, settings.maxTreesPerHectare));
                    if (sc.needsForest && d < 0.12f) continue;
                    const float p = (sc.base + sc.perDensity * d) * settings.density;
                    if (unit(cellHash(gx, gz, seed, sc.salt + 3)) >= p) continue;
                    const double gh = ground.height(x, z);
                    if (gh < seaLevel + 1.0) continue;
                    if (gen.ExclusionAt(x, z) > 0.01) continue;
                    const RoadHit rh = gen.RoadAt(x, z);
                    if (rh.valid && rh.lateral < rh.halfWidth + 4.0) continue;
                    if (gen.RiverAt(x, z) > 0.1) continue;
                    if (sc.kind != VegetationKind::Rock && ground.slope(x, z) > 0.7) continue;
                    // Weighted pick among the prototypes of this kind.
                    float total = 0.0f;
                    for (int idx : list) total += std::max(protos[static_cast<size_t>(idx)].weight, 0.0001f);
                    float t = unit(cellHash(gx, gz, seed, sc.salt + 4)) * total;
                    int proto = list.back();
                    for (int idx : list) { t -= std::max(protos[static_cast<size_t>(idx)].weight, 0.0001f); if (t <= 0.0f) { proto = idx; break; } }
                    InstancerInstance inst;
                    inst.position = glm::vec3(static_cast<float>(x - cx), static_cast<float>(gh), static_cast<float>(z - cz));
                    inst.yawDegrees = unit(cellHash(gx, gz, seed, sc.salt + 5)) * 360.0f;
                    const float u = unit(cellHash(gx, gz, seed, sc.salt + 6));
                    inst.scale = sc.scaleLo + (sc.scaleHi - sc.scaleLo) * u;
                    inst.prototype = static_cast<uint16_t>(proto);
                    out.instances.push_back(inst);
                }
            }
        }
    }
    const double cell = 0.0; (void)cell;
    // Library prototype lookup for the road / light props below.
    std::vector<int> byKindLocal[kKinds];
    for (int k = 0; k < kKinds; ++k) byKindLocal[k] = byKind[k];
    const std::vector<int>* byKindPtr = byKindLocal;
    // ---- Road surface segments and streetlights ------------------------------------------------------------
    for (const ResampledRoad& rr : gen.roads()) {
        const Road& def = gen.definition().roads[static_cast<size_t>(rr.definitionIndex)];
        const int surfaceKind = def.roadClass == 0 ? static_cast<int>(VegetationKind::RoadHighway)
                              : def.roadClass == 1 ? static_cast<int>(VegetationKind::RoadMain)
                              : def.roadClass == 2 ? static_cast<int>(VegetationKind::RoadMinor) : -1;
        const int surfaceProto = surfaceKind >= 0 && !byKindPtr[surfaceKind].empty() ? byKindPtr[surfaceKind][0] : -1;
        const int lightProto = def.lit && !byKindPtr[static_cast<int>(VegetationKind::Streetlight)].empty()
                                   ? byKindPtr[static_cast<int>(VegetationKind::Streetlight)][0] : -1;
        if (surfaceProto < 0 && lightProto < 0) continue;
        const double segLen = 4.0, lightSpacing = 36.0;
        const double reach = def.width + 12.0;
        for (size_t i = 0; i + 1 < rr.points.size(); ++i) {
            const Vec2d& a = rr.points[i];
            const Vec2d& b = rr.points[i + 1];
            if (std::max(a.x, b.x) + reach < x0 || std::min(a.x, b.x) - reach > x0 + size ||
                std::max(a.z, b.z) + reach < z0 || std::min(a.z, b.z) - reach > z0 + size) continue;
            const double len = rr.arc[i + 1] - rr.arc[i];
            if (len <= 0.0) continue;
            const double tx = (b.x - a.x) / len, tz = (b.z - a.z) / len;
            const float yaw = static_cast<float>(std::atan2(tx, tz) * 57.29577951308232);
            auto place = [&](double px, double pz, int proto, float yawDeg, float lift, bool tilt, float instScale = 1.0f) {
                if (px < x0 || px >= x0 + size || pz < z0 || pz >= z0 + size) return;
                const double gy = gen.Height(px, pz);
                InstancerInstance inst;
                inst.position = glm::vec3(static_cast<float>(px - cx), static_cast<float>(gy) + lift, static_cast<float>(pz - cz));
                inst.yawDegrees = yawDeg;
                inst.scale = instScale;
                inst.prototype = static_cast<uint16_t>(proto);
                if (tilt) {
                    const double hx = gen.Height(px + 2.0, pz) - gen.Height(px - 2.0, pz);
                    const double hz = gen.Height(px, pz + 2.0) - gen.Height(px, pz - 2.0);
                    const double inv = 1.0 / std::sqrt(hx * hx / 16.0 + hz * hz / 16.0 + 1.0);
                    inst.tiltX = static_cast<int8_t>(std::max(-127.0, std::min(127.0, -hx / 4.0 * inv * 127.0)));
                    inst.tiltZ = static_cast<int8_t>(std::max(-127.0, std::min(127.0, -hz / 4.0 * inv * 127.0)));
                }
                out.instances.push_back(inst);
            };
            if (surfaceProto >= 0) {
                double s0 = std::ceil(rr.arc[i] / segLen) * segLen;
                for (double s = s0; s < rr.arc[i + 1]; s += segLen) {
                    const double u = s - rr.arc[i];
                    place(a.x + tx * u, a.z + tz * u, surfaceProto, yaw, 0.03f, true);
                }
            }
            if (lightProto >= 0) {
                double s0 = std::ceil(rr.arc[i] / lightSpacing) * lightSpacing;
                for (double s = s0; s < rr.arc[i + 1]; s += lightSpacing) {
                    const double u = s - rr.arc[i];
                    const long k = static_cast<long>(std::llround(s / lightSpacing));
                    const double side = (k & 1) ? 1.0 : -1.0;
                    const double off = def.width * 0.5 + 2.2;
                    // Pole faces the road: yaw points from the pole toward the centreline.
                    place(a.x + tx * u - tz * off * side, a.z + tz * u + tx * off * side, lightProto,
                          yaw + (side > 0 ? 0.0f : 180.0f), 0.0f, false, 1.8f);
                }
            }
        }
    }
}

}  // namespace World
