#include "GIBakeFile.h"

#include "../include/Platform/AssetSource.h"
#if !MODULARITY_RUNTIME_ONLY
#include "DurableFile.h"
#include <filesystem>
#endif

#include <algorithm>
#include <cstring>

namespace {

constexpr uint32_t kMagic = 0x42494D47u; // "MGIB" little-endian
constexpr uint32_t kVersion = 1;
constexpr size_t kMaxGridHalfs = size_t(1) << 31;  // 4 GiB of halfs, far beyond any sane bake
constexpr uint32_t kMaxReflections = 4096;

void PutU32(std::vector<uint8_t>& out, uint32_t v) {
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xFFu));
}
void PutU64(std::vector<uint8_t>& out, uint64_t v) {
    for (int i = 0; i < 8; ++i) out.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xFFu));
}
void PutF32(std::vector<uint8_t>& out, float f) {
    uint32_t v = 0;
    std::memcpy(&v, &f, sizeof(v));
    PutU32(out, v);
}
void PutHalfs(std::vector<uint8_t>& out, const std::vector<uint16_t>& halfs) {
    for (uint16_t h : halfs) {
        out.push_back(static_cast<uint8_t>(h & 0xFFu));
        out.push_back(static_cast<uint8_t>(h >> 8));
    }
}

struct Reader {
    const uint8_t* p;
    size_t size;
    size_t pos = 0;
    bool ok = true;
    bool need(size_t n) {
        if (!ok || n > size - pos) { ok = false; return false; }
        return true;
    }
    uint32_t u32() {
        if (!need(4)) return 0;
        const uint8_t* q = p + pos; pos += 4;
        return uint32_t(q[0]) | (uint32_t(q[1]) << 8) | (uint32_t(q[2]) << 16) | (uint32_t(q[3]) << 24);
    }
    uint64_t u64() {
        const uint64_t lo = u32();
        const uint64_t hi = u32();
        return lo | (hi << 32);
    }
    float f32() {
        const uint32_t v = u32();
        float f = 0.0f;
        std::memcpy(&f, &v, sizeof(f));
        return f;
    }
    bool halfs(std::vector<uint16_t>& out, size_t count) {
        if (count > (size - pos) / 2 || !need(count * 2)) { ok = false; return false; }
        out.resize(count);
        for (size_t i = 0; i < count; ++i) {
            out[i] = static_cast<uint16_t>(p[pos + i * 2] | (p[pos + i * 2 + 1] << 8));
        }
        pos += count * 2;
        return true;
    }
};

bool Fail(std::string* error, const char* message) {
    if (error) *error = message;
    return false;
}

size_t ReflectionHalfCount(int resolution, int mipCount) {
    size_t total = 0;
    for (int m = 0; m < mipCount; ++m) {
        const size_t r = static_cast<size_t>(std::max(1, resolution >> m));
        total += r * r * 3 * 6;
    }
    return total;
}

} // namespace

bool EncodeGIBake(const GIBakeData& d, std::vector<uint8_t>& out) {
    if (d.dims.x < 1 || d.dims.y < 1 || d.dims.z < 1) return false;
    const size_t slabs = d.hasDirect ? 12 : 6;
    const size_t expected = static_cast<size_t>(d.dims.x) * d.dims.y * d.dims.z * slabs * 4;
    if (d.grid.size() != expected) return false;
    out.clear();
    out.reserve(64 + d.grid.size() * 2);
    PutU32(out, kMagic);
    PutU32(out, kVersion);
    PutU32(out, d.hasDirect ? 1u : 0u);
    PutF32(out, d.origin.x); PutF32(out, d.origin.y); PutF32(out, d.origin.z);
    PutF32(out, d.spacing);
    PutU32(out, static_cast<uint32_t>(d.dims.x));
    PutU32(out, static_cast<uint32_t>(d.dims.y));
    PutU32(out, static_cast<uint32_t>(d.dims.z));
    PutU64(out, d.inputHash);
    PutU32(out, static_cast<uint32_t>(d.grid.size()));
    PutHalfs(out, d.grid);
    PutU32(out, static_cast<uint32_t>(d.reflections.size()));
    for (const GIBakeReflection& r : d.reflections) {
        if (r.texels.size() != ReflectionHalfCount(r.resolution, r.mipCount)) return false;
        PutU32(out, static_cast<uint32_t>(r.objectId));
        PutU32(out, static_cast<uint32_t>(r.resolution));
        PutU32(out, static_cast<uint32_t>(r.mipCount));
        PutU32(out, static_cast<uint32_t>(r.texels.size()));
        PutHalfs(out, r.texels);
    }
    return true;
}

bool DecodeGIBake(const uint8_t* bytes, size_t size, GIBakeData& out, std::string* error) {
    if (!bytes || size < 8) return Fail(error, "file too small");
    Reader r{bytes, size};
    if (r.u32() != kMagic) return Fail(error, "bad magic");
    if (r.u32() != kVersion) return Fail(error, "unsupported version");
    GIBakeData d;
    const uint32_t flags = r.u32();
    d.hasDirect = (flags & 1u) != 0;
    d.origin.x = r.f32(); d.origin.y = r.f32(); d.origin.z = r.f32();
    d.spacing = r.f32();
    const uint32_t dx = r.u32(), dy = r.u32(), dz = r.u32();
    d.inputHash = r.u64();
    const uint32_t gridCount = r.u32();
    if (!r.ok) return Fail(error, "truncated header");
    if (!(d.spacing > 0.0f) || d.spacing > 1000.0f) return Fail(error, "invalid spacing");
    if (dx < 1 || dy < 1 || dz < 1 || dx > 1024 || dy > 1024 || dz > 1024) return Fail(error, "invalid dimensions");
    const size_t slabs = d.hasDirect ? 12 : 6;
    const size_t texels = static_cast<size_t>(dx) * dy * dz * slabs;
    if (texels * 4 > kMaxGridHalfs || texels * 4 != gridCount) return Fail(error, "grid size mismatch");
    // The 3D texture height is dy * slabs and must fit a GL 3D texture.
    if (static_cast<size_t>(dy) * slabs > 4096) return Fail(error, "grid height too large");
    d.dims = glm::ivec3(static_cast<int>(dx), static_cast<int>(dy), static_cast<int>(dz));
    if (!r.halfs(d.grid, gridCount)) return Fail(error, "truncated grid");
    const uint32_t reflectionCount = r.u32();
    if (!r.ok || reflectionCount > kMaxReflections) return Fail(error, "invalid reflection count");
    d.reflections.reserve(reflectionCount);
    for (uint32_t i = 0; i < reflectionCount; ++i) {
        GIBakeReflection refl;
        refl.objectId = static_cast<int32_t>(r.u32());
        const uint32_t res = r.u32();
        const uint32_t mips = r.u32();
        const uint32_t count = r.u32();
        if (!r.ok) return Fail(error, "truncated reflection header");
        if (res < 1 || res > 4096 || mips < 1 || mips > 13) return Fail(error, "invalid reflection size");
        refl.resolution = static_cast<int>(res);
        refl.mipCount = static_cast<int>(mips);
        if (ReflectionHalfCount(refl.resolution, refl.mipCount) != count) return Fail(error, "reflection size mismatch");
        if (!r.halfs(refl.texels, count)) return Fail(error, "truncated reflection");
        d.reflections.push_back(std::move(refl));
    }
    out = std::move(d);
    return true;
}

bool LoadGIBake(const std::string& path, GIBakeData& out, std::string* error) {
    if (path.empty()) return Fail(error, "no path");
    const std::vector<uint8_t> bytes = Modularity::Platform::GetAssetSource().ReadAll(path);
    if (bytes.empty()) {
        if (error) *error = "could not read " + path;
        return false;
    }
    return DecodeGIBake(bytes.data(), bytes.size(), out, error);
}

#if !MODULARITY_RUNTIME_ONLY
bool SaveGIBake(const std::string& absolutePath, const GIBakeData& data, std::string* error) {
    std::vector<uint8_t> bytes;
    if (!EncodeGIBake(data, bytes)) return Fail(error, "invalid bake data");
    std::error_code ec;
    const std::filesystem::path path(absolutePath);
    if (path.has_parent_path()) std::filesystem::create_directories(path.parent_path(), ec);
    std::string writeError;
    if (!Modularity::WriteFileDurably(path,
            std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()), writeError,
            Modularity::DurableFileMode::Binary)) {
        if (error) *error = writeError;
        return false;
    }
    return true;
}
#endif
