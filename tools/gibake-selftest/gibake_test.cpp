// Packed .modugi files: what goes in comes out, plain files still load, damaged files are refused.
//   gibake_test                      self-test
//   gibake_test --pack in out        rewrites one bake in the packed format (lossless)
#include "GIBakeFile.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <random>
#include <string>

namespace {
void Require(bool ok, const char* what) {
    if (ok) return;
    std::fprintf(stderr, "FAIL: %s\n", what);
    std::exit(1);
}
std::vector<uint8_t> ReadFile(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}
void WriteFile(const std::string& path, const std::vector<uint8_t>& bytes) {
    std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char*>(bytes.data()),
                                                static_cast<std::streamsize>(bytes.size()));
}
double Ms(std::chrono::steady_clock::time_point from) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count();
}
GIBakeData MakeBake(int size, int noise, std::mt19937& random) {
    GIBakeData bake;
    bake.dims = glm::ivec3(size, size / 2 + 1, size);
    bake.spacing = 0.5f;
    bake.hasDirect = true;
    bake.grid.resize(static_cast<size_t>(bake.dims.x) * bake.dims.y * bake.dims.z * 12 * 4);
    // noise 0 = empty, 100 = nothing repeats
    for (uint16_t& v : bake.grid) v = static_cast<int>(random() % 100) < noise ? static_cast<uint16_t>(random() & 0x7BFF) : 0;
    bake.bakedLightIds = {4, 8, 15};
    return bake;
}
} // namespace

int main(int argc, char** argv) {
    std::string error;
    if (argc == 4 && std::string(argv[1]) == "--pack") {
        GIBakeData bake, again;
        Require(LoadGIBake(argv[2], bake, &error), error.c_str());
        Require(SaveGIBake(argv[3], bake, &error), error.c_str());
        const auto start = std::chrono::steady_clock::now();
        Require(LoadGIBake(argv[3], again, &error), error.c_str());
        const double ms = Ms(start);
        std::vector<uint8_t> before, after;
        Require(EncodeGIBake(bake, before) && EncodeGIBake(again, after) && before == after, "packed bake differs");
        std::printf("%s: %.1f -> %.1f MB, reads in %.0f ms\n", argv[3], before.size() / 1e6,
                    ReadFile(argv[3]).size() / 1e6, ms);
        return 0;
    }

    const std::string file = argc > 1 ? argv[1] : "gibake-selftest.modugi";
    std::mt19937 random(7);
    for (int size : {2, 17, 40, 72}) for (int noise : {0, 3, 50, 100}) {
        const GIBakeData bake = MakeBake(size, noise, random);
        std::vector<uint8_t> plain, back;
        Require(EncodeGIBake(bake, plain), "encode");
        Require(SaveGIBake(file, bake, &error), error.c_str());
        GIBakeData loaded;
        Require(LoadGIBake(file, loaded, &error), error.c_str());
        Require(EncodeGIBake(loaded, back) && back == plain, "round trip changed the bake");
        if (noise <= 3 && size > 2) Require(ReadFile(file).size() < plain.size() / 2, "sparse bake did not shrink");
        WriteFile(file, plain);     // the format older engines wrote
        GIBakeData old;
        Require(LoadGIBake(file, old, &error), "plain bake no longer loads");
        Require(EncodeGIBake(old, back) && back == plain, "plain bake changed");
    }
    // Damage: any outcome but a crash or an out-of-bounds access is fine (run with ASan).
    const GIBakeData bake = MakeBake(40, 3, random);
    Require(SaveGIBake(file, bake, &error), error.c_str());
    const std::vector<uint8_t> good = ReadFile(file);
    int refused = 0;
    for (int i = 0; i < 400; ++i) {
        std::vector<uint8_t> bad = good;
        if (i % 4 == 0) bad.resize(random() % bad.size());
        else for (int k = 0; k < 1 + i % 5; ++k) bad[random() % (i % 2 ? 64 : bad.size())] = static_cast<uint8_t>(random());
        GIBakeData out;
        if (!DecodeGIBake(bad.data(), bad.size(), out, &error)) ++refused;
    }
    Require(refused > 100, "damaged files were accepted");
    // Background reading gives the same data, once.
    PreloadGIBakes({file, "missing.modugi"});
    const auto taken = TakePreloadedGIBake(file);
    std::vector<uint8_t> a, b;
    if (taken) Require(EncodeGIBake(*taken, a) && EncodeGIBake(bake, b) && a == b, "preloaded bake differs");
    Require(!TakePreloadedGIBake(file) && !TakePreloadedGIBake("missing.modugi"), "bake handed out twice");
    PreloadGIBakes({file});
    DropPreloadedGIBakes();
    Require(!TakePreloadedGIBake(file), "dropped bake was handed out");
    std::remove(file.c_str());
    std::printf("PASS: packed bakes, plain bakes, %d damaged files refused, preload\n", refused);
    return 0;
}
