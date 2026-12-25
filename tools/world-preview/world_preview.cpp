// Offline preview + self-test for src/World/WorldGenerator (no GL, no engine).
//   g++ -std=c++14 -O2 -I src tools/world-preview/world_preview.cpp src/World/WorldGenerator.cpp -o world_preview
//   ./world_preview [--def file.moduworld] [--write-def out.moduworld] [--out preview.ppm] [--size 1024]
//                   [--center x,z --extent metres]   (zoomed view)   [--pad 20000]  (extra metres around the bounds)
#include "World/WorldGenerator.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using namespace World;

int main(int argc, char** argv) {
    std::string defPath, writeDef, out = "preview.ppm";
    int size = 1024;
    double cx = 0, cz = 0, extent = 0, pad = 0;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&]() { return i + 1 < argc ? std::string(argv[++i]) : std::string(); };
        if (a == "--def") defPath = next();
        else if (a == "--write-def") writeDef = next();
        else if (a == "--out") out = next();
        else if (a == "--size") size = std::atoi(next().c_str());
        else if (a == "--center") std::sscanf(next().c_str(), "%lf,%lf", &cx, &cz);
        else if (a == "--extent") extent = std::atof(next().c_str());
        else if (a == "--pad") pad = std::atof(next().c_str());
    }
    Definition def = DefaultChimpville();
    if (!defPath.empty()) {
        std::string err;
        if (!LoadFile(defPath, def, &err)) { std::fprintf(stderr, "load failed: %s\n", err.c_str()); return 1; }
    }
    if (!writeDef.empty()) {
        if (!SaveFile(def, writeDef)) { std::fprintf(stderr, "write failed\n"); return 1; }
        std::printf("wrote %s\n", writeDef.c_str());
    }
    Generator gen(def);

    // ---- self-tests -------------------------------------------------------------------------------
    int failures = 0;
    {   // round trip
        Definition back; std::string err;
        if (!Parse(Serialize(def), back, &err) || Serialize(back) != Serialize(def)) { std::printf("FAIL round-trip %s\n", err.c_str()); ++failures; }
        else std::printf("ok   .moduworld round-trip\n");
    }
    {   // determinism + independence from bounds
        Definition bigger = def; bigger.boundsMin = {-64000, -64000}; bigger.boundsMax = {64000, 64000};
        Generator g2(bigger);
        double maxDiff = 0;
        for (int i = 0; i < 2000; ++i) {
            double x = -9000 + 17.31 * i, z = -7000 + 11.7 * i;
            maxDiff = std::max(maxDiff, std::abs(gen.Height(x, z) - g2.Height(x, z)));
            if (gen.Height(x, z) != Generator(def).Height(x, z)) { ++failures; break; }
        }
        std::printf("%s  height unchanged when world bounds grow 32km -> 128km (max diff %.3g m), repeatable\n", maxDiff == 0 ? "ok  " : "FAIL", maxDiff);
        if (maxDiff != 0) ++failures;
    }
    {   // mall + soul reservations
        for (const Reservation& r : def.reservations) {
            double lo = 1e9, hi = -1e9;
            for (int i = 0; i <= 40; ++i) for (int j = 0; j <= 40; ++j) {
                double x = r.center.x + (i / 20.0 - 1) * r.halfSize.x, z = r.center.z + (j / 20.0 - 1) * r.halfSize.z;
                double h = gen.Height(x, z); lo = std::min(lo, h); hi = std::max(hi, h);
            }
            std::printf("%s  reservation %-12s core height %.3f..%.3f m (flat when equal), exclusion@centre %.2f\n",
                        hi - lo < 1e-6 ? "ok  " : "FAIL", r.id.c_str(), lo, hi, gen.ExclusionAt(r.center.x, r.center.z));
            if (hi - lo >= 1e-6) ++failures;
        }
        std::printf("info mall floor %.2f m; waking soul floor %.2f m; mall-to-soul %.0f m\n", gen.Height(12, -14),
                    gen.Height(13000, 10000), std::hypot(13000 - 12, 10000 + 14));
    }
    {   // max slope in the blend ring around reservations (walkability / no visible platform)
        for (const Reservation& r : def.reservations) {
            std::vector<double> slopes;
            for (int k = 0; k < 360; ++k) {
                double a = k * 3.14159265 / 180.0;
                for (double ring = 0; ring <= r.blend; ring += 50) {
                    double R = std::max(r.halfSize.x, r.halfSize.z) * 1.0 + ring;
                    slopes.push_back(gen.Slope(r.center.x + std::cos(a) * R, r.center.z + std::sin(a) * R));
                }
            }
            std::sort(slopes.begin(), slopes.end());
            double p50 = slopes[slopes.size() / 2], p95 = slopes[slopes.size() * 95 / 100], mx = slopes.back();
            std::printf("info reservation %-12s blend-ring slope median %.1f%% p95 %.1f%% max %.1f%% (%.1f deg)\n", r.id.c_str(), p50 * 100, p95 * 100, mx * 100, std::atan(mx) * 57.2958);
        }
    }
    {   // roads: elevation profile smoothness + slope along the centreline, carve flatness across the surface
        for (const ResampledRoad& rr : gen.roads()) {
            const Road& def = gen.definition().roads[static_cast<size_t>(rr.definitionIndex)];
            double worst = 0;
            for (size_t i = 1; i < rr.points.size(); ++i) worst = std::max(worst, std::abs(rr.elevation[i] - rr.elevation[i - 1]) / 20.0);
            double acrossErr = 0;
            for (size_t i = 1; i + 1 < rr.points.size(); i += 5) {
                const double tx = rr.points[i + 1].x - rr.points[i - 1].x, tz = rr.points[i + 1].z - rr.points[i - 1].z;
                const double l = std::hypot(tx, tz);
                const double nx = -tz / l, nz = tx / l;
                const double h0 = gen.Height(rr.points[i].x, rr.points[i].z);
                for (double o = -def.width * 0.45; o <= def.width * 0.45; o += def.width * 0.45)
                    acrossErr = std::max(acrossErr, std::abs(gen.Height(rr.points[i].x + nx * o, rr.points[i].z + nz * o) - h0));
            }
            std::printf("%s  road %-18s %5.0f m, max grade %.1f%%, max height difference across surface %.3f m\n",
                        worst < 0.09 && acrossErr < 0.35 ? "ok  " : "WARN", def.id.c_str(), rr.arc.back(), worst * 100, acrossErr);
        }
    }
    {   // biome coverage over the land of the footprint (forest classes follow the spec's trees-per-hectare bands)
        long land = 0, sparse = 0, medium = 0, dense = 0, vdense = 0, sandy = 0;
        for (double x = def.boundsMin.x; x < def.boundsMax.x; x += 160) for (double z = def.boundsMin.z; z < def.boundsMax.z; z += 160) {
            Sample sm = gen.Evaluate(x, z);
            if (sm.height <= def.seaLevel) continue;
            ++land;
            const double tph = 1100.0 * std::pow(std::max(0.0, (double)sm.forestDensity), 1.25);
            if (tph >= 900) ++vdense; else if (tph >= 500) ++dense; else if (tph >= 250) ++medium; else if (tph >= 100) ++sparse;
            if (sm.sand > 0.5) ++sandy;
        }
        std::printf("info land cover: very dense %.1f%%, dense %.1f%%, medium %.1f%%, sparse %.1f%%, treeless %.1f%%, sand>0.5 %.1f%%\n",
                    100.0 * vdense / land, 100.0 * dense / land, 100.0 * medium / land, 100.0 * sparse / land,
                    100.0 * (land - vdense - dense - medium - sparse) / land, 100.0 * sandy / land);
    }
    {   // land fraction of the footprint
        long land = 0, total = 0;
        for (double x = def.boundsMin.x; x < def.boundsMax.x; x += 200) for (double z = def.boundsMin.z; z < def.boundsMax.z; z += 200) { ++total; land += gen.IsLand(x, z); }
        std::printf("info footprint %.0f x %.0f m, land %.1f%%\n", def.footprintWidth(), def.footprintDepth(), 100.0 * land / total);
    }

    // ---- render -----------------------------------------------------------------------------------
    double minX = def.boundsMin.x - pad, maxX = def.boundsMax.x + pad, minZ = def.boundsMin.z - pad, maxZ = def.boundsMax.z + pad;
    if (extent > 0) { minX = cx - extent / 2; maxX = cx + extent / 2; minZ = cz - extent / 2; maxZ = cz + extent / 2; }
    const double mpp = (maxX - minX) / size;
    std::vector<unsigned char> img(static_cast<size_t>(size) * size * 3);
    std::vector<double> H(static_cast<size_t>(size) * size);
    for (int j = 0; j < size; ++j) for (int i = 0; i < size; ++i) H[static_cast<size_t>(j) * size + i] = gen.Height(minX + (i + 0.5) * mpp, minZ + (j + 0.5) * mpp);
    for (int j = 0; j < size; ++j) for (int i = 0; i < size; ++i) {
        double x = minX + (i + 0.5) * mpp, z = minZ + (j + 0.5) * mpp;
        Sample s = gen.Evaluate(x, z);
        double h = s.height;
        auto at = [&](int ii, int jj) { ii = std::max(0, std::min(size - 1, ii)); jj = std::max(0, std::min(size - 1, jj)); return H[static_cast<size_t>(jj) * size + ii]; };
        double dx = (at(i + 1, j) - at(i - 1, j)) / (2 * mpp), dz = (at(i, j + 1) - at(i, j - 1)) / (2 * mpp);
        double shade = 0.75 + 0.9 * (-0.6 * dx - 0.5 * dz) * std::max(1.0, 300.0 / std::max(mpp, 1.0)) * 0.35;
        shade = std::max(0.35, std::min(1.35, shade));
        double r, g, b;
        if (h <= def.seaLevel) {
            double depth = std::min(1.0, (def.seaLevel - h) / 400.0);
            r = 0.10 * (1 - depth) + 0.02; g = 0.38 * (1 - depth) + 0.08; b = 0.62 * (1 - depth) + 0.22;
            shade = 1;
        } else {
            double tot = s.sand + s.grass + s.forestFloor + s.rock + 1e-6;
            r = (s.sand * 0.86 + s.grass * 0.36 + s.forestFloor * 0.10 + s.rock * 0.45) / tot;
            g = (s.sand * 0.78 + s.grass * 0.55 + s.forestFloor * 0.30 + s.rock * 0.43) / tot;
            b = (s.sand * 0.52 + s.grass * 0.20 + s.forestFloor * 0.12 + s.rock * 0.40) / tot;
            if (s.river > 0.2) { r = 0.15; g = 0.4; b = 0.7; }
            if (s.road > 0.5) { r = 0.78; g = 0.72; b = 0.2; }
        }
        r *= shade; g *= shade; b *= shade;
        if (s.exclusion > 0.5) { r = r * 0.5 + 0.5; g *= 0.5; b = b * 0.5 + 0.25; }   // protected reservations: magenta tint
        // sector grid hint every 8 km, bounds outline
        if (std::fmod(std::abs(x), 8000.0) < mpp || std::fmod(std::abs(z), 8000.0) < mpp) { r = r * 0.8 + 0.1; g = g * 0.8 + 0.1; b = b * 0.8 + 0.1; }
        if ((std::abs(x - def.boundsMin.x) < mpp || std::abs(x - def.boundsMax.x) < mpp) && z > def.boundsMin.z && z < def.boundsMax.z) { r = 1; g = 1; b = 0; }
        if ((std::abs(z - def.boundsMin.z) < mpp || std::abs(z - def.boundsMax.z) < mpp) && x > def.boundsMin.x && x < def.boundsMax.x) { r = 1; g = 1; b = 0; }
        unsigned char* p = &img[(static_cast<size_t>(j) * size + i) * 3];
        p[0] = static_cast<unsigned char>(255 * std::max(0.0, std::min(1.0, r)));
        p[1] = static_cast<unsigned char>(255 * std::max(0.0, std::min(1.0, g)));
        p[2] = static_cast<unsigned char>(255 * std::max(0.0, std::min(1.0, b)));
    }
    FILE* f = std::fopen(out.c_str(), "wb");
    if (!f) return 1;
    std::fprintf(f, "P6\n%d %d\n255\n", size, size);
    std::fwrite(img.data(), 1, img.size(), f);
    std::fclose(f);
    std::printf("wrote %s (%.1f m/pixel)\n", out.c_str(), mpp);
    std::printf(failures ? "SELF-TEST FAILURES: %d\n" : "all self-tests passed\n", failures);
    return failures ? 2 : 0;
}
