#include "GIBakeFile.h"

#include "../include/Platform/AssetSource.h"
#include "HardwareProfile.h"
#if !MODULARITY_RUNTIME_ONLY
#include "DurableFile.h"
#include <filesystem>
#endif

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <new>
#include <stdexcept>
#include <future>
#include <mutex>
#include <system_error>
#include <thread>

namespace {

constexpr uint32_t kMagic = 0x42494D47u; // "MGIB" little-endian
constexpr uint32_t kVersion = 1;
constexpr uint32_t kVersionLightIds = 2;           // version 1 plus the baked light id list at the end
constexpr uint32_t kVersionDetail = 3;             // version 2 plus the surface detail layer
// The whole file of one of the versions above, compressed. Baked grids are mostly empty space:
// they shrink to about a quarter, which is what a hard disk needs to load them quickly.
//   u32 magic, u32 version, u64 plain size, u32 chunk size, u32 size of each chunk, chunks
// Every chunk is an independent LZ4 block, so they unpack on several threads. A chunk that does
// not get smaller is stored as it is (size equal to its plain size).
constexpr uint32_t kVersionPacked = 4;
constexpr size_t kPackedChunk = size_t(4) << 20;
constexpr size_t kPackedHeader = 20;
constexpr uint64_t kMaxPlainSize = uint64_t(8) << 30;
constexpr size_t kMaxDetailCells = size_t(1) << 24;
constexpr size_t kMaxGridHalfs = size_t(1) << 31;  // 4 GiB of halfs, far beyond any sane bake
constexpr uint32_t kMaxReflections = 4096;
constexpr uint32_t kMaxBakedLights = 65536;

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
// Bulk data is little-endian, like every platform the engine runs on.
template <typename T>
void PutRaw(std::vector<uint8_t>& out, const std::vector<T>& values) {
    const size_t at = out.size(), bytes = values.size() * sizeof(T);
    out.resize(at + bytes);
    if (bytes) std::memcpy(out.data() + at, values.data(), bytes);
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
    template <typename T>
    bool raw(std::vector<T>& out, size_t count) {
        if (!ok || count > (size - pos) / sizeof(T)) { ok = false; return false; }
        out.resize(count);
        if (count) std::memcpy(out.data(), p + pos, count * sizeof(T));
        pos += count * sizeof(T);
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

bool DetailSizesValid(const GIBakeDetail& d) {
    const auto inside = [](const glm::ivec3& v, int most) {
        return v.x >= 1 && v.y >= 1 && v.z >= 1 && v.x <= most && v.y <= most && v.z <= most;
    };
    return d.texelSize > 0.0f && d.texelSize < 1000.0f && inside(d.gridDims, 1024) && inside(d.atlasBricks, 256) &&
           static_cast<size_t>(d.gridDims.x) * d.gridDims.y * d.gridDims.z <= kMaxDetailCells &&
           d.atlasTexels() <= (size_t(1) << 28);
}

uint32_t ReadU32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

// Size of the plain file inside a packed one, 0 when the header is not a packed file's.
uint64_t PackedPlainSize(const uint8_t* bytes, size_t size) {
    if (!bytes || size < kPackedHeader || ReadU32(bytes) != kMagic || ReadU32(bytes + 4) != kVersionPacked) return 0;
    return static_cast<uint64_t>(ReadU32(bytes + 8)) | (static_cast<uint64_t>(ReadU32(bytes + 12)) << 32);
}

// LZ4 block format. False when the block is damaged; never reads or writes outside the buffers.
bool UnpackBlock(const uint8_t* src, size_t srcSize, uint8_t* dst, size_t dstSize) {
    const uint8_t* const srcEnd = src + srcSize;
    uint8_t* const dstStart = dst;
    uint8_t* const dstEnd = dst + dstSize;
    const auto extend = [&](size_t& length) {
        uint8_t more = 255;
        while (more == 255) {
            if (src == srcEnd) return false;
            more = *src++;
            length += more;
        }
        return true;
    };
    while (src < srcEnd) {
        const uint8_t token = *src++;
        size_t literals = token >> 4;
        if (literals == 15 && !extend(literals)) return false;
        if (literals > static_cast<size_t>(srcEnd - src) || literals > static_cast<size_t>(dstEnd - dst)) return false;
        if (literals) std::memcpy(dst, src, literals);
        src += literals;
        dst += literals;
        if (src == srcEnd) return dst == dstEnd;     // the last sequence has no match
        if (srcEnd - src < 2) return false;
        const size_t offset = static_cast<size_t>(src[0]) | (static_cast<size_t>(src[1]) << 8);
        src += 2;
        size_t length = token & 15;
        if (length == 15 && !extend(length)) return false;
        length += 4;
        if (offset == 0 || offset > static_cast<size_t>(dst - dstStart) ||
            length > static_cast<size_t>(dstEnd - dst)) return false;
        // Overlapping matches repeat the last `offset` bytes: copy whole periods, doubling.
        const uint8_t* const from = dst - offset;
        size_t done = 0;
        while (done < length) {
            const size_t step = std::min(length - done, offset + done);
            std::memcpy(dst + done, from, step);
            done += step;
        }
        dst += length;
    }
    return false;
}

// Runs task(i) for every chunk on a few threads, the calling one included.
template <typename Task>
void ForEachChunk(size_t count, const Task& task) {
    std::atomic<size_t> next{0};
    const auto work = [&] {
        for (size_t i = next++; i < count; i = next++) task(i);
    };
    const size_t helpers = std::min<size_t>({count, std::max(1u, std::thread::hardware_concurrency()), 8}) - 1;
    std::vector<std::future<void>> running;
    for (size_t i = 0; i < helpers; ++i) {
        try {
            running.push_back(std::async(std::launch::async, work));
        } catch (const std::system_error&) {
            break;      // fewer threads, same result
        }
    }
    work();
    for (std::future<void>& helper : running) helper.get();
}

bool UnpackGIBake(const uint8_t* bytes, size_t size, std::vector<uint8_t>& plain, std::string* error) {
    const uint64_t plainSize = PackedPlainSize(bytes, size);
    const size_t chunk = size >= kPackedHeader ? ReadU32(bytes + 16) : 0;
    // LZ4 cannot shrink anything by more than 255 times: refuse sizes the file cannot hold.
    // On 32-bit builds a plain size past SIZE_MAX would be truncated by resize() below
    // while the chunk count still uses the full size.
    if (plainSize > static_cast<uint64_t>(SIZE_MAX)) return Fail(error, "bake too large for this build");
    if (plainSize == 0 || plainSize > kMaxPlainSize || plainSize / 256 > size || chunk < 65536 ||
        chunk > (size_t(64) << 20)) return Fail(error, "invalid packed size");
    const size_t count = static_cast<size_t>((plainSize + chunk - 1) / chunk);
    if (count > (size - kPackedHeader) / 4) return Fail(error, "truncated packed file");
    std::vector<size_t> offsets(count + 1, kPackedHeader + count * 4);
    for (size_t i = 0; i < count; ++i) {
        const size_t packed = ReadU32(bytes + kPackedHeader + i * 4);
        if (packed > size - offsets[i]) return Fail(error, "truncated packed file");
        offsets[i + 1] = offsets[i] + packed;
    }
    plain.resize(static_cast<size_t>(plainSize));
    std::atomic<bool> ok{true};
    ForEachChunk(count, [&](size_t i) {
        uint8_t* const to = plain.data() + i * chunk;
        const size_t want = std::min(chunk, plain.size() - i * chunk);
        const size_t have = offsets[i + 1] - offsets[i];
        if (have == want) std::memcpy(to, bytes + offsets[i], want);
        else if (!UnpackBlock(bytes + offsets[i], have, to, want)) ok = false;
    });
    return ok ? true : Fail(error, "damaged packed data");
}

#if !MODULARITY_RUNTIME_ONLY
void PutSequence(std::vector<uint8_t>& out, const uint8_t* literals, size_t literalCount,
                 size_t offset, size_t matchLength) {
    const size_t match = matchLength ? matchLength - 4 : 0;
    out.push_back(static_cast<uint8_t>((std::min<size_t>(literalCount, 15) << 4) | std::min<size_t>(match, 15)));
    const auto extend = [&](size_t length) {
        if (length < 15) return;
        for (length -= 15; length >= 255; length -= 255) out.push_back(255);
        out.push_back(static_cast<uint8_t>(length));
    };
    extend(literalCount);
    out.insert(out.end(), literals, literals + literalCount);
    if (matchLength == 0) return;
    out.push_back(static_cast<uint8_t>(offset & 0xFF));
    out.push_back(static_cast<uint8_t>(offset >> 8));
    extend(match);
}

// Greedy LZ4 block writer with a single hash probe, the shape of the reference fast mode.
void PackBlock(const uint8_t* src, size_t size, std::vector<uint8_t>& out) {
    constexpr int kHashBits = 16;
    std::vector<uint32_t> table(size_t(1) << kHashBits, 0);    // position + 1
    const auto read = [&](size_t at) { uint32_t v; std::memcpy(&v, src + at, 4); return v; };
    // The format ends with literals: a match starts 12 bytes before the end at the latest and
    // leaves the last 5 bytes alone.
    const size_t matchStartEnd = size > 12 ? size - 12 : 0;
    const size_t matchEnd = size > 5 ? size - 5 : 0;
    size_t anchor = 0, at = 0, misses = 0;
    while (at < matchStartEnd) {
        const uint32_t value = read(at);
        uint32_t& slot = table[(value * 2654435761u) >> (32 - kHashBits)];
        const size_t candidate = slot;
        slot = static_cast<uint32_t>(at + 1);
        if (candidate == 0 || at + 1 - candidate > 65535 || read(candidate - 1) != value) {
            at += 1 + (misses++ >> 6);
            continue;
        }
        const size_t from = candidate - 1;
        size_t length = 4;
        while (at + length < matchEnd && src[from + length] == src[at + length]) ++length;
        PutSequence(out, src + anchor, at - anchor, at - from, length);
        at += length;
        anchor = at;
        misses = 0;
    }
    PutSequence(out, src + anchor, size - anchor, 0, 0);
}

std::vector<uint8_t> PackGIBake(const std::vector<uint8_t>& plain) {
    const size_t count = (plain.size() + kPackedChunk - 1) / kPackedChunk;
    std::vector<std::vector<uint8_t>> chunks(count);
    ForEachChunk(count, [&](size_t i) {
        const uint8_t* const from = plain.data() + i * kPackedChunk;
        const size_t size = std::min(kPackedChunk, plain.size() - i * kPackedChunk);
        PackBlock(from, size, chunks[i]);
        if (chunks[i].size() >= size) chunks[i].assign(from, from + size);
    });
    std::vector<uint8_t> out;
    size_t total = kPackedHeader + count * 4;
    for (const auto& chunk : chunks) total += chunk.size();
    out.reserve(total);
    PutU32(out, kMagic);
    PutU32(out, kVersionPacked);
    PutU32(out, static_cast<uint32_t>(plain.size() & 0xFFFFFFFFu));
    PutU32(out, static_cast<uint32_t>(static_cast<uint64_t>(plain.size()) >> 32));
    PutU32(out, static_cast<uint32_t>(kPackedChunk));
    for (const auto& chunk : chunks) PutU32(out, static_cast<uint32_t>(chunk.size()));
    for (const auto& chunk : chunks) out.insert(out.end(), chunk.begin(), chunk.end());
    return out;
}
#endif

} // namespace

bool EncodeGIBake(const GIBakeData& d, std::vector<uint8_t>& out) {
    if (d.dims.x < 1 || d.dims.y < 1 || d.dims.z < 1) return false;
    const size_t slabs = d.hasDirect ? 12 : 6;
    const size_t expected = static_cast<size_t>(d.dims.x) * d.dims.y * d.dims.z * slabs * 4;
    if (d.grid.size() != expected) return false;
    out.clear();
    out.reserve(128 + d.grid.size() * 2 + d.detail.index.size() + (d.detail.color.size() + d.detail.direction.size()) * 4);
    PutU32(out, kMagic);
    // Bakes that need nothing newer stay at a version older players can read.
    const uint32_t version = !d.detail.empty() ? kVersionDetail : d.bakedLightIds.empty() ? kVersion : kVersionLightIds;
    PutU32(out, version);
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
    if (version >= kVersionLightIds) {
        PutU32(out, static_cast<uint32_t>(d.bakedLightIds.size()));
        for (int32_t id : d.bakedLightIds) PutU32(out, static_cast<uint32_t>(id));
    }
    if (version >= kVersionDetail) {
        const GIBakeDetail& t = d.detail;
        if (!DetailSizesValid(t) || t.color.size() != t.atlasTexels() || t.direction.size() != t.atlasTexels() ||
            t.index.size() != static_cast<size_t>(t.gridDims.x) * t.gridDims.y * t.gridDims.z * 4) return false;
        for (int k = 0; k < 3; ++k) PutF32(out, t.origin[k]);
        PutF32(out, t.texelSize);
        for (int k = 0; k < 3; ++k) PutU32(out, static_cast<uint32_t>(t.gridDims[k]));
        for (int k = 0; k < 3; ++k) PutU32(out, static_cast<uint32_t>(t.atlasBricks[k]));
        PutRaw(out, t.index);
        PutRaw(out, t.color);
        PutRaw(out, t.direction);
    }
    return true;
}

bool DecodeGIBake(const uint8_t* bytes, size_t size, GIBakeData& out, std::string* error) {
    if (!bytes || size < 8) return Fail(error, "file too small");
    if (PackedPlainSize(bytes, size) != 0) {
        std::vector<uint8_t> plain;
        if (!UnpackGIBake(bytes, size, plain, error)) return false;
        if (PackedPlainSize(plain.data(), plain.size()) != 0) return Fail(error, "packed twice");
        return DecodeGIBake(plain.data(), plain.size(), out, error);
    }
    Reader r{bytes, size};
    if (r.u32() != kMagic) return Fail(error, "bad magic");
    const uint32_t version = r.u32();
    if (version != kVersion && version != kVersionLightIds && version != kVersionDetail) return Fail(error, "unsupported version");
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
    // 64-bit maths: dims up to 1024^3 * 12 slabs * 4 overflows a 32-bit size_t.
    const uint64_t texels = static_cast<uint64_t>(dx) * dy * dz * slabs;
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
    if (version >= kVersionLightIds) {
        const uint32_t lightCount = r.u32();
        if (!r.ok || lightCount > kMaxBakedLights) return Fail(error, "invalid baked light count");
        for (uint32_t i = 0; i < lightCount; ++i) d.bakedLightIds.push_back(static_cast<int32_t>(r.u32()));
        if (!r.ok) return Fail(error, "truncated baked lights");
    }
    if (version >= kVersionDetail) {
        GIBakeDetail& t = d.detail;
        for (int k = 0; k < 3; ++k) t.origin[k] = r.f32();
        t.texelSize = r.f32();
        for (int k = 0; k < 3; ++k) t.gridDims[k] = static_cast<int>(std::min(r.u32(), 65536u));
        for (int k = 0; k < 3; ++k) t.atlasBricks[k] = static_cast<int>(std::min(r.u32(), 65536u));
        if (!r.ok || !DetailSizesValid(t)) return Fail(error, "invalid surface detail size");
        if (!r.raw(t.index, static_cast<size_t>(t.gridDims.x) * t.gridDims.y * t.gridDims.z * 4) ||
            !r.raw(t.color, t.atlasTexels()) || !r.raw(t.direction, t.atlasTexels())) {
            return Fail(error, "truncated surface detail");
        }
        for (size_t i = 0; i < t.index.size(); i += 4) {
            if (t.index[i + 3] == 0) continue;
            if (t.index[i] >= t.atlasBricks.x || t.index[i + 1] >= t.atlasBricks.y ||
                t.index[i + 2] >= t.atlasBricks.z || t.index[i + 3] > GIBakeDetail::kMaxLevel + 1) {
                return Fail(error, "invalid surface detail index");
            }
        }
    }
    out = std::move(d);
    return true;
}

namespace {
bool LoadGIBakeUnchecked(const std::string& path, GIBakeData& out, std::string* error) {
    if (path.empty()) return Fail(error, "no path");
    std::vector<uint8_t> bytes = Modularity::Platform::GetAssetSource().ReadAll(path);
    if (bytes.empty()) {
        if (error) *error = "could not read " + path;
        return false;
    }
    if (PackedPlainSize(bytes.data(), bytes.size()) != 0) {
        std::vector<uint8_t> plain;
        if (!UnpackGIBake(bytes.data(), bytes.size(), plain, error)) return false;
        bytes.swap(plain);      // the packed bytes go before the decoded copy is made
    }
    return DecodeGIBake(bytes.data(), bytes.size(), out, error);
}
} // namespace

bool LoadGIBake(const std::string& path, GIBakeData& out, std::string* error) {
    // A big bake can need several GB for the packed, plain and decoded copies. Running out
    // must fail this load, not throw out of the area loader's future or ensureBakedGI.
    try {
        return LoadGIBakeUnchecked(path, out, error);
    } catch (const std::bad_alloc&) {
        out = GIBakeData{};
        return Fail(error, "not enough memory to load the bake");
    } catch (const std::exception& e) {
        out = GIBakeData{};
        return Fail(error, e.what());
    }
}

namespace {
struct PreloadedBake {
    std::string path;
    std::shared_ptr<GIBakeData> data;
    enum { Waiting, Reading, Done, Taken } state = Waiting;
};
struct BakePreload {
    std::mutex mutex;
    std::condition_variable changed;
    std::vector<PreloadedBake> bakes;
};
// Shared with the reader thread, so a new scene load can drop it while a read is under way.
std::shared_ptr<BakePreload> g_bakePreload;

void ReadPreloadedBakes(std::shared_ptr<BakePreload> preload) {
    for (size_t i = 0;; ++i) {
        std::string path;
        {
            std::lock_guard<std::mutex> lock(preload->mutex);
            if (i >= preload->bakes.size()) return;
            if (preload->bakes[i].state != PreloadedBake::Waiting) continue;
            preload->bakes[i].state = PreloadedBake::Reading;
            path = preload->bakes[i].path;
        }
        auto data = std::make_shared<GIBakeData>();
        try {
            if (!LoadGIBake(path, *data, nullptr)) data.reset();
        } catch (const std::exception&) {
            data.reset();
        }
        {
            std::lock_guard<std::mutex> lock(preload->mutex);
            if (i >= preload->bakes.size()) return;
            preload->bakes[i].data = std::move(data);
            preload->bakes[i].state = PreloadedBake::Done;
        }
        preload->changed.notify_all();
    }
}
} // namespace

void PreloadGIBakes(const std::vector<std::string>& paths) {
    DropPreloadedGIBakes();
    auto preload = std::make_shared<BakePreload>();
    const unsigned long long availableMB = Modularity::HardwareProfile::AvailableMemoryMB();
    // File bytes and decoded data exist side by side for the bake being read.
    long long budget = static_cast<long long>(availableMB) * 1024 * 1024 / 3;
    for (const std::string& path : paths) {
        if (path.empty()) continue;
        const auto stream = Modularity::Platform::GetAssetSource().Open(path);
        long long size = stream ? static_cast<long long>(stream->Size()) : -1;
        uint8_t header[kPackedHeader];
        if (size > static_cast<long long>(kPackedHeader) && stream->Read(header, kPackedHeader) == kPackedHeader) {
            size = std::max(size, static_cast<long long>(std::min(PackedPlainSize(header, kPackedHeader), kMaxPlainSize)));
        }
        if (size <= 0 || size > budget) continue;
        budget -= size;
        PreloadedBake bake;
        bake.path = path;
        preload->bakes.push_back(std::move(bake));
    }
    if (preload->bakes.empty()) return;
    // Created after the asset source, so quitting during a load waits for the read before the
    // source goes away. An earlier reader stops after the file it is on.
    static std::future<void> reader;
    try {
        reader = std::async(std::launch::async, ReadPreloadedBakes, preload);
    } catch (const std::system_error&) {
        return;
    }
    g_bakePreload = std::move(preload);
}

std::shared_ptr<GIBakeData> TakePreloadedGIBake(const std::string& path) {
    const std::shared_ptr<BakePreload> preload = g_bakePreload;
    if (!preload) return nullptr;
    std::unique_lock<std::mutex> lock(preload->mutex);
    for (PreloadedBake& bake : preload->bakes) {
        if (bake.path != path || bake.state == PreloadedBake::Taken) continue;
        if (bake.state == PreloadedBake::Waiting) {
            bake.state = PreloadedBake::Taken;      // not started: the caller may as well read it
            return nullptr;
        }
        preload->changed.wait(lock, [&] { return bake.state == PreloadedBake::Done; });
        bake.state = PreloadedBake::Taken;
        return std::move(bake.data);
    }
    return nullptr;
}

void DropPreloadedGIBakes() {
    if (!g_bakePreload) return;
    {
        std::lock_guard<std::mutex> lock(g_bakePreload->mutex);
        g_bakePreload->bakes.clear();
    }
    g_bakePreload.reset();
}

#if !MODULARITY_RUNTIME_ONLY
bool SaveGIBake(const std::string& absolutePath, const GIBakeData& data, std::string* error) {
    std::vector<uint8_t> bytes;
    if (!EncodeGIBake(data, bytes)) return Fail(error, "invalid bake data");
    std::vector<uint8_t> packed = PackGIBake(bytes);
    if (packed.size() < bytes.size()) bytes.swap(packed);
    packed = {};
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
