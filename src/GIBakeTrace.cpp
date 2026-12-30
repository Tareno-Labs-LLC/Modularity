#include "GIBakeTrace.h"

#if !MODULARITY_RUNTIME_ONLY

#include "ThirdParty/glm/gtc/packing.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <future>
#include <limits>
#include <mutex>
#include <numeric>
#include <system_error>
#include <thread>
#include <unordered_map>

namespace {

constexpr int kBrick = GIBakeDetail::kBrickTexels;       // 8 texels per axis...
constexpr int kCells = kBrick - 1;                       // ...covering 7 cells, borders shared
constexpr int kBrickSize = kBrick * kBrick * kBrick;
constexpr float kPi = 3.14159265f;

int WorkerCount() {
    const int cores = static_cast<int>(std::thread::hardware_concurrency());
    return std::max(1, cores - 2);   // leave the desktop something to run on
}

// Runs fn(index) for 0..count on worker threads while the calling thread reports progress.
template <typename Fn>
bool ParallelFor(size_t count, size_t grain, const GIBakeProgress& progress, float base, float span, const Fn& fn) {
    if (count == 0) return !progress || progress(base + span);
    std::atomic<size_t> next{0}, done{0};
    std::atomic<bool> stop{false};
    std::mutex mutex;
    std::condition_variable wake;
    int running = 0;
    const auto work = [&]() {
        while (!stop.load(std::memory_order_relaxed)) {
            const size_t first = next.fetch_add(grain);
            if (first >= count) break;
            const size_t last = std::min(count, first + grain);
            for (size_t i = first; i < last; ++i) fn(i);
            done.fetch_add(last - first, std::memory_order_relaxed);
        }
        std::lock_guard<std::mutex> lock(mutex);
        --running;
        wake.notify_all();
    };
    std::vector<std::thread> threads;
    const int wanted = static_cast<int>(std::min<size_t>(static_cast<size_t>(WorkerCount()), (count + grain - 1) / grain));
    running = wanted;
    for (int i = 0; i < wanted; ++i) {
        try {
            threads.emplace_back(work);
        } catch (const std::system_error&) {
            // Out of threads: count only the ones that started (a joinable thread left in
            // the vector during unwinding would call std::terminate).
            std::lock_guard<std::mutex> lock(mutex);
            running -= wanted - i;
            break;
        }
    }
    if (threads.empty()) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            running = 1;
        }
        work();     // no helper could start: do it all here
    }
    bool keep = true;
    {
        std::unique_lock<std::mutex> lock(mutex);
        while (running > 0) {
            wake.wait_for(lock, std::chrono::milliseconds(50));
            if (!progress || !keep || running == 0) continue;
            lock.unlock();
            keep = progress(base + span * static_cast<float>(done.load()) / static_cast<float>(count));
            if (!keep) stop = true;
            lock.lock();
        }
    }
    for (std::thread& t : threads) t.join();
    return keep;
}

glm::vec3 SafeInverse(const glm::vec3& d) {
    const auto inv = [](float v) { return 1.0f / (std::fabs(v) > 1e-20f ? v : std::copysign(1e-20f, v)); };
    return {inv(d.x), inv(d.y), inv(d.z)};
}

// Entry distance into the box, or infinity.
inline float BoxEntry(const GIBakeTracer::Node& n, const glm::vec3& o, const glm::vec3& inv, float maxT) {
    const float x0 = (n.lo.x - o.x) * inv.x, x1 = (n.hi.x - o.x) * inv.x;
    const float y0 = (n.lo.y - o.y) * inv.y, y1 = (n.hi.y - o.y) * inv.y;
    const float z0 = (n.lo.z - o.z) * inv.z, z1 = (n.hi.z - o.z) * inv.z;
    const float enter = std::max(std::max(std::min(x0, x1), std::min(y0, y1)), std::max(std::min(z0, z1), 0.0f));
    const float leave = std::min(std::min(std::max(x0, x1), std::max(y0, y1)), std::min(std::max(z0, z1), maxT));
    return enter <= leave * 1.0000004f ? enter : std::numeric_limits<float>::infinity();
}

inline bool HitTriangle(const GIBakeTracer::Tri& tri, const glm::vec3& o, const glm::vec3& d, float maxT,
                        float& t, float& u, float& v) {
    const glm::vec3 p = glm::cross(d, tri.e2);
    const float det = glm::dot(tri.e1, p);
    if (std::fabs(det) < 1e-14f) return false;
    const float inv = 1.0f / det;
    const glm::vec3 s = o - tri.a;
    u = glm::dot(s, p) * inv;
    if (u < 0.0f || u > 1.0f) return false;
    const glm::vec3 q = glm::cross(s, tri.e1);
    v = glm::dot(d, q) * inv;
    if (v < 0.0f || u + v > 1.0f) return false;
    t = glm::dot(tri.e2, q) * inv;
    return t > 0.0f && t < maxT;
}

inline float BoxDistance2(const GIBakeTracer::Node& n, const glm::vec3& p) {
    const glm::vec3 d = glm::max(glm::max(n.lo - p, p - n.hi), glm::vec3(0.0f));
    return glm::dot(d, d);
}

// Ericson, Real-Time Collision Detection 5.1.5.
glm::vec3 ClosestOnTriangle(const glm::vec3& p, const glm::vec3& a, const glm::vec3& ab, const glm::vec3& ac) {
    const glm::vec3 ap = p - a;
    const float d1 = glm::dot(ab, ap), d2 = glm::dot(ac, ap);
    if (d1 <= 0.0f && d2 <= 0.0f) return a;
    const glm::vec3 bp = ap - ab;
    const float d3 = glm::dot(ab, bp), d4 = glm::dot(ac, bp);
    if (d3 >= 0.0f && d4 <= d3) return a + ab;
    const float vc = d1 * d4 - d3 * d2;
    if (vc <= 0.0f && d1 >= 0.0f && d3 <= 0.0f) return a + ab * (d1 / (d1 - d3));
    const glm::vec3 cp = ap - ac;
    const float d5 = glm::dot(ab, cp), d6 = glm::dot(ac, cp);
    if (d6 >= 0.0f && d5 <= d6) return a + ac;
    const float vb = d5 * d2 - d1 * d6;
    if (vb <= 0.0f && d2 >= 0.0f && d6 <= 0.0f) return a + ac * (d2 / (d2 - d6));
    const float va = d3 * d6 - d5 * d4;
    if (va <= 0.0f && (d4 - d3) >= 0.0f && (d5 - d6) >= 0.0f) {
        return a + ab + (ac - ab) * ((d4 - d3) / ((d4 - d3) + (d5 - d6)));
    }
    const float denom = 1.0f / (va + vb + vc);
    return a + ab * (vb * denom) + ac * (vc * denom);
}

void Basis(const glm::vec3& n, glm::vec3& t, glm::vec3& b) {   // Duff et al. 2017
    const float s = std::copysign(1.0f, n.z);
    const float a = -1.0f / (s + n.z);
    const float c = n.x * n.y * a;
    t = glm::vec3(1.0f + s * n.x * n.x * a, s * c, -s * n.x);
    b = glm::vec3(c, s + n.y * n.y * a, -n.y);
}

float RadicalInverse(uint32_t i) {
    i = (i << 16) | (i >> 16);
    i = ((i & 0x55555555u) << 1) | ((i & 0xAAAAAAAAu) >> 1);
    i = ((i & 0x33333333u) << 2) | ((i & 0xCCCCCCCCu) >> 2);
    i = ((i & 0x0F0F0F0Fu) << 4) | ((i & 0xF0F0F0F0u) >> 4);
    i = ((i & 0x00FF00FFu) << 8) | ((i & 0xFF00FF00u) >> 8);
    return static_cast<float>(i) * 2.3283064365386963e-10f;
}

float Luminance(const glm::vec3& c) { return glm::dot(c, glm::vec3(0.2126f, 0.7152f, 0.0722f)); }

// ---- Lights --------------------------------------------------------------------------------

// Every point uses the same sample pattern. That trades noise for steps too small to see (40 of
// them across a penumbra), so nothing needs blurring afterwards.
constexpr int kLightSamples = 40;
constexpr int kLightProbeSamples = 8;       // if these agree, the rest would too
constexpr int kProbeSubSamples = 16;
constexpr int kAoSamples = 64;
constexpr float kFar = 1.0e5f;

struct PreparedLight {
    GIBakeTraceLight light;
    glm::vec3 tangent, bitangent;
    std::vector<glm::vec3> samples;         // positions, or directions toward the light if directional
};

PreparedLight Prepare(const GIBakeTraceLight& source, const GIBakeTracer& tracer) {
    PreparedLight p;
    p.light = source;
    GIBakeTraceLight& l = p.light;
    l.direction = glm::normalize(l.direction);
    // frag.glsl's area light frame.
    const glm::vec3 up = std::fabs(l.direction.y) > 0.9f ? glm::vec3(1.0f, 0.0f, 0.0f) : glm::vec3(0.0f, 1.0f, 0.0f);
    p.tangent = glm::normalize(glm::cross(up, l.direction));
    p.bitangent = glm::cross(l.direction, p.tangent);
    p.samples.reserve(kLightSamples);
    // The order is bit-reversed, so the first few samples already cover the whole source.
    for (int i = 0; i < kLightSamples; ++i) {
        const float u = RadicalInverse(static_cast<uint32_t>(i)) + 0.5f / 64.0f;
        const float v = std::fmod(0.5f + 0.61803398875f * static_cast<float>(i), 1.0f);
        if (l.type == 0) {
            const float r = std::sqrt(u) * l.radius * 0.125f, a = 2.0f * kPi * v;   // 0.04 -> about the sun's width
            p.samples.push_back(glm::normalize(-l.direction + p.tangent * (r * std::cos(a)) + p.bitangent * (r * std::sin(a))));
        } else if (l.type == 3) {
            p.samples.push_back(l.position + p.tangent * ((u - 0.5f) * l.areaSize.x) + p.bitangent * ((v - 0.5f) * l.areaSize.y));
        } else {
            const float z = 1.0f - 2.0f * u, r = std::sqrt(std::max(0.0f, 1.0f - z * z)), a = 2.0f * kPi * v;
            const glm::vec3 dir(r * std::cos(a), z, r * std::sin(a));
            // A bulb inside its fitting must not light through it.
            const bool blocked = l.radius > 0.0f && tracer.occluded(l.position, dir, l.radius);
            p.samples.push_back(blocked ? l.position : l.position + dir * l.radius);
        }
    }
    return p;
}

// Unshadowed light arriving at `p`: radiance (before N.L) and the direction it comes from.
bool Arriving(const PreparedLight& prepared, const glm::vec3& p, glm::vec3& radiance, glm::vec3& toLight) {
    const GIBakeTraceLight& l = prepared.light;
    float attenuation = 1.0f;
    if (l.type == 0) {
        toLight = -l.direction;
    } else {
        glm::vec3 delta = l.position - p;
        if (l.type == 3) {
            const glm::vec3 rel = p - l.position;
            const glm::vec2 local(glm::dot(rel, prepared.tangent), glm::dot(rel, prepared.bitangent));
            const glm::vec2 half = l.areaSize * 0.5f;
            const glm::vec2 a = glm::abs(local);
            const float fade = glm::clamp(l.areaFade, 0.0f, 1.0f);
            if (fade < 0.0001f) {
                if (a.x > half.x || a.y > half.y) return false;
            } else {
                const glm::vec2 inner = half * (1.0f - fade);
                const glm::vec2 width = glm::max(half - inner, glm::vec2(0.0001f));
                const glm::vec2 outside = glm::max(a - inner, glm::vec2(0.0f)) / width;
                const float edge = 1.0f - glm::clamp(std::max(outside.x, outside.y), 0.0f, 1.0f);
                if (edge <= 0.0f) return false;
                attenuation *= edge * edge * (3.0f - 2.0f * edge);
            }
            delta += prepared.tangent * local.x + prepared.bitangent * local.y;
        }
        const float distance = glm::length(delta);
        if (distance < 1e-4f) return false;
        toLight = delta / distance;
        if (l.range > 0.0f) {
            if (distance > l.range) return false;
            const float falloff = 1.0f - distance / l.range;
            attenuation *= falloff * falloff;
        }
        if (l.type == 2) {
            const float c = glm::dot(-toLight, l.direction);
            const float t = glm::clamp((c - l.outerCos) / std::max(l.innerCos - l.outerCos, 1e-5f), 0.0f, 1.0f);
            attenuation *= t * t * (3.0f - 2.0f * t);
        } else if (l.type == 3) {
            attenuation *= std::max(glm::dot(l.direction, -toLight), 0.0f);
        }
    }
    if (attenuation <= 1e-5f) return false;
    radiance = l.color * attenuation;
    return Luminance(radiance) > 1e-6f;
}

bool Blocked(const GIBakeTracer& tracer, const PreparedLight& light, int sample, const glm::vec3& from) {
    if (light.light.type == 0) return tracer.occluded(from, light.samples[static_cast<size_t>(sample)], kFar);
    const glm::vec3 delta = light.samples[static_cast<size_t>(sample)] - from;
    const float distance = glm::length(delta);
    return distance > 1e-4f && tracer.occluded(from, delta / distance, distance * 0.9995f);
}

// Share of the light that gets through. `starts` spreads the rays over the texel's footprint.
float Visibility(const GIBakeTracer& tracer, const PreparedLight& light, const glm::vec3* starts, int startCount) {
    int open = 0, taken = 0;
    for (; taken < kLightProbeSamples; ++taken) open += Blocked(tracer, light, taken, starts[taken % startCount]) ? 0 : 1;
    if (open != 0 && open != taken) {
        for (; taken < kLightSamples; ++taken) open += Blocked(tracer, light, taken, starts[taken % startCount]) ? 0 : 1;
    }
    return glm::mix(1.0f, static_cast<float>(open) / static_cast<float>(taken), light.light.shadowOpacity);
}

float SurfaceEpsilon(const glm::vec3& p) {
    return 0.0008f + 4e-6f * std::max(std::fabs(p.x), std::max(std::fabs(p.y), std::fabs(p.z)));
}

// ---- Surface detail ------------------------------------------------------------------------

struct Texel {
    glm::vec3 color{0.0f};      // light arriving, before N.L
    glm::vec3 direction{0.0f};  // toward it, shorter the more it is spread out
    float ao = 1.0f;
};

uint32_t PackColor(const glm::vec3& c) { return glm::packF3x9_E1x5(glm::clamp(c, glm::vec3(0.0f), glm::vec3(60000.0f))); }
glm::vec3 UnpackColor(uint32_t v) { return glm::unpackF3x9_E1x5(v); }
uint32_t PackDirection(const glm::vec3& d, float ao) { return glm::packUnorm4x8(glm::vec4(d * 0.5f + 0.5f, ao)); }

constexpr uint8_t kBuried = 100;
struct Brick {
    glm::ivec3 cell{0};
    std::vector<uint32_t> color, direction;
    std::vector<uint8_t> state;             // 0 = nothing here, 1 = traced, 2+ = grown from neighbours
                                            // kBuried = traced, but only for want of a neighbour
    int level = 0;                          // 0 = as traced, n = replaced by a brick 2^n times coarser
    int merged = -1;                        // which one
};
struct MergedBrick {
    std::vector<uint32_t> color, direction;
    bool alive = true;                      // false once a coarser one took over
};

Texel ReadTexel(const Brick& b, int i) {
    Texel t;
    t.color = UnpackColor(b.color[static_cast<size_t>(i)]);
    const glm::vec4 d = glm::unpackUnorm4x8(b.direction[static_cast<size_t>(i)]);
    t.direction = glm::vec3(d) * 2.0f - 1.0f;
    t.ao = d.w;
    return t;
}

class DetailBaker {
public:
    DetailBaker(const GIBakeTracer& tracer, const std::vector<GIBakeTraceLight>& lights, const GIBakeProgress& progress)
        : tracer_(tracer) {
        // Filling and merging run several passes over the same range; never show a step back.
        if (progress) progress_ = [&progress, best = 0.0f](float f) mutable { best = std::max(best, f); return progress(best); };
        for (const GIBakeTraceLight& l : lights) lights_.push_back(Prepare(l, tracer));
        for (int i = 0; i < kAoSamples; ++i) {
            const float u = (static_cast<float>(i) + 0.5f) / kAoSamples, a = 2.0f * kPi * RadicalInverse(static_cast<uint32_t>(i));
            const float r = std::sqrt(u);
            aoDirections_.push_back({r * std::cos(a), r * std::sin(a), std::sqrt(1.0f - u)});
        }
    }

    bool run(float texel, size_t maxGpuBytes, GIBakeDetail& out) {
        glm::vec3 lo(std::numeric_limits<float>::max()), hi(-std::numeric_limits<float>::max());
        for (size_t i = 0; i < tracer_.triangles().size(); ++i) {
            if (!tracer_.triangleInfo()[i].receiver) continue;
            const GIBakeTracer::Tri& t = tracer_.triangles()[i];
            for (const glm::vec3& p : {t.a, t.a + t.e1, t.a + t.e2}) { lo = glm::min(lo, p); hi = glm::max(hi, p); }
        }
        if (lo.x > hi.x) return true;       // nothing receives light
        // Merging smooth bricks saves at least half; allow for it, but bound the working memory.
        const size_t maxBricks = std::min<size_t>(150000, maxGpuBytes / kBrickSize / 8 * 3);
        for (texel_ = texel;; texel_ *= 1.1f) {
            origin_ = lo - glm::vec3(3.0f * texel_);
            const glm::dvec3 cells = glm::ceil((glm::dvec3(hi) - glm::dvec3(lo) + 6.0 * double(texel_)) / double(texel_ * kCells)) + 1.0;
            if (cells.x > 1024.0 || cells.y > 1024.0 || cells.z > 1024.0 || cells.x * cells.y * cells.z > 1.6e7) continue;
            grid_ = glm::ivec3(cells);
            if (allocate(maxBricks)) break;
        }
        if (bricks_.empty()) return true;
        if (!ParallelFor(bricks_.size(), 4, progress_, 0.0f, 0.93f, [&](size_t i) { traceBrick(bricks_[i]); })) return false;
        for (uint8_t pass = 1; pass <= 3; ++pass) {
            if (!grow(pass)) return false;
        }
        for (float tolerance = 1.0f;; tolerance *= 1.6f) {
            if (!merge(tolerance)) return false;
            if (gpuBytes() <= maxGpuBytes || tolerance > 40.0f) break;
        }
        pack(out);
        return !progress_ || progress_(1.0f);
    }

private:
    const GIBakeTracer& tracer_;
    GIBakeProgress progress_;
    std::vector<PreparedLight> lights_;
    std::vector<glm::vec3> aoDirections_;
    float texel_ = 0.05f;
    glm::vec3 origin_{0.0f};
    glm::ivec3 grid_{0};
    std::vector<int32_t> lookup_;           // grid cell -> brick, -1 = none
    std::vector<Brick> bricks_;
    std::vector<MergedBrick> merged_;

    size_t cellIndex(const glm::ivec3& c) const {
        return (static_cast<size_t>(c.z) * grid_.y + c.y) * grid_.x + c.x;
    }
    int brickAt(const glm::ivec3& c) const {
        if (glm::any(glm::lessThan(c, glm::ivec3(0))) || glm::any(glm::greaterThanEqual(c, grid_))) return -1;
        return lookup_[cellIndex(c)];
    }

    // Marks the bricks surfaces will be looked up in: the triangle moved off the surface by the
    // shader's offset, against each brick's box (separating axis test).
    bool allocate(size_t maxBricks) {
        lookup_.assign(static_cast<size_t>(grid_.x) * grid_.y * grid_.z, -1);
        bricks_.clear();
        const float cell = texel_ * kCells;
        const glm::vec3 half(cell * 0.5f + texel_ * 0.6f);
        const auto& tris = tracer_.triangles();
        const auto& info = tracer_.triangleInfo();
        for (size_t i = 0; i < tris.size(); ++i) {
            if (!info[i].receiver) continue;
            const glm::vec3 shift = info[i].normal * (GIBakeDetail::kNormalOffset * texel_) - origin_;
            const glm::vec3 v[3] = {tris[i].a + shift, tris[i].a + tris[i].e1 + shift, tris[i].a + tris[i].e2 + shift};
            const glm::vec3 edge[3] = {tris[i].e1, tris[i].e2 - tris[i].e1, -tris[i].e2};
            const glm::vec3 normal = glm::cross(tris[i].e1, tris[i].e2);
            const glm::vec3 pad(texel_ * 0.6f);
            const glm::ivec3 c0 = glm::clamp(glm::ivec3(glm::floor((glm::min(v[0], glm::min(v[1], v[2])) - pad) / cell)), glm::ivec3(0), grid_ - 1);
            const glm::ivec3 c1 = glm::clamp(glm::ivec3(glm::floor((glm::max(v[0], glm::max(v[1], v[2])) + pad) / cell)), glm::ivec3(0), grid_ - 1);
            const float planeRadius = glm::dot(half, glm::abs(normal));
            for (int z = c0.z; z <= c1.z; ++z) for (int y = c0.y; y <= c1.y; ++y) for (int x = c0.x; x <= c1.x; ++x) {
                int32_t& slot = lookup_[cellIndex({x, y, z})];
                if (slot >= 0) continue;
                const glm::vec3 center = (glm::vec3(x, y, z) + 0.5f) * cell;
                if (std::fabs(glm::dot(normal, v[0] - center)) > planeRadius) continue;
                bool apart = false;
                for (int e = 0; e < 3 && !apart; ++e) for (int k = 0; k < 3 && !apart; ++k) {
                    glm::vec3 unit(0.0f);
                    unit[k] = 1.0f;
                    const glm::vec3 axis = glm::cross(edge[e], unit);
                    const float p0 = glm::dot(axis, v[0] - center), p1 = glm::dot(axis, v[1] - center), p2 = glm::dot(axis, v[2] - center);
                    const float r = glm::dot(half, glm::abs(axis));
                    apart = std::min(p0, std::min(p1, p2)) > r || std::max(p0, std::max(p1, p2)) < -r;
                }
                if (apart) continue;
                if (bricks_.size() >= maxBricks) return false;
                slot = static_cast<int32_t>(bricks_.size());
                bricks_.emplace_back();
                bricks_.back().cell = {x, y, z};
            }
        }
        return true;
    }

    // Light at a surface point. Returns false when the point is buried in other geometry, or
    // outside the room it belongs to.
    bool shade(const glm::vec3& q, const glm::vec3& n, const glm::vec3& texelPos, Texel& out) const {
        const float eps = SurfaceEpsilon(q);
        const glm::vec3 start = q + n * eps;
        glm::vec3 t, b;
        Basis(n, t, b);

        const float aoRadius = GIBakeDetail::kAoRadius;
        float occlusion = 0.0f;
        int backs = 0;
        for (const glm::vec3& local : aoDirections_) {
            float distance = 0.0f;
            bool back = false;
            if (!tracer_.nearest(start, t * local.x + b * local.y + n * local.z, aoRadius, distance, back)) continue;
            if (back) ++backs;
            const float open = distance / aoRadius;
            occlusion += (1.0f - open) * (1.0f - open);
        }
        const bool buried = backs * 4 > kAoSamples;
        out.ao = 1.0f - occlusion / static_cast<float>(kAoSamples);

        // Spread over the texel so shadow edges come out antialiased, but never through a wall.
        glm::vec3 starts[8];
        for (int i = 0; i < 8; ++i) {
            const glm::vec3 offset = (t * (RadicalInverse(static_cast<uint32_t>(i)) + 1.0f / 16.0f - 0.5f) +
                                      b * ((static_cast<float>(i) + 0.5f) / 8.0f - 0.5f)) * texel_;
            const float length = glm::length(offset);
            starts[i] = tracer_.occluded(start, offset / length, length) ? start : start + offset;
        }
        glm::vec3 weighted(0.0f), unshadowed(0.0f), behind(0.0f), behindDirection(0.0f);
        float total = 0.0f, unshadowedTotal = 0.0f;
        const PreparedLight* behindLight = nullptr;
        for (const PreparedLight& light : lights_) {
            glm::vec3 radiance, toLight;
            if (!Arriving(light, q, radiance, toLight)) continue;
            const float weight = Luminance(radiance);
            const float facing = glm::dot(n, toLight);
            if (facing <= 0.0f) {
                // This surface gets none of it, but the texel may also serve the lit face around
                // a corner, so keep what arrives in the open.
                if (weight > Luminance(behind)) { behind = radiance; behindDirection = toLight; behindLight = &light; }
                continue;
            }
            unshadowed += toLight * weight;
            unshadowedTotal += weight;
            const float visible = Visibility(tracer_, light, starts, 8);
            if (visible <= 0.0f) continue;
            out.color += radiance * visible;
            weighted += toLight * (weight * visible);
            total += weight * visible;
        }
        if (total > 0.0f) out.direction = weighted / total;
        else if (unshadowedTotal > 0.0f) out.direction = unshadowed / unshadowedTotal;
        else if (Luminance(behind) > 0.0f) {
            out.direction = behindDirection;
            if (!tracer_.occluded(start, glm::normalize(texelPos + n * eps - start + n * 1e-6f), glm::length(texelPos - q) + eps)) {
                out.color = behind * Visibility(tracer_, *behindLight, &texelPos, 1);
            }
        }
        return !buried;
    }

    void traceBrick(Brick& brick) const {
        brick.color.assign(kBrickSize, 0u);
        brick.direction.assign(kBrickSize, PackDirection(glm::vec3(0.0f), 1.0f));
        brick.state.assign(kBrickSize, 0);
        const float reach = (GIBakeDetail::kNormalOffset + 1.8f) * texel_;
        // Texels stacked above the same surface point share its light.
        struct Known { glm::ivec3 key; glm::vec3 normal; Texel texel; bool valid; };
        std::unordered_map<uint64_t, Known> known;
        const float quantum = 1.0f / (texel_ * 0.1f);
        for (int z = 0; z < kBrick; ++z) for (int y = 0; y < kBrick; ++y) for (int x = 0; x < kBrick; ++x) {
            const glm::vec3 p = origin_ + glm::vec3(brick.cell * kCells + glm::ivec3(x, y, z)) * texel_;
            glm::vec3 q, n;
            if (!tracer_.nearestReceiver(p, reach, texel_ * 0.3f, q, n)) continue;
            const glm::ivec3 key(glm::floor((q - origin_) * quantum + 0.5f));
            const uint64_t hash = static_cast<uint64_t>(static_cast<uint32_t>(key.x)) * 73856093u ^
                                  static_cast<uint64_t>(static_cast<uint32_t>(key.y)) * 19349663u ^
                                  static_cast<uint64_t>(static_cast<uint32_t>(key.z)) * 83492791u;
            auto found = known.find(hash);
            if (found == known.end() || found->second.key != key || glm::dot(found->second.normal, n) < 0.999f) {
                Known entry;
                entry.key = key;
                entry.normal = n;
                entry.valid = shade(q, n, p, entry.texel);
                known[hash] = entry;
                found = known.find(hash);
            }
            const size_t i = static_cast<size_t>((z * kBrick + y) * kBrick + x);
            brick.color[i] = PackColor(found->second.texel.color);
            brick.direction[i] = PackDirection(found->second.texel.direction, found->second.texel.ao);
            brick.state[i] = found->second.valid ? 1 : kBuried;
        }
    }

    // A texel by its place in the whole layer. Border texels exist in up to eight bricks.
    bool fetch(const glm::ivec3& c, uint8_t maxState, Texel& out) const {
        if (glm::any(glm::lessThan(c, glm::ivec3(0)))) return false;
        const glm::ivec3 cell = c / kCells;
        const glm::ivec3 local = c - cell * kCells;
        for (int k = 0; k < 8; ++k) {
            const glm::ivec3 back(k & 1, (k >> 1) & 1, (k >> 2) & 1);
            if ((back.x && local.x) || (back.y && local.y) || (back.z && local.z)) continue;
            const int index = brickAt(cell - back);
            if (index < 0) continue;
            const Brick& b = bricks_[static_cast<size_t>(index)];
            const glm::ivec3 l = local + back * kCells;
            const int i = (l.z * kBrick + l.y) * kBrick + l.x;
            if (b.state[static_cast<size_t>(i)] == 0 || b.state[static_cast<size_t>(i)] > maxState) continue;
            out = ReadTexel(b, i);
            return true;
        }
        return false;
    }

    // Spreads valid texels one step into empty ones, so filtering near corners and buried spots
    // never blends in black.
    bool grow(uint8_t pass) {
        struct Grown { uint16_t index; uint32_t color, direction; };
        std::vector<std::vector<Grown>> grown(bricks_.size());
        if (!ParallelFor(bricks_.size(), 64, progress_, 0.93f, 0.02f, [&](size_t bi) {
            const Brick& b = bricks_[bi];
            for (int i = 0; i < kBrickSize; ++i) {
                if (b.state[static_cast<size_t>(i)] != 0 && b.state[static_cast<size_t>(i)] != kBuried) continue;
                const glm::ivec3 c = b.cell * kCells + glm::ivec3(i % kBrick, (i / kBrick) % kBrick, i / (kBrick * kBrick));
                Texel sum;
                sum.ao = 0.0f;
                float weight = 0.0f;
                for (int dz = -1; dz <= 1; ++dz) for (int dy = -1; dy <= 1; ++dy) for (int dx = -1; dx <= 1; ++dx) {
                    Texel t;
                    if (!(dx || dy || dz) || !fetch(c + glm::ivec3(dx, dy, dz), pass, t)) continue;
                    const float w = 1.0f / static_cast<float>(dx * dx + dy * dy + dz * dz);
                    sum.color += t.color * w; sum.direction += t.direction * w; sum.ao += t.ao * w;
                    weight += w;
                }
                if (weight <= 0.0f) continue;
                grown[bi].push_back({static_cast<uint16_t>(i), PackColor(sum.color / weight),
                                     PackDirection(sum.direction / weight, sum.ao / weight)});
            }
        })) return false;
        for (size_t bi = 0; bi < bricks_.size(); ++bi) {
            for (const Grown& g : grown[bi]) {
                bricks_[bi].color[g.index] = g.color;
                bricks_[bi].direction[g.index] = g.direction;
                bricks_[bi].state[g.index] = static_cast<uint8_t>(pass + 1);
            }
        }
        return true;
    }

    // Replaces groups of 2x2x2 bricks by one of half the resolution wherever that looks the same,
    // up to 8 times coarser. Plain walls and floors end up costing very little.
    bool merge(float tolerance) {
        merged_.clear();
        for (Brick& b : bricks_) { b.level = 0; b.merged = -1; }
        for (int level = 1; level <= GIBakeDetail::kMaxLevel; ++level) {
            std::unordered_map<uint64_t, std::vector<int>> groups;
            for (size_t i = 0; i < bricks_.size(); ++i) {
                const glm::ivec3 c = bricks_[i].cell >> level;
                groups[(static_cast<uint64_t>(c.z) << 40) | (static_cast<uint64_t>(c.y) << 20) | static_cast<uint64_t>(c.x)]
                    .push_back(static_cast<int>(i));
            }
            std::vector<const std::vector<int>*> list;
            for (const auto& g : groups) {
                bool ready = g.second.size() > 1;
                for (int i : g.second) ready = ready && bricks_[static_cast<size_t>(i)].level == level - 1;
                if (ready) list.push_back(&g.second);
            }
            std::vector<MergedBrick> results(list.size());
            std::vector<uint8_t> accepted(list.size(), 0);
            if (!ParallelFor(list.size(), 16, progress_, 0.95f, 0.05f, [&](size_t gi) {
                accepted[gi] = coarsen(*list[gi], level, tolerance, results[gi]) ? 1 : 0;
            })) return false;
            for (size_t gi = 0; gi < list.size(); ++gi) {
                if (!accepted[gi]) continue;
                const int index = static_cast<int>(merged_.size());
                merged_.push_back(std::move(results[gi]));
                for (int i : *list[gi]) {
                    Brick& b = bricks_[static_cast<size_t>(i)];
                    if (b.merged >= 0) merged_[static_cast<size_t>(b.merged)].alive = false;
                    b.level = level;
                    b.merged = index;
                }
            }
        }
        return true;
    }

    bool coarsen(const std::vector<int>& children, int level, float tolerance, MergedBrick& out) const {
        const int step = 1 << level;
        const glm::ivec3 base = ((bricks_[static_cast<size_t>(children[0])].cell >> level) << level) * kCells;
        std::vector<Texel> t(kBrickSize);
        std::vector<uint8_t> have(kBrickSize, 0);
        for (int i = 0; i < kBrickSize; ++i) {
            const glm::ivec3 c(i % kBrick, (i / kBrick) % kBrick, i / (kBrick * kBrick));
            have[static_cast<size_t>(i)] = fetch(base + c * step, 255, t[static_cast<size_t>(i)]) ? 1 : 0;
        }
        for (uint8_t pass = 1; pass <= 7; ++pass) {
            bool missing = false;
            for (int i = 0; i < kBrickSize; ++i) {
                if (have[static_cast<size_t>(i)]) continue;
                const glm::ivec3 c(i % kBrick, (i / kBrick) % kBrick, i / (kBrick * kBrick));
                Texel sum;
                sum.ao = 0.0f;
                float weight = 0.0f;
                for (int dz = -1; dz <= 1; ++dz) for (int dy = -1; dy <= 1; ++dy) for (int dx = -1; dx <= 1; ++dx) {
                    const glm::ivec3 q = c + glm::ivec3(dx, dy, dz);
                    if (glm::any(glm::lessThan(q, glm::ivec3(0))) || glm::any(glm::greaterThanEqual(q, glm::ivec3(kBrick)))) continue;
                    const size_t j = static_cast<size_t>((q.z * kBrick + q.y) * kBrick + q.x);
                    if (!have[j] || have[j] > pass) continue;
                    const float w = 1.0f / static_cast<float>(std::max(1, dx * dx + dy * dy + dz * dz));
                    sum.color += t[j].color * w; sum.direction += t[j].direction * w; sum.ao += t[j].ao * w;
                    weight += w;
                }
                if (weight <= 0.0f) { missing = true; continue; }
                t[static_cast<size_t>(i)] = {sum.color / weight, sum.direction / weight, sum.ao / weight};
                have[static_cast<size_t>(i)] = static_cast<uint8_t>(pass + 1);
            }
            if (!missing) break;
        }
        for (int index : children) {
            const Brick& b = bricks_[static_cast<size_t>(index)];
            for (int i = 0; i < kBrickSize; ++i) {
                if (b.state[static_cast<size_t>(i)] == 0) continue;
                const glm::ivec3 c = b.cell * kCells + glm::ivec3(i % kBrick, (i / kBrick) % kBrick, i / (kBrick * kBrick)) - base;
                const glm::vec3 g = glm::vec3(c) / static_cast<float>(step);
                const glm::ivec3 g0 = glm::min(glm::ivec3(g), glm::ivec3(kBrick - 2));
                const glm::vec3 f = g - glm::vec3(g0);
                Texel v;
                v.ao = 0.0f;
                for (int k = 0; k < 8; ++k) {
                    const glm::ivec3 o(k & 1, (k >> 1) & 1, (k >> 2) & 1);
                    const float w = (o.x ? f.x : 1.0f - f.x) * (o.y ? f.y : 1.0f - f.y) * (o.z ? f.z : 1.0f - f.z);
                    const Texel& s = t[static_cast<size_t>(((g0.z + o.z) * kBrick + g0.y + o.y) * kBrick + g0.x + o.x)];
                    v.color += s.color * w; v.direction += s.direction * w; v.ao += s.ao * w;
                }
                const Texel want = ReadTexel(b, i);
                const float light = std::max(want.color.r, std::max(want.color.g, want.color.b));
                const glm::vec3 dc = glm::abs(want.color - v.color);
                const float allowed = tolerance * (0.004f + 0.02f * light);
                if (std::max(dc.r, std::max(dc.g, dc.b)) > allowed) return false;
                if (glm::length(want.direction - v.direction) * light > allowed * 1.5f) return false;
                if (std::fabs(want.ao - v.ao) > 0.02f * tolerance) return false;
            }
        }
        out.color.resize(kBrickSize);
        out.direction.resize(kBrickSize);
        for (size_t i = 0; i < static_cast<size_t>(kBrickSize); ++i) {
            out.color[i] = PackColor(t[i].color);
            out.direction[i] = PackDirection(t[i].direction, t[i].ao);
        }
        return true;
    }

    size_t storedBricks() const {
        size_t n = 0;
        for (const Brick& b : bricks_) n += b.level == 0 ? 1 : 0;
        for (const MergedBrick& m : merged_) n += m.alive ? 1 : 0;
        return n;
    }
    size_t gpuBytes() const { return storedBricks() * kBrickSize * 8 + lookup_.size() * 4; }

    void pack(GIBakeDetail& out) const {
        const int count = static_cast<int>(storedBricks());
        glm::ivec3 atlas(1);
        atlas.x = std::min(64, std::max(1, static_cast<int>(std::ceil(std::cbrt(static_cast<float>(count))))));
        atlas.y = atlas.x;
        atlas.z = (count + atlas.x * atlas.y - 1) / (atlas.x * atlas.y);
        out = GIBakeDetail{};
        out.origin = origin_;
        out.texelSize = texel_;
        out.gridDims = grid_;
        out.atlasBricks = atlas;
        out.index.assign(lookup_.size() * 4, 0);
        const size_t texels = static_cast<size_t>(atlas.x) * atlas.y * atlas.z * kBrickSize;
        out.color.assign(texels, 0u);
        out.direction.assign(texels, PackDirection(glm::vec3(0.0f), 1.0f));
        int next = 0;
        const auto place = [&](const std::vector<uint32_t>& color, const std::vector<uint32_t>& direction) {
            const glm::ivec3 slot(next % atlas.x, (next / atlas.x) % atlas.y, next / (atlas.x * atlas.y));
            ++next;
            for (int z = 0; z < kBrick; ++z) for (int y = 0; y < kBrick; ++y) {
                const size_t row = ((static_cast<size_t>(slot.z * kBrick + z) * (atlas.y * kBrick)) + slot.y * kBrick + y) *
                                   (atlas.x * kBrick) + slot.x * kBrick;
                const size_t from = static_cast<size_t>((z * kBrick + y) * kBrick);
                std::memcpy(&out.color[row], &color[from], kBrick * sizeof(uint32_t));
                std::memcpy(&out.direction[row], &direction[from], kBrick * sizeof(uint32_t));
            }
            return slot;
        };
        std::vector<glm::ivec3> mergedSlot(merged_.size(), glm::ivec3(0));
        for (size_t i = 0; i < merged_.size(); ++i) {
            if (merged_[i].alive) mergedSlot[i] = place(merged_[i].color, merged_[i].direction);
        }
        for (const Brick& b : bricks_) {
            const glm::ivec3 slot = b.level == 0 ? place(b.color, b.direction) : mergedSlot[static_cast<size_t>(b.merged)];
            uint8_t* entry = &out.index[cellIndex(b.cell) * 4];
            entry[0] = static_cast<uint8_t>(slot.x);
            entry[1] = static_cast<uint8_t>(slot.y);
            entry[2] = static_cast<uint8_t>(slot.z);
            entry[3] = static_cast<uint8_t>(b.level + 1);
        }
    }
};

} // namespace

// ---- Tracer --------------------------------------------------------------------------------

void GIBakeTracer::build(std::vector<GIBakeTriangle> source, std::vector<GIBakeMask> masks) {
    nodes_.clear();
    tris_.clear();
    info_.clear();
    masks_ = std::move(masks);
    const uint32_t count = static_cast<uint32_t>(source.size());
    if (count == 0) return;
    std::vector<glm::vec3> lo(count), hi(count), mid(count);
    for (uint32_t i = 0; i < count; ++i) {
        lo[i] = glm::min(source[i].a, glm::min(source[i].b, source[i].c));
        hi[i] = glm::max(source[i].a, glm::max(source[i].b, source[i].c));
        mid[i] = (lo[i] + hi[i]) * 0.5f;
    }
    std::vector<uint32_t> order(count);
    std::iota(order.begin(), order.end(), 0u);
    nodes_.resize(static_cast<size_t>(count) * 2);
    std::atomic<uint32_t> used{1};

    // Binned surface-area heuristic; big subtrees build on their own threads.
    const std::function<void(uint32_t, uint32_t, uint32_t, int)> split = [&](uint32_t index, uint32_t first, uint32_t n, int depth) {
        Node& node = nodes_[index];
        glm::vec3 boxLo(std::numeric_limits<float>::max()), boxHi(-std::numeric_limits<float>::max());
        glm::vec3 midLo = boxLo, midHi = boxHi;
        for (uint32_t i = first; i < first + n; ++i) {
            boxLo = glm::min(boxLo, lo[order[i]]);
            boxHi = glm::max(boxHi, hi[order[i]]);
            midLo = glm::min(midLo, mid[order[i]]);
            midHi = glm::max(midHi, mid[order[i]]);
        }
        node.lo = boxLo;
        node.hi = boxHi;
        node.first = first;
        node.count = n;
        if (n <= 2 || depth > 60) return;
        constexpr int kBins = 16;
        const auto area = [](const glm::vec3& a, const glm::vec3& b) {
            const glm::vec3 d = glm::max(b - a, glm::vec3(0.0f));
            return d.x * d.y + d.y * d.z + d.z * d.x;
        };
        float best = static_cast<float>(n) * area(boxLo, boxHi);
        int bestAxis = -1, bestBin = 0;
        for (int axis = 0; axis < 3; ++axis) {
            const float extent = midHi[axis] - midLo[axis];
            if (extent <= 1e-7f) continue;
            struct Bin { glm::vec3 lo{std::numeric_limits<float>::max()}, hi{-std::numeric_limits<float>::max()}; uint32_t n = 0; } bins[kBins];
            const float scale = kBins / extent;
            for (uint32_t i = first; i < first + n; ++i) {
                const uint32_t tri = order[i];
                Bin& b = bins[std::min(kBins - 1, static_cast<int>((mid[tri][axis] - midLo[axis]) * scale))];
                b.lo = glm::min(b.lo, lo[tri]);
                b.hi = glm::max(b.hi, hi[tri]);
                ++b.n;
            }
            float rightCost[kBins] = {};
            Bin acc;
            for (int k = kBins - 1; k > 0; --k) {
                acc.lo = glm::min(acc.lo, bins[k].lo); acc.hi = glm::max(acc.hi, bins[k].hi); acc.n += bins[k].n;
                rightCost[k] = acc.n ? static_cast<float>(acc.n) * area(acc.lo, acc.hi) : 0.0f;
            }
            acc = Bin{};
            for (int k = 0; k < kBins - 1; ++k) {
                acc.lo = glm::min(acc.lo, bins[k].lo); acc.hi = glm::max(acc.hi, bins[k].hi); acc.n += bins[k].n;
                if (acc.n == 0 || acc.n == n) continue;
                const float cost = static_cast<float>(acc.n) * area(acc.lo, acc.hi) + rightCost[k + 1] + 0.5f * area(boxLo, boxHi);
                if (cost < best) { best = cost; bestAxis = axis; bestBin = k; }
            }
        }
        uint32_t leftCount = 0;
        if (bestAxis >= 0) {
            const float scale = kBins / (midHi[bestAxis] - midLo[bestAxis]);
            const auto it = std::partition(order.begin() + first, order.begin() + first + n, [&](uint32_t tri) {
                return std::min(kBins - 1, static_cast<int>((mid[tri][bestAxis] - midLo[bestAxis]) * scale)) <= bestBin;
            });
            leftCount = static_cast<uint32_t>(it - (order.begin() + first));
        }
        if (leftCount == 0 || leftCount == n) {
            if (n <= 8) return;
            leftCount = n / 2;    // identical centres: any split keeps leaves small
        }
        const uint32_t child = used.fetch_add(2);
        node.first = child;
        node.count = 0;
        if (n > 60000 && depth < 5) {
            auto left = std::async(std::launch::async, split, child, first, leftCount, depth + 1);
            split(child + 1, first + leftCount, n - leftCount, depth + 1);
            left.get();
        } else {
            split(child, first, leftCount, depth + 1);
            split(child + 1, first + leftCount, n - leftCount, depth + 1);
        }
    };
    split(0, 0, count, 0);
    nodes_.resize(used.load());
    tris_.resize(count);
    info_.resize(count);
    for (uint32_t i = 0; i < count; ++i) {
        const GIBakeTriangle& t = source[order[i]];
        tris_[i] = {t.a, t.b - t.a, t.c - t.a};
        info_[i] = {t.normal, t.uvA, t.uvB, t.uvC, t.mask, t.receiver, 0};
    }

    // Edges that only split a flat surface, like the diagonal of a wall, are not borders.
    struct Edge { uint64_t key; uint32_t tri; uint32_t edge; };
    std::vector<Edge> edges;
    const auto cornerKey = [](const glm::vec3& p) {
        uint64_t h = 1469598103934665603ull;
        for (int k = 0; k < 3; ++k) h = (h ^ static_cast<uint64_t>(std::llround(static_cast<double>(p[k]) * 1.0e4))) * 1099511628211ull;
        return h ^ (h >> 29);
    };
    for (uint32_t i = 0; i < count; ++i) {
        const GIBakeTriangle& t = source[order[i]];
        if (!t.receiver) continue;
        const uint64_t keys[3] = {cornerKey(t.a), cornerKey(t.b), cornerKey(t.c)};
        for (uint32_t e = 0; e < 3; ++e) edges.push_back({keys[e] + keys[(e + 1) % 3], i, e});
    }
    std::sort(edges.begin(), edges.end(), [](const Edge& a, const Edge& b) { return a.key < b.key; });
    for (size_t first = 0; first < edges.size();) {
        size_t last = first + 1;
        while (last < edges.size() && edges[last].key == edges[first].key) ++last;
        for (size_t a = first; a < last && last - first <= 8; ++a) for (size_t b = first; b < last; ++b) {
            if (edges[a].tri != edges[b].tri && glm::dot(info_[edges[a].tri].normal, info_[edges[b].tri].normal) > 0.999f) {
                info_[edges[a].tri].flatEdges |= static_cast<uint8_t>(1u << edges[a].edge);
            }
        }
        first = last;
    }
}

bool GIBakeTracer::passesMask(uint32_t tri, float u, float v) const {
    const TriInfo& info = info_[tri];
    if (info.mask < 0) return false;
    const GIBakeMask& m = masks_[static_cast<size_t>(info.mask)];
    const glm::vec2 uv = glm::fract(info.uvA * (1.0f - u - v) + info.uvB * u + info.uvC * v);
    const int x = std::min(m.width - 1, std::max(0, static_cast<int>(uv.x * static_cast<float>(m.width))));
    const int y = std::min(m.height - 1, std::max(0, static_cast<int>(uv.y * static_cast<float>(m.height))));
    return m.alpha[static_cast<size_t>(y) * m.width + x] < m.cutoff;
}

bool GIBakeTracer::occluded(const glm::vec3& o, const glm::vec3& d, float maxT) const {
    if (tris_.empty()) return false;
    const glm::vec3 inv = SafeInverse(d);
    uint32_t stack[128];
    int top = 0;
    stack[top++] = 0;
    while (top > 0) {
        const Node& node = nodes_[stack[--top]];
        if (BoxEntry(node, o, inv, maxT) == std::numeric_limits<float>::infinity()) continue;
        if (node.count == 0) {
            stack[top++] = node.first;
            stack[top++] = node.first + 1;
            continue;
        }
        for (uint32_t i = node.first; i < node.first + node.count; ++i) {
            float t, u, v;
            if (HitTriangle(tris_[i], o, d, maxT, t, u, v) && !passesMask(i, u, v)) return true;
        }
    }
    return false;
}

bool GIBakeTracer::nearest(const glm::vec3& o, const glm::vec3& d, float maxT, float& distance, bool& back) const {
    if (tris_.empty()) return false;
    const glm::vec3 inv = SafeInverse(d);
    const float none = std::numeric_limits<float>::infinity();
    uint32_t stack[128];
    int top = 0;
    stack[top++] = 0;
    float best = maxT;
    uint32_t hit = std::numeric_limits<uint32_t>::max();
    while (top > 0) {
        const Node& node = nodes_[stack[--top]];
        if (BoxEntry(node, o, inv, best) == none) continue;
        if (node.count == 0) {
            const float a = BoxEntry(nodes_[node.first], o, inv, best), b = BoxEntry(nodes_[node.first + 1], o, inv, best);
            const uint32_t nearChild = a <= b ? node.first : node.first + 1, farChild = a <= b ? node.first + 1 : node.first;
            if (std::max(a, b) != none) stack[top++] = farChild;
            if (std::min(a, b) != none) stack[top++] = nearChild;
            continue;
        }
        for (uint32_t i = node.first; i < node.first + node.count; ++i) {
            float t, u, v;
            if (HitTriangle(tris_[i], o, d, best, t, u, v) && !passesMask(i, u, v)) { best = t; hit = i; }
        }
    }
    if (hit == std::numeric_limits<uint32_t>::max()) return false;
    distance = best;
    back = info_[hit].mask < 0 && glm::dot(d, info_[hit].normal) > 0.0f;   // foliage cards have no inside
    return true;
}

bool GIBakeTracer::nearestReceiver(const glm::vec3& p, float radius, float inset, glm::vec3& point, glm::vec3& normal) const {
    if (tris_.empty()) return false;
    uint32_t stack[128];
    int top = 0;
    stack[top++] = 0;
    float best = radius * radius, bestFacing = -1.0f;
    bool found = false;
    uint32_t hit = 0;
    const float slack = radius * 0.02f;
    while (top > 0) {
        const Node& node = nodes_[stack[--top]];
        if (BoxDistance2(node, p) > best * 1.0001f) continue;
        if (node.count == 0) {
            const float a = BoxDistance2(nodes_[node.first], p), b = BoxDistance2(nodes_[node.first + 1], p);
            stack[top++] = a <= b ? node.first + 1 : node.first;
            stack[top++] = a <= b ? node.first : node.first + 1;
            continue;
        }
        for (uint32_t i = node.first; i < node.first + node.count; ++i) {
            if (!info_[i].receiver) continue;
            const glm::vec3 q = ClosestOnTriangle(p, tris_[i].a, tris_[i].e1, tris_[i].e2);
            const glm::vec3 d = p - q;
            const float d2 = glm::dot(d, d), facing = glm::dot(d, info_[i].normal);
            if (facing < -slack || d2 > best * 1.0001f) continue;
            // On a shared edge the face looking most toward the point wins.
            if (found && d2 > best * 0.9999f && facing <= bestFacing) continue;
            best = std::min(best, d2);
            bestFacing = facing;
            point = q;
            normal = info_[i].normal;
            hit = i;
            found = true;
        }
    }
    if (!found) return false;
    const Tri& tri = tris_[hit];
    const glm::vec3 corners[3] = {tri.a, tri.a + tri.e1, tri.a + tri.e2};
    const glm::vec3 across = glm::cross(tri.e1, tri.e2);
    const float area2 = glm::length(across);
    const float perimeter = glm::length(tri.e1) + glm::length(tri.e2) + glm::length(tri.e2 - tri.e1);
    const float limit = std::min(inset, 0.5f * area2 / perimeter);    // at most half the inscribed circle
    glm::vec3 inward[3];
    for (int e = 0; e < 3; ++e) inward[e] = glm::normalize(glm::cross(across, corners[(e + 1) % 3] - corners[e]));
    const auto border = [&](int e) { return (info_[hit].flatEdges & (1u << e)) == 0; };
    glm::vec3 moved = point;
    for (int pass = 0; pass < 3; ++pass) {
        for (int e = 0; e < 3; ++e) {
            if (border(e)) moved += inward[e] * std::max(limit - glm::dot(moved - corners[e], inward[e]), 0.0f);
        }
    }
    // In a corner too sharp for the inset the moves undo each other; stay on the surface there.
    bool inside = std::isfinite(moved.x) && std::isfinite(moved.y) && std::isfinite(moved.z);
    for (int e = 0; e < 3; ++e) inside = inside && (!border(e) || glm::dot(moved - corners[e], inward[e]) >= 0.0f);
    if (inside) point = moved;
    return true;
}

// ---- Entry points --------------------------------------------------------------------------

bool BakeGISurfaceDetail(const GIBakeTracer& tracer, const std::vector<GIBakeTraceLight>& lights, float texelSize,
                         size_t maxGpuBytes, GIBakeDetail& out, const GIBakeProgress& progress) {
    out = GIBakeDetail{};
    if (tracer.empty() || lights.empty()) return true;
    DetailBaker baker(tracer, lights, progress);
    return baker.run(texelSize, maxGpuBytes, out);
}

bool BakeGIProbeDirect(const GIBakeTracer& tracer, const std::vector<GIBakeTraceLight>& sources, const glm::vec3& origin,
                       float spacing, const glm::ivec3& dims, int slabs, std::vector<float>& values,
                       std::vector<uint8_t>& valid, const GIBakeProgress& progress) {
    if (tracer.empty()) return true;
    std::vector<PreparedLight> lights;
    if (slabs >= 12) for (const GIBakeTraceLight& l : sources) lights.push_back(Prepare(l, tracer));
    constexpr int kSphere = 48;
    std::vector<glm::vec3> sphere;
    for (int i = 0; i < kSphere; ++i) {
        const float z = 1.0f - 2.0f * (static_cast<float>(i) + 0.5f) / kSphere, r = std::sqrt(1.0f - z * z);
        const float a = 2.39996323f * static_cast<float>(i);
        sphere.push_back({r * std::cos(a), r * std::sin(a), z});
    }
    const size_t rows = static_cast<size_t>(dims.y) * dims.z;
    return ParallelFor(rows, 4, progress, 0.0f, 1.0f, [&](size_t row) {
        const int y = static_cast<int>(row % static_cast<size_t>(dims.y)), z = static_cast<int>(row / static_cast<size_t>(dims.y));
        for (int x = 0; x < dims.x; ++x) {
            const size_t probe = (static_cast<size_t>(z) * dims.y + y) * dims.x + x;
            const glm::vec3 p = origin + glm::vec3(x, y, z) * spacing;
            // Mostly seeing the unlit side of nearby faces means the probe is inside a wall or on
            // the outside of a room; the caller fills it from its valid neighbours.
            int backs = 0;
            for (const glm::vec3& d : sphere) {
                float distance;
                bool back = false;
                if (tracer.nearest(p, d, spacing * 40.0f, distance, back) && back) ++backs;
            }
            if (backs * 4 > kSphere) valid[probe] = 0;
            if (lights.empty()) continue;
            // Averaged over the probe's cell, so a moving object crosses a shadow smoothly.
            glm::vec3 starts[kProbeSubSamples];
            for (int i = 0; i < kProbeSubSamples; ++i) {
                const glm::vec3 offset = (glm::vec3((i + 0.5f) / kProbeSubSamples, RadicalInverse(static_cast<uint32_t>(i)) + 1.0f / 32.0f,
                                                    std::fmod(0.5f + 0.61803398875f * i, 1.0f)) - 0.5f) * spacing;
                const float length = glm::length(offset);
                starts[i] = length > 1e-5f && tracer.occluded(p, offset / length, length) ? p : p + offset;
            }
            glm::vec3 faces[6] = {};
            for (const PreparedLight& light : lights) {
                glm::vec3 radiance, toLight;
                if (!Arriving(light, p, radiance, toLight)) continue;
                int open = 0;
                for (int i = 0; i < kProbeSubSamples; ++i) open += Blocked(tracer, light, i, starts[i]) ? 0 : 1;
                radiance *= glm::mix(1.0f, static_cast<float>(open) / kProbeSubSamples, light.light.shadowOpacity);
                for (int f = 0; f < 6; ++f) {
                    const float c = (f & 1) ? -toLight[f / 2] : toLight[f / 2];
                    faces[f] += radiance * std::max(c, 0.0f);
                }
            }
            float* out = &values[(probe * static_cast<size_t>(slabs) + 6) * 4];
            for (int f = 0; f < 6; ++f) {
                out[f * 4] = faces[f].r; out[f * 4 + 1] = faces[f].g; out[f * 4 + 2] = faces[f].b;
            }
        }
    });
}

#endif // !MODULARITY_RUNTIME_ONLY
