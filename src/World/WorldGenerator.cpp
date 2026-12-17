#include "WorldGenerator.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <sstream>

namespace World {
namespace {

constexpr double kPi = 3.14159265358979323846;

// ---- Deterministic gradient noise (integer hash; no std::rand, no platform dependence) -----------
inline uint32_t hash2(int32_t x, int32_t z, uint32_t seed) {
    uint32_t h = seed * 0x9e3779b1u + 0x7f4a7c15u;
    h ^= static_cast<uint32_t>(x) * 0x27d4eb2du;
    h = (h << 13) | (h >> 19);
    h *= 0x165667b1u;
    h ^= static_cast<uint32_t>(z) * 0x85ebca6bu;
    h ^= h >> 15;
    h *= 0xc2b2ae35u;
    h ^= h >> 13;
    return h;
}

inline double gradDot(int32_t ix, int32_t iz, double dx, double dz, uint32_t seed) {
    static const double kDir[8][2] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1},
                                      {0.70710678, 0.70710678}, {-0.70710678, 0.70710678},
                                      {0.70710678, -0.70710678}, {-0.70710678, -0.70710678}};
    const uint32_t h = hash2(ix, iz, seed) >> 7 & 7u;
    return kDir[h][0] * dx + kDir[h][1] * dz;
}

inline double fade(double t) { return t * t * t * (t * (t * 6.0 - 15.0) + 10.0); }

// ~[-1, 1]
double noise2(double x, double z, uint32_t seed) {
    const double fx = std::floor(x), fz = std::floor(z);
    const int32_t ix = static_cast<int32_t>(fx), iz = static_cast<int32_t>(fz);
    const double tx = x - fx, tz = z - fz;
    const double n00 = gradDot(ix, iz, tx, tz, seed);
    const double n10 = gradDot(ix + 1, iz, tx - 1.0, tz, seed);
    const double n01 = gradDot(ix, iz + 1, tx, tz - 1.0, seed);
    const double n11 = gradDot(ix + 1, iz + 1, tx - 1.0, tz - 1.0, seed);
    const double u = fade(tx), v = fade(tz);
    const double a = n00 + (n10 - n00) * u;
    const double b = n01 + (n11 - n01) * u;
    return (a + (b - a) * v) * 1.4142;
}

double fbm(double x, double z, uint32_t seed, int octaves, double gain = 0.5) {
    double sum = 0.0, amp = 1.0, norm = 0.0, f = 1.0;
    for (int i = 0; i < octaves; ++i) {
        // Rotate / offset each octave so lattice axes never line up between octaves.
        sum += amp * noise2(x * f + 17.3 * i, z * f - 31.7 * i, seed + static_cast<uint32_t>(i) * 101u);
        norm += amp;
        amp *= gain;
        f *= 2.03;
    }
    return sum / norm;
}

double ridged(double x, double z, uint32_t seed, int octaves) {
    double sum = 0.0, amp = 1.0, norm = 0.0, f = 1.0, weight = 1.0;
    for (int i = 0; i < octaves; ++i) {
        double n = 1.0 - std::abs(noise2(x * f + 9.1 * i, z * f + 23.9 * i, seed + static_cast<uint32_t>(i) * 53u));
        n *= n;
        n *= weight;
        weight = std::min(1.0, std::max(0.0, n * 2.0));
        sum += n * amp;
        norm += amp;
        amp *= 0.5;
        f *= 2.1;
    }
    return sum / norm;
}

inline double clamp01(double v) { return v < 0.0 ? 0.0 : (v > 1.0 ? 1.0 : v); }
inline double smoothstep(double a, double b, double v) {
    if (a == b) return v < a ? 0.0 : 1.0;
    const double t = clamp01((v - a) / (b - a));
    return t * t * (3.0 - 2.0 * t);
}
inline double mix(double a, double b, double t) { return a + (b - a) * t; }

double segmentDistance(double px, double pz, const Vec2d& a, const Vec2d& b) {
    const double vx = b.x - a.x, vz = b.z - a.z;
    const double wx = px - a.x, wz = pz - a.z;
    const double len2 = vx * vx + vz * vz;
    double t = len2 > 0.0 ? (wx * vx + wz * vz) / len2 : 0.0;
    t = clamp01(t);
    const double dx = px - (a.x + vx * t), dz = pz - (a.z + vz * t);
    return std::sqrt(dx * dx + dz * dz);
}

double polylineDistance(double px, double pz, const std::vector<Vec2d>& pts) {
    if (pts.empty()) return 1.0e12;
    if (pts.size() == 1) return std::hypot(px - pts[0].x, pz - pts[0].z);
    double best = 1.0e12;
    for (size_t i = 0; i + 1 < pts.size(); ++i) best = std::min(best, segmentDistance(px, pz, pts[i], pts[i + 1]));
    return best;
}

bool insidePolygon(double px, double pz, const std::vector<Vec2d>& poly) {
    bool in = false;
    const size_t n = poly.size();
    for (size_t i = 0, j = n - 1; i < n; j = i++) {
        const Vec2d& a = poly[i];
        const Vec2d& b = poly[j];
        if (((a.z > pz) != (b.z > pz)) && (px < (b.x - a.x) * (pz - a.z) / (b.z - a.z) + a.x)) in = !in;
    }
    return in;
}

// Signed distance (m) to an oriented box: <= 0 inside.
double boxDistance(double px, double pz, const Vec2d& center, const Vec2d& half, double rotationDegrees) {
    const double r = -rotationDegrees * kPi / 180.0;
    const double c = std::cos(r), s = std::sin(r);
    const double dx = px - center.x, dz = pz - center.z;
    const double lx = dx * c - dz * s, lz = dx * s + dz * c;
    const double qx = std::abs(lx) - half.x, qz = std::abs(lz) - half.z;
    const double ox = std::max(qx, 0.0), oz = std::max(qz, 0.0);
    return std::sqrt(ox * ox + oz * oz) + std::min(std::max(qx, qz), 0.0);
}

enum Seed : uint32_t {
    kSeedWarpA = 1, kSeedWarpB = 2, kSeedWobble = 3, kSeedHillBig = 11, kSeedHillMid = 12, kSeedHillSmall = 13,
    kSeedBeach = 14, kSeedCliff = 15, kSeedRidge = 16, kSeedPlateau = 17, kSeedDry = 21, kSeedForest = 31,
    kSeedSeabed = 41
};

}  // namespace

// ================================================================================================
Generator::Generator(const Definition& definition) : mDef(definition) {
    mReservationTarget.resize(mDef.reservations.size(), 0.0);
    for (size_t i = 0; i < mDef.reservations.size(); ++i) mReservationTarget[i] = reservationTarget(mDef.reservations[i]);
    buildRoads();
}

double Generator::reservationTarget(const Reservation& r) const {
    return r.useNaturalHeight ? NaturalHeight(r.center.x, r.center.z) : r.baseHeight;
}

double Generator::CoastDistance(double x, double z) const {
    const std::vector<Vec2d>& poly = mDef.coastline;
    if (poly.size() < 3) return 1.0e6;   // no coastline defined: everything is land
    const uint32_t seed = mDef.seed;
    // Domain-warp the query so the base polygon gains bays / headlands instead of straight edges.
    const double wa = mDef.coastWobble * 2.6;
    const double wx = x + wa * fbm(x / 3400.0, z / 3400.0, seed + kSeedWarpA, 3) +
                      0.30 * wa * fbm(x / 520.0, z / 520.0, seed + kSeedWarpB, 2);
    const double wz = z + wa * fbm(x / 3400.0 + 40.0, z / 3400.0 - 40.0, seed + kSeedWarpA + 7, 3) +
                      0.30 * wa * fbm(x / 520.0 - 9.0, z / 520.0 + 9.0, seed + kSeedWarpB + 7, 2);
    double best = 1.0e12;
    const size_t n = poly.size();
    for (size_t i = 0, j = n - 1; i < n; j = i++) best = std::min(best, segmentDistance(wx, wz, poly[j], poly[i]));
    const double wobble = mDef.coastWobble * 0.25 * fbm(x / 240.0, z / 240.0, seed + kSeedWobble, 3);
    best += wobble;
    return insidePolygon(wx, wz, poly) ? best : -best;
}

double Generator::NaturalHeight(double x, double z) const {
    const uint32_t seed = mDef.seed;
    const double sea = mDef.seaLevel;
    const double d = CoastDistance(x, z);

    if (d <= 0.0) {
        // Continental shelf: gentle near the shore, falling off with distance, never a void.
        double depth = 2.0 + 0.04 * (-d);
        depth = 1500.0 * std::tanh(depth / 1500.0);
        depth += 1.8 * fbm(x / 140.0, z / 140.0, seed + kSeedSeabed, 3) + 14.0 * fbm(x / 2300.0, z / 2300.0, seed + kSeedSeabed + 5, 3) *
                                                                            smoothstep(0.0, 4000.0, -d);
        return sea - std::max(depth, 0.6);
    }

    const double beachWidth = 260.0 + 170.0 * (0.5 + 0.5 * noise2(x / 700.0, z / 700.0, seed + kSeedBeach));
    const double cliff = smoothstep(0.52, 0.74, 0.5 + 0.5 * fbm(x / 2600.0, z / 2600.0, seed + kSeedCliff, 2));

    const double beachRise = 3.4 * smoothstep(0.0, beachWidth, d) * (1.0 - 0.9 * cliff);
    const double inland = smoothstep(80.0, 1200.0, d);
    const double base = 18.0 + 55.0 * smoothstep(0.0, 10000.0, d);
    const double hillFade = 0.4 + 0.6 * smoothstep(0.0, 3000.0, d);
    double hills = 38.0 * fbm(x / 2400.0, z / 2400.0, seed + kSeedHillBig, 4) +
                   13.0 * fbm(x / 650.0, z / 650.0, seed + kSeedHillMid, 4) +
                   1.4 * fbm(x / 95.0, z / 95.0, seed + kSeedHillSmall, 3);
    double above = beachRise + inland * (base + hills * hillFade);

    // Coastal cliffs: a steep rise right at the shore along the cliffy stretches of coast.
    above += cliff * 28.0 * smoothstep(10.0, 120.0, d);

    // Elevated plateaus (broad, low-frequency, with a firm edge).
    above += 22.0 * smoothstep(0.55, 0.64, 0.5 + 0.5 * fbm(x / 5200.0, z / 5200.0, seed + kSeedPlateau, 2)) *
             smoothstep(800.0, 3500.0, d);

    // Mountain ranges.
    for (const MountainRange& range : mDef.mountains) {
        const double ds = polylineDistance(x, z, range.spine);
        const double m = 1.0 - smoothstep(0.30 * range.radius, range.radius, ds);
        if (m <= 0.0) continue;
        const double r = ridged(x / 900.0, z / 900.0, seed + kSeedRidge, 5);
        above += range.height * m * (0.30 + 0.70 * r) * smoothstep(300.0, 2500.0, d);
    }

    above = std::max(above, 0.8);
    double h = sea + above;

    // Rivers carve a bed plus a shallow valley.
    for (const River& river : mDef.rivers) {
        const double ds = polylineDistance(x, z, river.points);
        if (ds > river.width * 9.0) continue;
        const double bed = river.depth * (1.0 - smoothstep(river.width * 0.5, river.width * 2.5, ds));
        const double valley = 0.35 * river.depth * (1.0 - smoothstep(river.width, river.width * 9.0, ds));
        h -= bed + valley;
    }
    return std::max(h, sea - 1.2);
}

double Generator::BaseHeight(double x, double z) const {
    const double natural = NaturalHeight(x, z);
    double result = natural;
    for (size_t i = 0; i < mDef.reservations.size(); ++i) {
        const Reservation& r = mDef.reservations[i];
        const double dd = boxDistance(x, z, r.center, r.halfSize, r.rotationDegrees);
        double w = 1.0;
        if (dd > 0.0) {
            if (dd >= r.blend) continue;
            const double s = 1.0 - dd / r.blend;
            w = s * s * (3.0 - 2.0 * s);
        }
        // Never drag the seabed / shoreline: the correction fades out toward the coast.
        w *= smoothstep(150.0, 1100.0, CoastDistance(x, z));
        result += w * (mReservationTarget[i] - natural);
    }
    return result;
}

double Generator::Height(double x, double z) const {
    const double base = BaseHeight(x, z);
    if (mRoads.empty()) return base;
    const RoadHit hit = RoadAt(x, z);
    if (!hit.valid) return base;
    // Flat across the surface, then an embankment that blends back into the land.
    const double shoulder = hit.halfWidth + 4.0 + hit.halfWidth * 0.7;
    const double w = hit.lateral <= hit.halfWidth + 0.6 ? 1.0 : 1.0 - smoothstep(hit.halfWidth + 0.6, shoulder, hit.lateral);
    return base + w * (hit.elevation - base);
}

void Generator::buildRoads() {
    mRoads.clear();
    mRoadGrid.clear();
    const double kStep = 20.0;
    for (size_t ri = 0; ri < mDef.roads.size(); ++ri) {
        const Road& road = mDef.roads[ri];
        if (road.points.size() < 2) continue;
        ResampledRoad rr;
        rr.definitionIndex = static_cast<int>(ri);
        double carry = 0.0;
        rr.points.push_back(road.points[0]);
        for (size_t i = 0; i + 1 < road.points.size(); ++i) {
            const Vec2d a = road.points[i], b = road.points[i + 1];
            const double len = std::hypot(b.x - a.x, b.z - a.z);
            if (len < 1e-6) continue;
            double t = kStep - carry;
            while (t <= len) {
                rr.points.push_back({a.x + (b.x - a.x) * t / len, a.z + (b.z - a.z) * t / len});
                t += kStep;
            }
            carry = len - (t - kStep);
        }
        if (std::hypot(rr.points.back().x - road.points.back().x, rr.points.back().z - road.points.back().z) > 1.0)
            rr.points.push_back(road.points.back());
        const size_t n = rr.points.size();
        // Profile: base height smoothed over ~240 m, slope-limited, kept above the sea.
        std::vector<double> h(n), sm(n);
        for (size_t i = 0; i < n; ++i) h[i] = BaseHeight(rr.points[i].x, rr.points[i].z);
        const int radius = road.roadClass <= 1 ? 12 : 6;
        for (size_t i = 0; i < n; ++i) {
            double sum = 0.0;
            int cnt = 0;
            for (int k = -radius; k <= radius; ++k) {
                const long j = static_cast<long>(i) + k;
                if (j < 0 || j >= static_cast<long>(n)) continue;
                sum += h[static_cast<size_t>(j)];
                ++cnt;
            }
            sm[i] = sum / cnt;
        }
        const double maxRise = (road.roadClass == 0 ? 0.05 : 0.08) * kStep;
        for (size_t i = 1; i < n; ++i) sm[i] = std::max(sm[i - 1] - maxRise, std::min(sm[i - 1] + maxRise, sm[i]));
        for (size_t i = n - 1; i-- > 0;) sm[i] = std::max(sm[i + 1] - maxRise, std::min(sm[i + 1] + maxRise, sm[i]));
        for (size_t i = 0; i < n; ++i) sm[i] = std::max(sm[i], mDef.seaLevel + 1.6);
        rr.elevation = sm;
        rr.arc.assign(n, 0.0);
        for (size_t i = 1; i < n; ++i)
            rr.arc[i] = rr.arc[i - 1] + std::hypot(rr.points[i].x - rr.points[i - 1].x, rr.points[i].z - rr.points[i - 1].z);
        const int rIdx = static_cast<int>(mRoads.size());
        const double reach = road.width * 0.5 + 4.0 + road.width * 0.35 + 6.0;
        for (size_t i = 0; i + 1 < n; ++i) {
            const double x0 = std::min(rr.points[i].x, rr.points[i + 1].x) - reach, x1 = std::max(rr.points[i].x, rr.points[i + 1].x) + reach;
            const double z0 = std::min(rr.points[i].z, rr.points[i + 1].z) - reach, z1 = std::max(rr.points[i].z, rr.points[i + 1].z) + reach;
            for (int cz = static_cast<int>(std::floor(z0 / 256.0)); cz <= static_cast<int>(std::floor(z1 / 256.0)); ++cz)
                for (int cx = static_cast<int>(std::floor(x0 / 256.0)); cx <= static_cast<int>(std::floor(x1 / 256.0)); ++cx)
                    mRoadGrid[(static_cast<int64_t>(cx) << 32) ^ static_cast<int64_t>(static_cast<uint32_t>(cz))].push_back({rIdx, static_cast<int>(i)});
        }
        mRoads.push_back(std::move(rr));
    }
}

RoadHit Generator::RoadAt(double x, double z) const {
    RoadHit best;
    if (mRoads.empty()) return best;
    const int cx = static_cast<int>(std::floor(x / 256.0)), cz = static_cast<int>(std::floor(z / 256.0));
    auto it = mRoadGrid.find((static_cast<int64_t>(cx) << 32) ^ static_cast<int64_t>(static_cast<uint32_t>(cz)));
    if (it == mRoadGrid.end()) return best;
    double bestScore = 1.0e18;
    for (const RoadSeg& rs : it->second) {
        const ResampledRoad& rr = mRoads[static_cast<size_t>(rs.road)];
        const Road& def = mDef.roads[static_cast<size_t>(rr.definitionIndex)];
        const Vec2d& a = rr.points[static_cast<size_t>(rs.seg)];
        const Vec2d& b = rr.points[static_cast<size_t>(rs.seg) + 1];
        const double vx = b.x - a.x, vz = b.z - a.z;
        const double len2 = vx * vx + vz * vz;
        double t = len2 > 0.0 ? ((x - a.x) * vx + (z - a.z) * vz) / len2 : 0.0;
        t = clamp01(t);
        const double dx = x - (a.x + vx * t), dz = z - (a.z + vz * t);
        const double d = std::sqrt(dx * dx + dz * dz);
        const double half = def.width * 0.5;
        const double shoulder = half + 4.0 + half * 0.7;
        if (d > shoulder) continue;
        const double score = d - half;   // nearest road edge wins
        if (score < bestScore) {
            bestScore = score;
            best.valid = true;
            best.road = rr.definitionIndex;
            best.lateral = d;
            best.halfWidth = half;
            const size_t i = static_cast<size_t>(rs.seg);
            best.elevation = rr.elevation[i] + (rr.elevation[i + 1] - rr.elevation[i]) * t;
            best.along = rr.arc[i] + (rr.arc[i + 1] - rr.arc[i]) * t;
            const double l = std::sqrt(len2);
            best.tangent = l > 0.0 ? Vec2d{vx / l, vz / l} : Vec2d{1.0, 0.0};
        }
    }
    return best;
}

double Generator::Slope(double x, double z, double step) const {
    const double hx = Height(x + step, z) - Height(x - step, z);
    const double hz = Height(x, z + step) - Height(x, z - step);
    return std::sqrt(hx * hx + hz * hz) / (2.0 * step);
}

double Generator::ExclusionAt(double x, double z, int* outIndex) const {
    double best = 0.0;
    int index = -1;
    for (size_t i = 0; i < mDef.reservations.size(); ++i) {
        const Reservation& r = mDef.reservations[i];
        if (!r.protectedZone) continue;
        const double dd = boxDistance(x, z, r.center, r.halfSize, r.rotationDegrees) - r.exclusionMargin;
        const double e = dd <= 0.0 ? 1.0 : 1.0 - smoothstep(0.0, 60.0, dd);
        if (e > best) { best = e; index = static_cast<int>(i); }
    }
    if (outIndex) *outIndex = index;
    return best;
}

double Generator::RiverAt(double x, double z) const {
    double river = 0.0;
    for (const River& rv : mDef.rivers) {
        const double ds = polylineDistance(x, z, rv.points);
        river = std::max(river, 1.0 - smoothstep(rv.width * 0.6, rv.width * 1.6, ds));
    }
    return river;
}

int Generator::RegionAt(double x, double z) const {
    for (size_t i = 0; i < mDef.regions.size(); ++i)
        if (mDef.regions[i].polygon.size() >= 3 && insidePolygon(x, z, mDef.regions[i].polygon)) return static_cast<int>(i);
    return -1;
}

Sample Generator::Evaluate(double x, double z) const {
    Sample s = EvaluateKnown(x, z, Height(x, z), Slope(x, z));
    s.natural = NaturalHeight(x, z);
    return s;
}

Sample Generator::EvaluateKnown(double x, double z, double height, double slope) const {
    const uint32_t seed = mDef.seed;
    Sample s;
    s.natural = height;
    s.height = height;
    s.coastDistance = CoastDistance(x, z);
    s.region = RegionAt(x, z);
    s.exclusion = static_cast<float>(ExclusionAt(x, z));
    {
        const RoadHit rh = RoadAt(x, z);
        if (rh.valid) s.road = static_cast<float>(1.0 - smoothstep(rh.halfWidth + 2.0, rh.halfWidth + 9.0, rh.lateral));
    }
    const double d = s.coastDistance;
    const double alt = s.height - mDef.seaLevel;
    const double cliff = smoothstep(0.52, 0.74, 0.5 + 0.5 * fbm(x / 2600.0, z / 2600.0, seed + kSeedCliff, 2));

    double river = 0.0;
    for (const River& rv : mDef.rivers) {
        const double ds = polylineDistance(x, z, rv.points);
        river = std::max(river, 1.0 - smoothstep(rv.width * 0.6, rv.width * 1.6, ds));
    }
    s.river = static_cast<float>(river);

    if (d <= 0.0) {
        s.sand = 1.0f;   // seabed
        return s;
    }

    const double beachWidth = 260.0 + 170.0 * (0.5 + 0.5 * noise2(x / 700.0, z / 700.0, seed + kSeedBeach));
    double sand = (1.0 - smoothstep(0.0, beachWidth * 1.4, d)) * (1.0 - 0.85 * cliff);
    for (const SandZone& zone : mDef.sandZones) {
        const double dist = std::hypot(x - zone.center.x, z - zone.center.z);
        sand = std::max(sand, 1.0 - smoothstep(0.6 * zone.radius, zone.radius, dist));
    }
    sand = std::max(sand, 0.9 * smoothstep(0.62, 0.72, 0.5 + 0.5 * fbm(x / 1800.0, z / 1800.0, seed + kSeedDry, 3)) *
                              smoothstep(600.0, 2000.0, d));
    sand *= 1.0 - smoothstep(0.35, 0.70, slope);
    sand = std::max(sand, river * 0.35);

    double rock = smoothstep(0.45, 0.90, slope) + cliff * (1.0 - smoothstep(0.0, 400.0, d)) * 0.6 +
                  0.7 * smoothstep(110.0, 220.0, alt);
    rock = clamp01(rock);

    // Forest regions: a big warped field decides dense woodland / open woodland / meadow, a smaller one breaks
    // the edges into clearings; the two have different scales so patches never repeat at one size.
    const double wx = x + 900.0 * fbm(x / 3000.0 + 7.0, z / 3000.0, seed + kSeedForest + 3, 2);
    const double wz = z + 900.0 * fbm(x / 3000.0, z / 3000.0 - 5.0, seed + kSeedForest + 4, 2);
    const double region = 0.5 + 0.5 * fbm(wx / 6500.0, wz / 6500.0, seed + kSeedForest, 3);
    const double detail = 0.5 + 0.5 * fbm(wx / 700.0, wz / 700.0, seed + kSeedForest + 9, 3);
    const double mask = 0.68 * region + 0.32 * detail;
    double density = smoothstep(0.34, 0.50, mask) * (0.40 + 0.60 * smoothstep(0.42, 0.72, region));
    density *= 1.0 - clamp01(sand * 1.2);
    density *= 1.0 - smoothstep(0.35, 0.60, slope);
    density *= smoothstep(120.0, 500.0, d);
    density *= 1.0 - smoothstep(180.0, 280.0, alt);
    density *= 1.0 - 0.9 * river;
    density *= 1.0 - s.exclusion;

    s.sand = static_cast<float>(sand);
    s.rock = static_cast<float>(rock);
    s.forestDensity = static_cast<float>(clamp01(density));
    s.forestFloor = static_cast<float>(clamp01(density * 1.8));
    s.grass = static_cast<float>(std::max(0.0, 1.0 - sand - rock - s.forestFloor));
    return s;
}

Generator::SectorId Generator::SectorAt(double x, double z) const {
    SectorId id;
    id.x = static_cast<int32_t>(std::floor(x / mDef.sectorSize));
    id.z = static_cast<int32_t>(std::floor(z / mDef.sectorSize));
    return id;
}

uint64_t Generator::SectorKey(SectorId id) const {
    return (static_cast<uint64_t>(static_cast<uint32_t>(id.x + 1000000)) << 32) | static_cast<uint32_t>(id.z + 1000000);
}

// ================================================================================================
Definition DefaultChimpville() {
    Definition d;
    d.version = 1;
    d.seed = 1337;
    d.sectorSize = 256.0;
    d.boundsMin = {-12000.0, -12000.0};
    d.boundsMax = {20000.0, 20000.0};
    d.seaLevel = -22.0;
    d.coastWobble = 380.0;

    // Land polygon (+X east, +Z south). Western coast with an irregular bay around Adekomo, bending
    // south-west toward Onaie Anaketane. The polygon runs far past the playable window on the other
    // three sides, so those edges are inland continuations (future expansion), never shorelines.
    d.coastline = {
        {-3000, -60000}, {-3200, -14000}, {-3900, -10000}, {-3000, -7500}, {-4500, -5200}, {-3900, -3900},
        {-3300, -2800},  {-2700, -1800},  {-2600, -700},   {-2550, 600},   {-2650, 1800},  {-2900, 2800},
        {-3500, 3500},   {-4300, 4300},   {-5000, 5600},   {-5200, 8000},  {-7800, 11000},
        {-10500, 15000}, {-12500, 20000}, {-14000, 60000}, {90000, 60000}, {90000, -60000}};

    auto rect = [](double x0, double z0, double x1, double z1) {
        return std::vector<Vec2d>{{x0, z0}, {x1, z0}, {x1, z1}, {x0, z1}};
    };
    d.regions.push_back({"adekomo", "Adekomo", 4, rect(-14000, -5500, 8000, 6500)});
    d.regions.push_back({"hikawe", "Hikawe", 0, rect(-14000, -14000, 8000, -5500)});
    d.regions.push_back({"kakeseto", "Kakeseto", 0, rect(8000, -14000, 22000, 2500)});
    d.regions.push_back({"anebonide", "Anebonide", 4, rect(8000, 2500, 22000, 22000)});
    d.regions.push_back({"onaie_anaketane", "Onaie Anaketane", 0, rect(-14000, 6500, 8000, 22000)});

    Reservation mall;
    mall.id = "mall";
    mall.region = "adekomo";
    mall.center = {12.0, -14.0};          // centre of the existing Mall 1 footprint in Main2.scene
    mall.halfSize = {400.0, 400.0};       // 800 x 800 m, configurable
    mall.baseHeight = 0.0;                // the mall floor sits at world Y 0
    mall.blend = 1300.0;
    d.reservations.push_back(mall);

    Reservation soul;
    soul.id = "waking_soul";
    soul.region = "anebonide";
    soul.center = {13000.0, 10000.0};
    soul.halfSize = {1000.0, 1000.0};     // 2 x 2 km, configurable
    soul.useNaturalHeight = true;         // base elevation is configurable: set baseHeight + useNaturalHeight=false
    soul.blend = 1800.0;
    d.reservations.push_back(soul);

    d.mountains.push_back({"kakeseto_ridge", {{7000, -10500}, {11000, -6500}, {15000, -7500}, {18500, -3500}}, 1900.0, 230.0});
    d.mountains.push_back({"hikawe_hills", {{-1500, -11000}, {2500, -8500}}, 1500.0, 120.0});
    d.mountains.push_back({"south_range", {{-2000, 14000}, {3000, 16500}}, 1700.0, 140.0});

    d.rivers.push_back({"adekomo_river", {{8000, -7000}, {4500, -4800}, {2000, -3000}, {-1000, -2500}, {-3200, -2200}}, 22.0, 6.0});
    d.rivers.push_back({"kakeseto_river",
                        {{14000, -6000}, {13500, -1000}, {11000, 3000}, {6000, 7000}, {1000, 9000}, {-4500, 9500}, {-6800, 9800}},
                        30.0, 7.0});

    // Road network (see CHIMPVILLE_TASKS.md): ring road around the mall reservation, a coastal road to the Adekomo bay,
    // a north highway and a south-east highway toward Anebonide (ending at the edge of The Waking Soul reservation).
    auto road = [&](const char* id, int cls, double width, bool lit, std::vector<Vec2d> p) {
        Road r; r.id = id; r.roadClass = cls; r.width = width; r.lit = lit; r.points = std::move(p);
        d.roads.push_back(r);
    };
    road("mall_ring", 1, 10.0, true, {{-470, -480}, {480, -480}, {490, 460}, {-470, 450}, {-470, -480}});
    road("coast_road", 1, 10.0, true, {{-470, -20}, {-1000, -60}, {-1500, -30}, {-2100, 40}, {-2450, 80}});
    road("north_highway", 0, 16.0, false, {{10, -480}, {-80, -1500}, {-200, -3000}, {250, -5000}, {120, -8000}, {-100, -12500}});
    road("southeast_highway", 0, 16.0, false, {{10, 450}, {200, 1800}, {900, 3500}, {2400, 5200}, {4600, 7000}, {7200, 8800}, {10000, 9800}, {11900, 10000}});
    road("east_road", 2, 7.0, false, {{490, -10}, {1800, -300}, {3500, -900}, {6000, -2200}, {9000, -3000}});
    // Points of interest: spawns, physical multiplayer lobbies, quick-travel destinations (editable in the file).
    auto poi = [&](const char* id, const char* kind, double x, double z, double yaw, double radius, bool travel) {
        PointOfInterest p; p.id = id; p.kind = kind; p.position = {x, z}; p.yawDegrees = yaw; p.radius = radius; p.quickTravel = travel;
        d.pois.push_back(p);
    };
    poi("main_spawn", "spawn", 12.0, 520.0, 180.0, 60.0, true);           // south plaza of the mall ring road
    poi("mall_front", "lobby", 12.0, -540.0, 0.0, 120.0, true);           // north entrance plaza, large physical lobby
    poi("coastal_plaza", "lobby", -2380.0, 80.0, 270.0, 90.0, true);      // end of the coast road, Adekomo bay
    poi("adekomo_beach", "lobby", -3300.0, 2800.0, 270.0, 150.0, true);   // sandy recreation area
    poi("forest_clearing", "lobby", 3800.0, -3100.0, 0.0, 90.0, true);    // future clearing lobby
    poi("waking_soul_entrance", "landmark", 11850.0, 10000.0, 90.0, 60.0, true);   // road end at the edge of The Waking Soul reservation
    d.sandZones.push_back({"adekomo_beach", {-3300, 2800}, 700.0});
    d.sandZones.push_back({"coastal_plaza", {-5000, 6800}, 500.0});
    d.sandZones.push_back({"dune_plain", {4500, 12500}, 1200.0});
    return d;
}

// ================================================================================================
namespace {
std::string pts(const std::vector<Vec2d>& v) {
    std::ostringstream o;
    for (size_t i = 0; i < v.size(); ++i) o << (i ? " " : "") << v[i].x << "," << v[i].z;
    return o.str();
}
std::vector<Vec2d> readPts(const std::string& s) {
    std::vector<Vec2d> out;
    std::istringstream in(s);
    std::string tok;
    while (in >> tok) {
        Vec2d p;
        if (std::sscanf(tok.c_str(), "%lf,%lf", &p.x, &p.z) == 2) out.push_back(p);
    }
    return out;
}
std::vector<std::string> split(const std::string& s, char c) {
    std::vector<std::string> out;
    std::string cur;
    for (char ch : s) {
        if (ch == c) { out.push_back(cur); cur.clear(); } else cur += ch;
    }
    out.push_back(cur);
    return out;
}
Vec2d readVec(const std::string& s) {
    Vec2d v;
    std::sscanf(s.c_str(), "%lf,%lf", &v.x, &v.z);
    return v;
}
}  // namespace

std::string Serialize(const Definition& d) {
    std::ostringstream o;
    o.precision(10);
    o << "# Chimpville world definition (.moduworld). +X east, +Z south, metres. Layers are separate on purpose.\n";
    o << "moduworld " << d.version << "\n";
    o << "seed " << d.seed << "\n";
    o << "sectorSize " << d.sectorSize << "\n";
    o << "bounds " << d.boundsMin.x << "," << d.boundsMin.z << " " << d.boundsMax.x << "," << d.boundsMax.z << "\n";
    o << "seaLevel " << d.seaLevel << "\n";
    o << "coastWobble " << d.coastWobble << "\n";
    o << "coast " << pts(d.coastline) << "\n";
    for (const Region& r : d.regions) o << "region " << r.id << "|" << r.name << "|" << r.developmentLevel << "|" << pts(r.polygon) << "\n";
    for (const Reservation& r : d.reservations)
        o << "reservation " << r.id << "|" << r.region << "|" << r.center.x << "," << r.center.z << "|" << r.halfSize.x << ","
          << r.halfSize.z << "|" << r.rotationDegrees << "|" << r.baseHeight << "|" << (r.useNaturalHeight ? 1 : 0) << "|" << r.blend
          << "|" << r.exclusionMargin << "|" << (r.protectedZone ? 1 : 0) << "\n";
    for (const MountainRange& m : d.mountains) o << "mountain " << m.id << "|" << m.radius << "|" << m.height << "|" << pts(m.spine) << "\n";
    for (const River& r : d.rivers) o << "river " << r.id << "|" << r.width << "|" << r.depth << "|" << pts(r.points) << "\n";
    for (const PointOfInterest& p : d.pois) o << "poi " << p.id << "|" << p.kind << "|" << p.position.x << "," << p.position.z << "|" << p.yawDegrees << "|" << p.radius << "|" << (p.quickTravel ? 1 : 0) << "\n";
    for (const Road& r : d.roads) o << "road " << r.id << "|" << r.roadClass << "|" << r.width << "|" << (r.lit ? 1 : 0) << "|" << pts(r.points) << "\n";
    for (const SandZone& z : d.sandZones) o << "sand " << z.id << "|" << z.center.x << "," << z.center.z << "|" << z.radius << "\n";
    return o.str();
}

bool Parse(const std::string& text, Definition& out, std::string* error) {
    Definition d;
    d.coastline.clear();
    std::istringstream in(text);
    std::string line;
    int lineNo = 0;
    auto fail = [&](const std::string& why) {
        if (error) *error = "line " + std::to_string(lineNo) + ": " + why;
        return false;
    };
    bool header = false;
    while (std::getline(in, line)) {
        ++lineNo;
        if (line.empty() || line[0] == '#') continue;
        const size_t sp = line.find(' ');
        const std::string key = line.substr(0, sp);
        const std::string rest = sp == std::string::npos ? "" : line.substr(sp + 1);
        if (key == "moduworld") { d.version = static_cast<uint32_t>(std::stoul(rest)); header = true; }
        else if (!header) return fail("missing 'moduworld' header");
        else if (key == "seed") d.seed = static_cast<uint32_t>(std::stoul(rest));
        else if (key == "sectorSize") d.sectorSize = std::stod(rest);
        else if (key == "bounds") {
            std::istringstream b(rest);
            std::string a, c;
            b >> a >> c;
            d.boundsMin = readVec(a);
            d.boundsMax = readVec(c);
        }
        else if (key == "seaLevel") d.seaLevel = std::stod(rest);
        else if (key == "coastWobble") d.coastWobble = std::stod(rest);
        else if (key == "coast") d.coastline = readPts(rest);
        else if (key == "region") {
            auto f = split(rest, '|');
            if (f.size() < 4) return fail("region needs id|name|level|points");
            Region r;
            r.id = f[0]; r.name = f[1]; r.developmentLevel = std::stoi(f[2]); r.polygon = readPts(f[3]);
            d.regions.push_back(r);
        } else if (key == "reservation") {
            auto f = split(rest, '|');
            if (f.size() < 10) return fail("reservation needs 10 fields");
            Reservation r;
            r.id = f[0]; r.region = f[1]; r.center = readVec(f[2]); r.halfSize = readVec(f[3]);
            r.rotationDegrees = std::stod(f[4]); r.baseHeight = std::stod(f[5]); r.useNaturalHeight = f[6] == "1";
            r.blend = std::stod(f[7]); r.exclusionMargin = std::stod(f[8]); r.protectedZone = f[9] == "1";
            d.reservations.push_back(r);
        } else if (key == "mountain") {
            auto f = split(rest, '|');
            if (f.size() < 4) return fail("mountain needs id|radius|height|points");
            MountainRange m;
            m.id = f[0]; m.radius = std::stod(f[1]); m.height = std::stod(f[2]); m.spine = readPts(f[3]);
            d.mountains.push_back(m);
        } else if (key == "river") {
            auto f = split(rest, '|');
            if (f.size() < 4) return fail("river needs id|width|depth|points");
            River r;
            r.id = f[0]; r.width = std::stod(f[1]); r.depth = std::stod(f[2]); r.points = readPts(f[3]);
            d.rivers.push_back(r);
        } else if (key == "poi") {
            auto f = split(rest, '|');
            if (f.size() < 6) return fail("poi needs id|kind|position|yaw|radius|travel");
            PointOfInterest p;
            p.id = f[0]; p.kind = f[1]; p.position = readVec(f[2]); p.yawDegrees = std::stod(f[3]); p.radius = std::stod(f[4]); p.quickTravel = f[5] == "1";
            d.pois.push_back(p);
        } else if (key == "road") {
            auto f = split(rest, '|');
            if (f.size() < 5) return fail("road needs id|class|width|lit|points");
            Road r;
            r.id = f[0]; r.roadClass = std::stoi(f[1]); r.width = std::stod(f[2]); r.lit = f[3] == "1"; r.points = readPts(f[4]);
            d.roads.push_back(r);
        } else if (key == "sand") {
            auto f = split(rest, '|');
            if (f.size() < 3) return fail("sand needs id|center|radius");
            SandZone z;
            z.id = f[0]; z.center = readVec(f[1]); z.radius = std::stod(f[2]);
            d.sandZones.push_back(z);
        }
        // Unknown keys are ignored so newer files still load.
    }
    if (!header) { if (error) *error = "not a .moduworld file"; return false; }
    out = d;
    return true;
}

bool SaveFile(const Definition& def, const std::string& path) {
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f) return false;
    f << Serialize(def);
    return static_cast<bool>(f);
}

bool LoadFile(const std::string& path, Definition& out, std::string* error) {
    std::ifstream f(path, std::ios::binary);
    if (!f) { if (error) *error = "cannot open " + path; return false; }
    std::stringstream ss;
    ss << f.rdbuf();
    try {
        return Parse(ss.str(), out, error);
    } catch (const std::exception& e) {
        if (error) *error = e.what();
        return false;
    }
}

void BuildTile(const Generator& gen, double cx, double cz, double size, int res, int splatRes, TileData& out) {
    res = std::max(res, 2);
    splatRes = std::max(splatRes, 2);
    const double x0 = cx - size * 0.5, z0 = cz - size * 0.5;
    const double cell = size / static_cast<double>(res - 1);
    std::vector<double> h(static_cast<size_t>(res) * static_cast<size_t>(res));
    double lo = 1.0e18, hi = -1.0e18;
    for (int j = 0; j < res; ++j) {
        for (int i = 0; i < res; ++i) {
            const double v = gen.Height(x0 + i * cell, z0 + j * cell);
            h[static_cast<size_t>(j) * res + i] = v;
            lo = std::min(lo, v);
            hi = std::max(hi, v);
        }
    }
    const double range = std::max(hi - lo, 1.0);
    out.minHeight = static_cast<float>(lo);
    out.maxHeight = static_cast<float>(lo + range);
    out.heights.resize(h.size());
    for (size_t k = 0; k < h.size(); ++k) out.heights[k] = static_cast<float>((h[k] - lo) / range);

    out.splat.assign(static_cast<size_t>(splatRes) * static_cast<size_t>(splatRes) * 4u, 0);
    auto at = [&](int i, int j) {
        i = std::max(0, std::min(res - 1, i));
        j = std::max(0, std::min(res - 1, j));
        return h[static_cast<size_t>(j) * res + i];
    };
    for (int j = 0; j < splatRes; ++j) {
        for (int i = 0; i < splatRes; ++i) {
            const double u = (i + 0.5) / splatRes, v = (j + 0.5) / splatRes;
            const double x = x0 + u * size, z = z0 + v * size;
            const double fi = u * (res - 1), fj = v * (res - 1);
            const int gi = static_cast<int>(fi + 0.5), gj = static_cast<int>(fj + 0.5);
            const double dx = (at(gi + 1, gj) - at(gi - 1, gj)) / (2.0 * cell);
            const double dz = (at(gi, gj + 1) - at(gi, gj - 1)) / (2.0 * cell);
            const double height = at(gi, gj);
            const Sample sm = gen.EvaluateKnown(x, z, height, std::sqrt(dx * dx + dz * dz));
            float rockW = sm.rock, grassW = sm.grass, forestW = sm.forestFloor, sandW = sm.sand;
            // Road corridors: no grass / forest floor under the surface (and far tiles read roads as grey lines).
            if (sm.road > (size >= 500.0 ? 0.5f : 0.6f)) { rockW = 3.0f; grassW = forestW = sandW = 0.0f; }
            // Coarse tiles: the forest is drawn by impostors, whose gaps should read as canopy green, not leaf-litter brown.
            if (size >= 1000.0) { grassW += forestW; forestW = 0.0f; }
            const double sum = grassW + forestW + sandW + rockW + 1e-6;
            uint8_t* px = &out.splat[(static_cast<size_t>(j) * splatRes + i) * 4u];
            px[0] = static_cast<uint8_t>(std::min(255.0, 255.0 * grassW / sum + 0.5));
            px[1] = static_cast<uint8_t>(std::min(255.0, 255.0 * forestW / sum + 0.5));
            px[2] = static_cast<uint8_t>(std::min(255.0, 255.0 * sandW / sum + 0.5));
            px[3] = static_cast<uint8_t>(std::min(255.0, 255.0 * rockW / sum + 0.5));
        }
    }
}

}  // namespace World
