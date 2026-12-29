#pragma once

#include <chrono>
#include <random>
#include "ScriptRuntime.h"
#include "ModuUIScriptApi.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cctype>
#include <cstddef>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <typeinfo>
#include <unordered_map>
#include <utility>
#include <vector>

// Lets a generated wrapper tell a ModuCPP script apart from a plain native C++ one, so it
// only emits Script_ResetState where ModuCPP::ResetScriptState actually exists.
#define MODULARITY_MODUCPP_SCRIPT_API 1

namespace ModuCPP {

using vec2 = glm::vec2;
using vec3 = glm::vec3;
using vec4 = glm::vec4;
using Vector2 = vec2;
using Vector3 = vec3;
using Vector4 = vec4;
using Vec2 = vec2;
using Vec3 = vec3;
using Vec4 = vec4;
// Rotations as a quaternion. Added for ModuInput.XR, whose tracked poses are
// genuinely quaternions - Euler angles cannot represent a headset orientation
// without gimbal problems - but useful anywhere a rotation needs composing or
// interpolating. SceneObject.rotation stays Euler degrees; this does not change
// how transforms are stored or serialized.
using quat = glm::quat;
using Quaternion = quat;
using string = std::string;
#if __cplusplus >= 201703L
inline constexpr std::nullptr_t null = nullptr;
#else
static constexpr std::nullptr_t null = nullptr;
#endif

// `Vec3.Zero`, `Vector2.One`, ... (the transpiler lowers them here; the types themselves are
// plain glm vectors, which have no named constants). Forward is -Z, like Transform.Forward().
namespace VecConst2 {
inline vec2 Zero() { return vec2(0.0f); }
inline vec2 One() { return vec2(1.0f); }
inline vec2 Up() { return vec2(0.0f, 1.0f); }
inline vec2 Down() { return vec2(0.0f, -1.0f); }
inline vec2 Left() { return vec2(-1.0f, 0.0f); }
inline vec2 Right() { return vec2(1.0f, 0.0f); }
} // namespace VecConst2
namespace VecConst3 {
inline vec3 Zero() { return vec3(0.0f); }
inline vec3 One() { return vec3(1.0f); }
inline vec3 Up() { return vec3(0.0f, 1.0f, 0.0f); }
inline vec3 Down() { return vec3(0.0f, -1.0f, 0.0f); }
inline vec3 Left() { return vec3(-1.0f, 0.0f, 0.0f); }
inline vec3 Right() { return vec3(1.0f, 0.0f, 0.0f); }
inline vec3 Forward() { return vec3(0.0f, 0.0f, -1.0f); }
inline vec3 Back() { return vec3(0.0f, 0.0f, 1.0f); }
} // namespace VecConst3
namespace VecConst4 {
inline vec4 Zero() { return vec4(0.0f); }
inline vec4 One() { return vec4(1.0f); }
} // namespace VecConst4

inline glm::vec3 GetObjectReferencePosition(ScriptContext& ctx, const SceneObject& object) {
    if (HasUIComponent(object) && object.ui.type != UIElementType::None) {
        glm::vec2 worldUiPos(object.ui.position.x, object.ui.position.y);
        int parentId = object.parentId;
        int guard = 0;
        while (parentId >= 0 && guard < 256) {
            ++guard;
            SceneObject* parent = ctx.FindObjectById(parentId);
            if (!parent) break;
            if (HasUIComponent(*parent) && parent->ui.type != UIElementType::None) {
                worldUiPos += parent->ui.position;
                parentId = parent->parentId;
                continue;
            }
            worldUiPos += glm::vec2(parent->position.x, parent->position.y);
            break;
        }
        return glm::vec3(worldUiPos.x, worldUiPos.y, object.position.z);
    }
    return object.position;
}


using String = std::string;
template <typename T> using Array = std::vector<T>;
template <typename T> using List = std::vector<T>;
template <typename K, typename V> using Map = std::unordered_map<K, V>;

template <typename T>
inline T MakoPop(List<T>& values) {
    if (values.empty()) throw std::runtime_error("pop() called on empty list");
    T value = std::move(values.back());
    values.pop_back();
    return value;
}

template <typename T>
inline const T& MakoFirst(const List<T>& values) {
    if (values.empty()) throw std::runtime_error("first() called on empty list");
    return values.front();
}

template <typename T>
inline const T& MakoLast(const List<T>& values) {
    if (values.empty()) throw std::runtime_error("last() called on empty list");
    return values.back();
}

template <typename T, typename U>
inline bool MakoHas(const List<T>& values, const U& value) {
    return std::find(values.begin(), values.end(), value) != values.end();
}

namespace Math {
template <typename T>
inline T Max(const T& a, const T& b) {
    return std::max(a, b);
}

template <typename T>
inline T Min(const T& a, const T& b) {
    return std::min(a, b);
}

template <typename T>
inline T Clamp(const T& value, const T& minValue, const T& maxValue) {
    return std::clamp(value, minValue, maxValue);
}

inline float Clamp01(float value) {
    return std::clamp(value, 0.0f, 1.0f);
}

template <typename T>
inline T Abs(const T& value) {
    using std::abs;
    return abs(value);
}

inline float Lerp(float a, float b, float t) {
    return a + (b - a) * t;
}

template <typename T>
inline T Mix(const T& a, const T& b, float t) {
    return glm::mix(a, b, t);
}

inline float Distance(const Vector2& a, const Vector2& b) {
    return glm::distance(a, b);
}

inline float Distance(const Vector3& a, const Vector3& b) {
    return glm::distance(a, b);
}

inline float Length(const Vector2& v) { return glm::length(v); }
inline float Length(const Vector3& v) { return glm::length(v); }

inline float Sqrt(float v) { return std::sqrt(v); }
inline float Pow(float base, float exponent) { return std::pow(base, exponent); }
inline float Exp(float v) { return std::exp(v); }
inline float Sin(float radians) { return std::sin(radians); }
inline float Cos(float radians) { return std::cos(radians); }
inline float Tan(float radians) { return std::tan(radians); }
inline float Asin(float v) { return std::asin(v); }
inline float Acos(float v) { return std::acos(v); }
inline float Atan(float v) { return std::atan(v); }
inline float Atan2(float y, float x) { return std::atan2(y, x); }
inline float Round(float v) { return std::round(v); }
inline float Floor(float v) { return std::floor(v); }
inline float Ceil(float v) { return std::ceil(v); }
template <typename T> inline T Sign(const T& v) { return (v > T(0)) ? T(1) : ((v < T(0)) ? T(-1) : T(0)); }

inline float Radians(float degrees) { return glm::radians(degrees); }
inline float Degrees(float radians) { return glm::degrees(radians); }
inline float Pi() { return glm::pi<float>(); }
inline float TwoPi() { return glm::two_pi<float>(); }

inline float Dot(const Vector2& a, const Vector2& b) { return glm::dot(a, b); }
inline float Dot(const Vector3& a, const Vector3& b) { return glm::dot(a, b); }
inline Vector2 Normalize(const Vector2& v) { return glm::normalize(v); }
inline Vector3 Normalize(const Vector3& v) { return glm::normalize(v); }
inline Vector3 Cross(const Vector3& a, const Vector3& b) { return glm::cross(a, b); }
} // namespace Math

// Random - there was no RNG in the script API at all, so every script that wanted
// one rolled its own LCG. Seeded once from the clock; SetSeed makes a run repeatable.
namespace Random {

inline std::mt19937& engine() {
    static std::mt19937 gen(static_cast<unsigned int>(
        std::chrono::steady_clock::now().time_since_epoch().count()));
    return gen;
}

inline void SetSeed(int seed) { engine().seed(static_cast<unsigned int>(seed)); }

// 0.0 .. 1.0 inclusive-ish (as std::uniform_real_distribution defines it).
inline float Value() {
    std::uniform_real_distribution<float> d(0.0f, 1.0f);
    return d(engine());
}

inline float Range(float minInclusive, float maxExclusive) {
    if (maxExclusive <= minInclusive) return minInclusive;
    std::uniform_real_distribution<float> d(minInclusive, maxExclusive);
    return d(engine());
}

// maxExclusive is exclusive, matching the float overload and Unity's Random.Range(int,int).
inline int Range(int minInclusive, int maxExclusive) {
    if (maxExclusive <= minInclusive) return minInclusive;
    std::uniform_int_distribution<int> d(minInclusive, maxExclusive - 1);
    return d(engine());
}

inline bool Chance(float probability) { return Value() < probability; }

} // namespace Random


namespace UI {
inline void Separator() { ::ModuGUI::Separator(); }
inline void Text(const char* text) { ::ModuGUI::TextUnformatted(text ? text : ""); }
inline void Text(const std::string& text) { ::ModuGUI::TextUnformatted(text.c_str()); }
inline void TextDisabled(const char* text) { ::ModuGUI::TextDisabled("%s", text ? text : ""); }
inline void TextDisabled(const std::string& text) { ::ModuGUI::TextDisabled("%s", text.c_str()); }
inline void TextFmt(const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    ::ModuGUI::TextV(fmt ? fmt : "", args);
    va_end(args);
}
inline void TextDisabledFmt(const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    ::ModuGUI::PushStyleColor(ImGuiCol_Text, ::ModuGUI::GetStyle().Colors[ImGuiCol_TextDisabled]);
    ::ModuGUI::TextV(fmt ? fmt : "", args);
    ::ModuGUI::PopStyleColor();
    va_end(args);
}
} // namespace UI

struct ScriptInt {
    int value = 0;

    constexpr operator int() const { return value; }
};

inline std::string operator+(const std::string& lhs, ScriptInt rhs) {
    return lhs + std::to_string(rhs.value);
}

inline std::string operator+(const char* lhs, ScriptInt rhs) {
    return std::string(lhs ? lhs : "") + std::to_string(rhs.value);
}

inline std::string operator+(ScriptInt lhs, const std::string& rhs) {
    return std::to_string(lhs.value) + rhs;
}

inline std::string operator+(ScriptInt lhs, const char* rhs) {
    return std::to_string(lhs.value) + std::string(rhs ? rhs : "");
}

inline ScriptInt IntRD(float value) {
    return ScriptInt{ static_cast<int>(std::floor(value)) };
}

inline ScriptInt IntR(float value) {
    return ScriptInt{ static_cast<int>(std::lround(value)) };
}

inline ScriptInt IntRU(float value) {
    return ScriptInt{ static_cast<int>(std::ceil(value)) };
}

// FloatR(value, decimals) - returns a string-convertible wrapper formatted to
// the requested number of decimals. Used like: "x: " + FloatR(x, 2).
struct ScriptFloat {
    std::string text;
    operator std::string() const { return text; }
};

inline ScriptFloat FloatR(float value, int decimals = 2) {
    if (decimals < 0) decimals = 0;
    if (decimals > 9) decimals = 9;
    char buffer[64];
    std::snprintf(buffer, sizeof(buffer), "%.*f", decimals, value);
    return ScriptFloat{ std::string(buffer) };
}

inline std::string operator+(const std::string& lhs, const ScriptFloat& rhs) { return lhs + rhs.text; }
inline std::string operator+(const ScriptFloat& lhs, const std::string& rhs) { return lhs.text + rhs; }
inline std::string operator+(const char* lhs, const ScriptFloat& rhs) {
    return std::string(lhs ? lhs : "") + rhs.text;
}
inline std::string operator+(const ScriptFloat& lhs, const char* rhs) {
    return lhs.text + std::string(rhs ? rhs : "");
}

inline std::string TextR(const std::string& value) { return value; }
inline std::string TextR(const char* value) { return value ? std::string(value) : std::string(); }
inline std::string TextR(bool value) { return value ? "true" : "false"; }
inline std::string TextR(int value) { return std::to_string(value); }
inline std::string TextR(unsigned int value) { return std::to_string(value); }
inline std::string TextR(long value) { return std::to_string(value); }
inline std::string TextR(unsigned long value) { return std::to_string(value); }
inline std::string TextR(long long value) { return std::to_string(value); }
inline std::string TextR(unsigned long long value) { return std::to_string(value); }
inline std::string TextR(float value) { return FloatR(value).text; }
inline std::string TextR(double value) { return FloatR(static_cast<float>(value)).text; }

namespace detail {
#if __cplusplus >= 201703L
inline thread_local ScriptContext* gCtx = nullptr;
inline thread_local float gFrameDeltaTime = 0.0f;
inline thread_local float gFrameFps = 0.0f;
#else
static thread_local ScriptContext* gCtx = nullptr;
static thread_local float gFrameDeltaTime = 0.0f;
static thread_local float gFrameFps = 0.0f;
#endif

inline std::string settingKeyFromLabel(const char* label) {
    if (!label || !*label) return "value";
    std::string raw(label);
    const size_t hiddenPos = raw.find("##");
    if (hiddenPos != std::string::npos) {
        raw = raw.substr(0, hiddenPos);
    }

    std::string key;
    key.reserve(raw.size() + 8);
    bool prevUnderscore = false;
    for (char ch : raw) {
        const unsigned char c = static_cast<unsigned char>(ch);
        if (std::isalnum(c) != 0) {
            key.push_back(static_cast<char>(std::tolower(c)));
            prevUnderscore = false;
        } else if (!prevUnderscore) {
            key.push_back('_');
            prevUnderscore = true;
        }
    }

    while (!key.empty() && key.front() == '_') key.erase(key.begin());
    while (!key.empty() && key.back() == '_') key.pop_back();
    if (key.empty()) key = "value";
    return key;
}

inline std::string makeScriptInstanceKey(const ScriptContext& ctx, const std::string& suffix) {
    std::string key;
    if (ctx.script && !ctx.script->path.empty()) {
        key = ctx.script->path;
    } else if (ctx.script) {
        key = "script:" + std::to_string(reinterpret_cast<uintptr_t>(ctx.script));
    } else {
        key = "script:none";
    }

    if (ctx.object) {
        key += "|obj:" + std::to_string(ctx.object->id);
        if (ctx.script) {
            auto it = std::find_if(ctx.object->scripts.begin(), ctx.object->scripts.end(),
                                   [&](const ScriptComponent& s) { return &s == ctx.script; });
            if (it != ctx.object->scripts.end()) {
                key += "|slot:" + std::to_string(std::distance(ctx.object->scripts.begin(), it));
            }
        }
    }

    key += "|" + suffix;
    return key;
}

// Two independent guards keep a recompiled script from tripping over the previous build's
// store. Editing a script while the editor runs compiles it into a second .so, and because
// unloadAll never calls dlclose the previous copy stays mapped, so both copies are live in
// the same process.
//
//  1. ScriptCompiler builds script objects with -fno-gnu-unique, so these statics are
//     ordinary weak symbols that RTLD_LOCAL keeps private to each .so. That is the real
//     fix: each build gets its own store, and no .so ever touches another's nodes.
//  2. Size/Align are defaulted on purpose and should never be passed explicitly: they fold
//     the layout of T into the store's mangled name, so even where guard 1 is unavailable
//     (a toolchain with no such flag) two builds only share a store when T's footprint
//     matches. Note this is strictly weaker - it cannot see a layout change *inside* an
//     indirect member, because std::vector<T> is 24 bytes whatever T is. That gap is what
//     made a reshaped element type destroy the old build's nodes at the wrong offsets: a
//     free() on a garbage pointer, then a heap abort in whatever allocated next.
template <typename T, std::size_t Size = sizeof(T), std::size_t Align = alignof(T)>
std::unordered_map<std::string, T>& configStore() {
    static std::unordered_map<std::string, T> store;
    return store;
}

template <typename T, std::size_t Size = sizeof(T), std::size_t Align = alignof(T)>
std::unordered_map<std::string, T>& stateStore() {
    static std::unordered_map<std::string, T> store;
    return store;
}

struct TimerState {
    float interval = 0.0f;
    float elapsed = 0.0f;
    bool started = false;
};

inline std::unordered_map<const float*, TimerState>& timerStore() {
    static std::unordered_map<const float*, TimerState> store;
    return store;
}

// Every store above is a function-local static in an inline function. Built -fno-gnu-unique
// (see configStore) those are per-.so, so this clearer list is per-.so too: a module's
// Script_ResetState clears exactly its own stores, and ScriptRuntime::unloadAll walks every
// loaded module. Without that flag GCC emits them STB_GNU_UNIQUE ("u" in nm -D), one
// instance per process bound to every later dlopen, and the list would span modules.
//
// Either way the stores outlive a play session - the same .so stays mapped and keeps its
// config, private fields and half-elapsed timers - so ResetScriptState is what actually
// drops them. Config<T>/State<T> park a clearer here on first use because their T is only
// known inside the script, so nothing outside can name the store to clear it.
inline std::vector<void (*)()>& stateClearers() {
    static std::vector<void (*)()> clearers;
    return clearers;
}

// The `registered` latch is layout-keyed for the same reason the stores are: on a toolchain
// where these stay STB_GNU_UNIQUE and it is keyed on T alone, it would be one object per
// process, so a recompiled script would find it already true and never register a clearer
// for its own store, leaking that state for the rest of the session.
template <typename T, std::size_t Size = sizeof(T), std::size_t Align = alignof(T)>
inline void registerConfigClearer() {
    static const bool registered = [] {
        stateClearers().push_back([] { configStore<T>().clear(); });
        return true;
    }();
    (void)registered;
}

template <typename T, std::size_t Size = sizeof(T), std::size_t Align = alignof(T)>
inline void registerStateClearer() {
    static const bool registered = [] {
        stateClearers().push_back([] { stateStore<T>().clear(); });
        return true;
    }();
    (void)registered;
}

template <typename T>
struct SubScriptSerializer;
} // namespace detail

struct Scope {
    explicit Scope(ScriptContext& ctx) : previous(detail::gCtx) {
        detail::gCtx = &ctx;
    }

    ~Scope() {
        detail::gCtx = previous;
    }

    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;

private:
    ScriptContext* previous;
};

inline ScriptContext* ctxPtr() {
    return detail::gCtx;
}

inline ScriptContext& ctx() {
    return *detail::gCtx;
}

// resolve an object ref string the same way the transpiler helper does: ResolveObjectRef
// for "Object.ID-N" refs, then FindObjectByName for bare names ( [ObjectList] entries
// can be stored as either form ).
inline SceneObject* SmartResolveRef(const std::string& ref) {
    ScriptContext* c = ctxPtr();
    if (!c || ref.empty()) return nullptr;
    if (SceneObject* o = c->ResolveObjectRef(ref)) return o;
    return c->FindObjectByName(ref);
}

// UI accessors for [ObjectRef] string fields. the transpiler rewrites
//   field.UI.Exists            -> UIExists(field)
//   field.UI.Position          -> UIPosition(field)  ( = value -> SetUIPosition )
//   field.UI.Size              -> UISize(field)      ( = value -> SetUISize )
// for known [ObjectRef] fields. empty/unresolvable refs: reads return zero, writes no-op.
inline bool UIExists(const std::string& ref) {
    if (SceneObject* o = SmartResolveRef(ref)) return ::HasUIComponent(*o);
    return false;
}

inline glm::vec2 UIPosition(const std::string& ref) {
    if (SceneObject* o = SmartResolveRef(ref)) return o->ui.position;
    return glm::vec2(0.0f);
}

inline void SetUIPosition(const std::string& ref, const glm::vec2& value) {
    SceneObject* o = SmartResolveRef(ref);
    if (!o || o->IsInvariable) return;
    if (o->ui.position != value) {
        o->ui.position = value;
        if (auto* c = ctxPtr()) c->MarkDirty();
    }
}

inline glm::vec2 UISize(const std::string& ref) {
    if (SceneObject* o = SmartResolveRef(ref)) return o->ui.size;
    return glm::vec2(0.0f);
}

inline void SetUISize(const std::string& ref, const glm::vec2& value) {
    SceneObject* o = SmartResolveRef(ref);
    if (!o || o->IsInvariable) return;
    if (o->ui.size != value) {
        o->ui.size = value;
        if (auto* c = ctxPtr()) c->MarkDirty();
    }
}

// Audio.PlayOneShot(refOrPath, vol=1.0f): a scene object with an audio source plays that
// source's clip, anything else is treated as a literal clip path. safe with empty input.
namespace Audio {
inline bool PlayOneShot(const std::string& refOrPath, float volumeScale = 1.0f) {
    ScriptContext* c = ctxPtr();
    if (!c || refOrPath.empty()) return false;
    if (SceneObject* source = SmartResolveRef(refOrPath)) {
        if (source->hasAudioSource && !source->audioSource.clipPath.empty()) {
            return c->PlayObjectAudioOneShot(source->id, source->audioSource.clipPath, volumeScale);
        }
    }
    return c->PlayAudioOneShot(refOrPath, volumeScale);
}
} // namespace Audio

// Particles.*(ref): drive a scene object's Particle System. All are safe with an empty or
// unresolved ref, or an object without a Particle System.
//   Play(ref)        restarts emission from time zero, so its start delay and bursts fire
//                    again. Particles already in flight are kept: two quick hits overlap
//                    instead of the second one cutting the first off.
//   Emit(ref, n)     spawns n particles on the next frame with the system's start settings,
//                    whether or not it is playing - one-off bursts from an idle system.
//   Stop(ref)        stops emitting and clears every live particle.
//   IsAlive(ref)     still emitting, or particles still on screen.
// Give an on-demand effect Looping off and Play On Awake off, or it also fires on its own.
namespace Particles {
namespace detail {
inline ParticleSystem2DComponent* Find(const std::string& ref) {
    if (ref.empty()) return nullptr;
    SceneObject* o = SmartResolveRef(ref);
    if (!o || !o->hasParticleSystem2D) return nullptr;
    return &o->particleSystem2D;
}
} // namespace detail

inline bool Play(const std::string& ref) {
    ParticleSystem2DComponent* ps = detail::Find(ref);
    if (!ps) return false;
    ps->runtimeTime = 0.0f;
    ps->runtimeAccumulator = 0.0f;
    ps->runtimeInitialized = true; // already "started": the engine must not restart it over us
    ps->playing = true;
    ps->paused = false;
    ++ps->runtimeEmitSalt;
    return true;
}

inline bool Emit(const std::string& ref, int count) {
    ParticleSystem2DComponent* ps = detail::Find(ref);
    if (!ps || count <= 0) return false;
    ps->runtimePendingEmit += count;
    ++ps->runtimeEmitSalt;
    return true;
}

inline void Stop(const std::string& ref) {
    ParticleSystem2DComponent* ps = detail::Find(ref);
    if (!ps) return;
    ps->playing = false;
    ps->paused = false;
    ps->particles.clear();
    ps->runtimePendingEmit = 0;
}

inline bool IsAlive(const std::string& ref) {
    const ParticleSystem2DComponent* ps = detail::Find(ref);
    return ps && (ps->playing || !ps->particles.empty() || ps->runtimePendingEmit > 0);
}
} // namespace Particles

// Height / surface queries against a Terrain component (the object `ref` names). Header-only so a
// compiled script needs nothing from the engine beyond the SceneObject layout. All positions are
// world space; every function is safe on an unresolved ref or a terrain without data.
namespace Terrain {
namespace detail {
inline SceneObject* Find(const std::string& ref) {
    if (ref.empty()) return nullptr;
    SceneObject* o = SmartResolveRef(ref);
    if (!o || !o->hasTerrain || !o->terrain.enabled || !o->terrain.hasData()) return nullptr;
    return o;
}
inline glm::mat4 World(const SceneObject& o) {
    glm::mat4 m(1.0f);
    m = glm::translate(m, o.position);
    m = glm::rotate(m, glm::radians(o.rotation.x), glm::vec3(1.0f, 0.0f, 0.0f));
    m = glm::rotate(m, glm::radians(o.rotation.y), glm::vec3(0.0f, 1.0f, 0.0f));
    m = glm::rotate(m, glm::radians(o.rotation.z), glm::vec3(0.0f, 0.0f, 1.0f));
    return glm::scale(m, o.scale);
}
// Terrain-local height in metres (same triangulation as the renderer and the collider).
inline float LocalHeight(const TerrainComponent& t, float lx, float lz, bool* inside) {
    const float half = t.size * 0.5f;
    const float cell = t.size / static_cast<float>(t.resolution - 1);
    if (inside) *inside = lx >= -half && lx <= half && lz >= -half && lz <= half;
    const float maxIndex = static_cast<float>(t.resolution - 1);
    const float fx = std::min(std::max((lx + half) / cell, 0.0f), maxIndex);
    const float fz = std::min(std::max((lz + half) / cell, 0.0f), maxIndex);
    const int x0 = std::min(static_cast<int>(fx), t.resolution - 2);
    const int z0 = std::min(static_cast<int>(fz), t.resolution - 2);
    const float tx = fx - static_cast<float>(x0);
    const float tz = fz - static_cast<float>(z0);
    const std::vector<float>& h = *t.heights;
    const auto at = [&](int x, int z) { return h[static_cast<size_t>(z) * static_cast<size_t>(t.resolution) + static_cast<size_t>(x)]; };
    const float ha = at(x0, z0), hb = at(x0 + 1, z0), hc = at(x0, z0 + 1), hd = at(x0 + 1, z0 + 1);
    const float n = tz <= tx ? ha + (hb - ha) * tx + (hd - hb) * tz : ha + (hd - hc) * tx + (hc - ha) * tz;
    return t.heightOffset + n * t.heightScale;
}
inline bool ToLocal(const SceneObject& o, float wx, float wz, glm::mat4& world, glm::vec3& local) {
    world = World(o);
    const glm::mat4 inv = glm::inverse(world);
    local = glm::vec3(inv * glm::vec4(wx, o.position.y, wz, 1.0f));
    bool inside = false;
    const float ly = LocalHeight(o.terrain, local.x, local.z, &inside);
    if (!inside) return false;
    const glm::vec3 surface = glm::vec3(world * glm::vec4(local.x, ly, local.z, 1.0f));
    local = glm::vec3(inv * glm::vec4(wx, surface.y, wz, 1.0f));   // one refinement for tilted terrains
    return true;
}
} // namespace detail

inline bool Exists(const std::string& ref) { return detail::Find(ref) != nullptr; }

// World Y of the ground at (x, z), or `fallback` outside the terrain.
inline float HeightAt(const std::string& ref, float x, float z, float fallback = 0.0f) {
    const SceneObject* o = detail::Find(ref);
    if (!o) return fallback;
    glm::mat4 world;
    glm::vec3 local;
    if (!detail::ToLocal(*o, x, z, world, local)) return fallback;
    const float ly = detail::LocalHeight(o->terrain, local.x, local.z, nullptr);
    return glm::vec3(world * glm::vec4(local.x, ly, local.z, 1.0f)).y;
}

// World-space surface normal at (x, z); straight up outside the terrain.
inline glm::vec3 NormalAt(const std::string& ref, float x, float z) {
    const SceneObject* o = detail::Find(ref);
    if (!o) return glm::vec3(0.0f, 1.0f, 0.0f);
    glm::mat4 world;
    glm::vec3 local;
    if (!detail::ToLocal(*o, x, z, world, local)) return glm::vec3(0.0f, 1.0f, 0.0f);
    const float d = std::max(0.05f, o->terrain.size / static_cast<float>(o->terrain.resolution - 1));
    const float hx0 = detail::LocalHeight(o->terrain, local.x - d, local.z, nullptr);
    const float hx1 = detail::LocalHeight(o->terrain, local.x + d, local.z, nullptr);
    const float hz0 = detail::LocalHeight(o->terrain, local.x, local.z - d, nullptr);
    const float hz1 = detail::LocalHeight(o->terrain, local.x, local.z + d, nullptr);
    const glm::vec3 n = glm::normalize(glm::vec3(hx0 - hx1, 2.0f * d, hz0 - hz1));
    return glm::normalize(glm::vec3(glm::transpose(glm::inverse(world)) * glm::vec4(n, 0.0f)));
}

// Paint weights at (x, z): x grass, y forest floor, z path, w rock (sums to 1). Grass outside the terrain.
inline glm::vec4 LayerWeightAt(const std::string& ref, float x, float z) {
    const SceneObject* o = detail::Find(ref);
    if (!o || !o->terrain.splat) return glm::vec4(1.0f, 0.0f, 0.0f, 0.0f);
    glm::mat4 world;
    glm::vec3 local;
    if (!detail::ToLocal(*o, x, z, world, local)) return glm::vec4(1.0f, 0.0f, 0.0f, 0.0f);
    const TerrainComponent& t = o->terrain;
    const int res = t.splatResolution;
    const std::vector<uint8_t>& splat = *t.splat;
    if (splat.size() < static_cast<size_t>(res) * static_cast<size_t>(res) * 4u) return glm::vec4(1.0f, 0.0f, 0.0f, 0.0f);
    const int i = std::min(std::max(static_cast<int>((local.x / t.size + 0.5f) * static_cast<float>(res)), 0), res - 1);
    const int j = std::min(std::max(static_cast<int>((local.z / t.size + 0.5f) * static_cast<float>(res)), 0), res - 1);
    const uint8_t* texel = &splat[(static_cast<size_t>(j) * static_cast<size_t>(res) + static_cast<size_t>(i)) * 4u];
    const glm::vec4 w(texel[0], texel[1], texel[2], texel[3]);
    const float sum = w.x + w.y + w.z + w.w;
    return sum > 0.5f ? w / sum : glm::vec4(1.0f, 0.0f, 0.0f, 0.0f);
}

// True where the ground is painted as a path (weight above `threshold`).
inline bool IsPath(const std::string& ref, float x, float z, float threshold = 0.5f) {
    return LayerWeightAt(ref, x, z).z >= threshold;
}
} // namespace Terrain

template <typename T>
inline T& Config() {
    detail::registerConfigClearer<T>();
    ScriptContext& scriptCtx = ctx();
    const std::string key = detail::makeScriptInstanceKey(
        scriptCtx,
        std::string("config:") + typeid(T).name());
    return detail::configStore<T>()[key];
}

template <typename T>
inline T& State() {
    detail::registerStateClearer<T>();
    ScriptContext& scriptCtx = ctx();
    const std::string key = detail::makeScriptInstanceKey(
        scriptCtx,
        std::string("state:") + typeid(T).name());
    return detail::stateStore<T>()[key];
}

// Drops every per-instance config, private field and timer the loaded scripts have
// accumulated. The engine calls this through the script's Script_ResetState export from
// ScriptRuntime::unloadAll, which runs on play enter, play exit and after a compile batch,
// so a play session always starts from the authored state instead of resuming the last one.
inline void ResetScriptState() {
    detail::timerStore().clear();
    for (void (*clearer)() : detail::stateClearers()) {
        if (clearer) clearer();
    }
}

inline void BindSetting(ScriptContext& ctx, const char* key, bool& value) {
    ctx.AutoSetting(key, value);
}

inline void BindSetting(ScriptContext& ctx, const std::string& key, bool& value) {
    ctx.AutoSetting(key, value);
}

inline void BindSetting(const char* key, bool& value) {
    if (ScriptContext* scriptCtx = ctxPtr()) BindSetting(*scriptCtx, key, value);
}

inline void BindSetting(ScriptContext& ctx, const char* key, float& value) {
    ctx.AutoSetting(key, value);
}

inline void BindSetting(ScriptContext& ctx, const std::string& key, float& value) {
    ctx.AutoSetting(key, value);
}

inline void BindSetting(const char* key, float& value) {
    if (ScriptContext* scriptCtx = ctxPtr()) BindSetting(*scriptCtx, key, value);
}

inline void BindSetting(ScriptContext& ctx, const char* key, int& value) {
    ctx.AutoSetting(key, value);
}

inline void BindSetting(ScriptContext& ctx, const std::string& key, int& value) {
    ctx.AutoSetting(key, value);
}

inline void BindSetting(const char* key, int& value) {
    if (ScriptContext* scriptCtx = ctxPtr()) BindSetting(*scriptCtx, key, value);
}

inline void BindSetting(ScriptContext& ctx, const char* key, vec3& value) {
    ctx.AutoSetting(key, value);
}

inline void BindSetting(ScriptContext& ctx, const std::string& key, vec3& value) {
    ctx.AutoSetting(key, value);
}

inline void BindSetting(const char* key, vec3& value) {
    if (ScriptContext* scriptCtx = ctxPtr()) BindSetting(*scriptCtx, key, value);
}

inline void BindSetting(ScriptContext& ctx, const char* key, std::string& value) {
    ctx.AutoSetting(key, value);
}

inline void BindSetting(ScriptContext& ctx, const std::string& key, std::string& value) {
    ctx.AutoSetting(key, value);
}

inline void BindSetting(const char* key, std::string& value) {
    if (ScriptContext* scriptCtx = ctxPtr()) BindSetting(*scriptCtx, key, value);
}

// Sheet-relative Sprite <-> setting string. Format: "sheetAssetPath|clipName|clipIndex".
// clipName is primary (reorder-stable); clipIndex is a fallback/cache.
inline std::string SerializeSprite(const Sprite& sprite) {
    return sprite.sheetAssetPath + "|" + sprite.clipName + "|" + std::to_string(sprite.clipIndex);
}

inline Sprite DeserializeSprite(const std::string& encoded) {
    Sprite sprite;
    const size_t firstBar = encoded.find('|');
    if (firstBar == std::string::npos) {
        // Back-compat: a bare integer is a self-sheet clip index (old Field::Clip
        // settings + the index-based inspector still decode correctly).
        if (!encoded.empty() && (std::isdigit(static_cast<unsigned char>(encoded[0])) || encoded[0] == '-')) {
            sprite.clipIndex = std::atoi(encoded.c_str());
        } else {
            sprite.clipName = encoded;
        }
        return sprite;
    }
    sprite.sheetAssetPath = encoded.substr(0, firstBar);
    const size_t secondBar = encoded.find('|', firstBar + 1);
    if (secondBar == std::string::npos) { sprite.clipName = encoded.substr(firstBar + 1); return sprite; }
    sprite.clipName = encoded.substr(firstBar + 1, secondBar - firstBar - 1);
    const std::string index = encoded.substr(secondBar + 1);
    sprite.clipIndex = index.empty() ? -1 : std::atoi(index.c_str());
    return sprite;
}

// Sprite isn't an AutoSetting primitive so this loads from the string setting. declared
// before BindArray so BindArray<Sprite,N> finds it via unqualified lookup.
inline void BindSetting(ScriptContext& ctx, const std::string& key, Sprite& value) {
    value = DeserializeSprite(ctx.GetSetting(key, SerializeSprite(value)));
}

inline void BindSetting(ScriptContext& ctx, const char* key, Sprite& value) {
    BindSetting(ctx, std::string(key ? key : ""), value);
}

namespace detail {
// The pre-V7 text-button picker. Still used for a ref that no longer resolves to an object
// (a deleted object, or a literal clip path some scripts store in these fields), so the raw
// value stays visible and is never silently cleared.
inline bool DrawObjectRefInputLegacy(ScriptContext& ctx, const char* label, std::string& objectRef) {
    bool changed = false;
    ModuGUI::PushID(label ? label : "ObjectRef");
    const char* popupId = "##SceneObjectPicker";
    ModuGUI::AlignTextToFramePadding();
    ModuGUI::TextUnformatted(label ? label : "Object");
    ModuGUI::SameLine();

    SceneObject* resolved = ctx.ResolveObjectRef(objectRef);
    std::string preview = "Empty";
    if (resolved) {
        preview = resolved->name;
    } else if (!objectRef.empty()) {
        preview = objectRef;
    }

    const float buttonSize = ModuGUI::GetFrameHeight();
    const float spacing = ModuGUI::GetStyle().ItemSpacing.x;
    const float fieldWidth = std::max(120.0f, ModuGUI::GetContentRegionAvail().x - buttonSize * 2.0f - spacing * 2.0f);
    if (ModuGUI::Button((preview + "##ObjectRefField").c_str(), ImVec2(fieldWidth, 0.0f))) {
        ModuGUI::OpenPopup(popupId);
    }
    if (ModuGUI::IsItemHovered()) {
        if (resolved) {
            ModuGUI::SetTooltip("%s (id=%d)\nDrag a scene object here, or click to choose from the scene.",
                                resolved->name.c_str(), resolved->id);
        } else {
            ModuGUI::SetTooltip("Drag a scene object here, or click to choose from the scene.");
        }
    }

    if (ModuGUI::BeginDragDropTarget()) {
        if (const ImGuiPayload* payload = ModuGUI::AcceptDragDropPayload("SCENE_OBJECT")) {
            if (payload->Data && payload->DataSize == static_cast<int>(sizeof(int))) {
                const int droppedId = *static_cast<const int*>(payload->Data);
                const std::string newRef = std::string("Object.ID-") + std::to_string(droppedId);
                if (objectRef != newRef) {
                    objectRef = newRef;
                    changed = true;
                }
            }
        }
        ModuGUI::EndDragDropTarget();
    }

    ModuGUI::SameLine();
    if (ModuGUI::Button("...", ImVec2(buttonSize, 0.0f))) {
        ModuGUI::OpenPopup(popupId);
    }
    if (ModuGUI::IsItemHovered()) {
        ModuGUI::SetTooltip("Choose scene object");
    }

    ModuGUI::SameLine();
    if (ModuGUI::Button("X", ImVec2(buttonSize, 0.0f))) {
        if (!objectRef.empty()) {
            objectRef.clear();
            changed = true;
        }
    }

    if (ModuGUI::BeginPopup(popupId)) {
        // single shared filter, only one ObjectRef popup is open at a time. keep this pointer-free:
        // the old version keyed a static map by &objectRef, which dangled when the owning
        // SceneObject died and SIGSEGV'd on the next inspector open.
        static std::string filter;
        char searchBuf[128] = {};
        std::snprintf(searchBuf, sizeof(searchBuf), "%s", filter.c_str());
        if (ModuGUI::InputTextWithHint("##Filter", "Filter scene objects", searchBuf, sizeof(searchBuf))) {
            filter = searchBuf;
        }

        if (ModuGUI::Selectable("None", objectRef.empty())) {
            objectRef.clear();
            changed = true;
            ModuGUI::CloseCurrentPopup();
        }

        auto lower = [](std::string value) {
            std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) {
                return static_cast<char>(std::tolower(c));
            });
            return value;
        };
        const std::string filterLower = lower(filter);

        ModuGUI::Separator();
        ModuGUI::BeginChild("##SceneObjectList", ImVec2(320.0f, 220.0f), false);
        const int count = ctx.GetSceneObjectCount();
        for (int i = 0; i < count; ++i) {
            const SceneObject* candidate = ctx.GetSceneObjectAt(i);
            if (!candidate) continue;

            const std::string rowText = candidate->name + " (id=" + std::to_string(candidate->id) + ")";
            if (!filterLower.empty() && lower(rowText).find(filterLower) == std::string::npos) {
                continue;
            }

            const bool selected = resolved && resolved->id == candidate->id;
            if (ModuGUI::Selectable((rowText + "##" + std::to_string(candidate->id)).c_str(), selected)) {
                objectRef = std::string("Object.ID-") + std::to_string(candidate->id);
                changed = true;
                ModuGUI::CloseCurrentPopup();
            }
        }
        ModuGUI::EndChild();
        ModuGUI::EndPopup();
    }

    ModuGUI::PopID();
    return changed;
}
} // namespace detail

// SceneOBJ reference field: the editor's icon slot (drag from the Hierarchy, click to pick,
// right-click to clear / select). `typeName` labels the slot ("SceneOBJ", "AudioSource");
// requiredComponent 1 only accepts objects with an Audio Source.
inline bool DrawObjectRefInput(ScriptContext& ctx, const char* label, std::string& objectRef,
                               const char* typeName, int requiredComponent = 0) {
    if (!objectRef.empty() && !ctx.ResolveObjectRef(objectRef) && !ctx.FindObjectByName(objectRef)) {
        return detail::DrawObjectRefInputLegacy(ctx, label, objectRef);
    }
    return ctx.DrawObjectReferenceField(label, objectRef, typeName, requiredComponent);
}

inline bool DrawObjectRefInput(ScriptContext& ctx, const char* label, std::string& objectRef) {
    return DrawObjectRefInput(ctx, label, objectRef, "SceneOBJ", 0);
}

// Asset path field with the same slot look (`public Scene level;`, `public ModuOBJ prefab;`).
// assetKind: 0 any, 1 audio clip, 2 scene, 3 ModuOBJ (scene object "Object.ID-N" or .moduobj path),
// 4 texture, 5 model.
inline bool DrawAssetRefInput(ScriptContext& ctx, const char* label, std::string& assetPath,
                              int assetKind, const char* typeName) {
    return ctx.DrawAssetReferenceField(label, assetPath, assetKind, typeName);
}

template <typename T>
inline std::string SerializeSubScript(const T& value) {
    return detail::SubScriptSerializer<T>::Serialize(value);
}

template <typename T>
inline T DeserializeSubScript(const std::string& encoded) {
    return detail::SubScriptSerializer<T>::Deserialize(encoded);
}

template <typename T>
inline std::string SerializeSubScriptArray(const std::vector<T>& values) {
    return detail::SubScriptSerializer<T>::SerializeArray(values);
}

template <typename T>
inline std::vector<T> DeserializeSubScriptArray(const std::string& encoded) {
    return detail::SubScriptSerializer<T>::DeserializeArray(encoded);
}

template <typename T>
inline bool EditSubScript(const char* label, T& value) {
    return detail::SubScriptSerializer<T>::Edit(label, value);
}

template <typename T>
inline bool EditSubScriptArray(const char* label, std::vector<T>& values) {
    return detail::SubScriptSerializer<T>::EditArray(label, values);
}

template <typename T, size_t N>
inline void BindArray(ScriptContext& ctx, const std::string& keyPrefix, std::array<T, N>& values) {
    for (size_t i = 0; i < N; ++i) {
        BindSetting(ctx, keyPrefix + std::to_string(i), values[i]);
    }
}

template <typename T, size_t N>
inline void BindArray(ScriptContext& ctx, const char* keyPrefix, std::array<T, N>& values) {
    BindArray(ctx, std::string(keyPrefix ? keyPrefix : ""), values);
}

template <typename T, size_t N>
inline void BindArray(const std::string& keyPrefix, std::array<T, N>& values) {
    if (ScriptContext* scriptCtx = ctxPtr()) {
        BindArray(*scriptCtx, keyPrefix, values);
    }
}

template <typename T, size_t N>
inline void BindArray(const char* keyPrefix, std::array<T, N>& values) {
    if (ScriptContext* scriptCtx = ctxPtr()) {
        BindArray(*scriptCtx, keyPrefix, values);
    }
}

template <typename T, size_t Rows, size_t Cols>
inline void BindArray2D(ScriptContext& ctx, const std::string& keyPrefix,
                        std::array<std::array<T, Cols>, Rows>& values) {
    for (size_t row = 0; row < Rows; ++row) {
        for (size_t col = 0; col < Cols; ++col) {
            BindSetting(ctx, keyPrefix + std::to_string(row) + "_" + std::to_string(col),
                        values[row][col]);
        }
    }
}

template <typename T, size_t Rows, size_t Cols>
inline void BindArray2D(ScriptContext& ctx, const char* keyPrefix,
                        std::array<std::array<T, Cols>, Rows>& values) {
    BindArray2D(ctx, std::string(keyPrefix ? keyPrefix : ""), values);
}

template <typename T, size_t Rows, size_t Cols>
inline void BindArray2D(const std::string& keyPrefix, std::array<std::array<T, Cols>, Rows>& values) {
    if (ScriptContext* scriptCtx = ctxPtr()) {
        BindArray2D(*scriptCtx, keyPrefix, values);
    }
}

template <typename T, size_t Rows, size_t Cols>
inline void BindArray2D(const char* keyPrefix, std::array<std::array<T, Cols>, Rows>& values) {
    if (ScriptContext* scriptCtx = ctxPtr()) {
        BindArray2D(*scriptCtx, keyPrefix, values);
    }
}

inline void SetFrameDeltaTime(float deltaTime) {
    detail::gFrameDeltaTime = deltaTime;
    detail::gFrameFps = deltaTime > 1e-6f ? (1.0f / deltaTime) : 0.0f;
}

inline void StartTimer(float& timerValue, float interval) {
    timerValue = 0.0f;
    detail::TimerState& state = detail::timerStore()[&timerValue];
    state.interval = std::max(0.0f, interval);
    state.elapsed = 0.0f;
    state.started = true;
}

inline bool TimerReady(float& timerValue) {
    detail::TimerState& state = detail::timerStore()[&timerValue];
    if (!state.started) {
        state.interval = std::max(0.0f, timerValue);
        state.elapsed = 0.0f;
        state.started = true;
    }

    if (state.interval <= 0.0f) {
        timerValue = 0.0f;
        return true;
    }

    state.elapsed = std::max(0.0f, state.elapsed + std::max(0.0f, detail::gFrameDeltaTime));
    if (state.elapsed + 1e-6f < state.interval) {
        timerValue = state.elapsed;
        return false;
    }

    const float cycleCount = std::floor(state.elapsed / state.interval);
    state.elapsed -= std::max(1.0f, cycleCount) * state.interval;
    if (state.elapsed < 1e-6f) {
        state.elapsed = 0.0f;
    }
    timerValue = state.elapsed;
    return true;
}

inline bool TimerReady(float& timerValue, float interval) {
    detail::TimerState& state = detail::timerStore()[&timerValue];
    state.interval = std::max(0.0f, interval);
    state.started = true;
    return TimerReady(timerValue);
}

struct UILabelProxy {
    ScriptContext* scriptCtx = nullptr;

    UILabelProxy& operator=(const std::string& label) {
        if (scriptCtx) {
            scriptCtx->SetUILabel(label);
        }
        return *this;
    }

    UILabelProxy& operator=(const char* label) {
        if (scriptCtx) {
            scriptCtx->SetUILabel(label ? label : "");
        }
        return *this;
    }

    operator std::string() const {
        if (!scriptCtx || !scriptCtx->object) {
            return {};
        }
        return scriptCtx->object->ui.label;
    }
};

// per-component proxies used by SceneObj, ObjectFacade (the `obj` MODU_SCRIPT injects) and
// any user SceneObj value. each resolves its SceneObject* from a stored pointer-to-pointer
// or, when that's null, the thread-local ScriptContext's active object, so `obj.Rigidbody3D`
// and `someObj.Rigidbody3D` behave identically.

namespace detail {
inline SceneObject* resolveAccessTarget(SceneObject* const* pp) {
    if (pp) return *pp;
    if (ScriptContext* c = ctxPtr()) return c->object;
    return nullptr;
}
inline bool isAccessTargetCurrentCtx(SceneObject* const* pp) {
    if (!pp) return true;
    if (ScriptContext* c = ctxPtr()) return *pp == c->object;
    return false;
}
} // namespace detail

namespace detail {
// Identity properties of an object handle. Each reads as a field (`other.Tag == "Player"`)
// and still takes the older call form (`other.Id()`). They all hold just the pointer the
// other proxies use, so one union slot carries the whole set.
struct ObjIdProperty {
    SceneObject* const* pp;
    int get() const { const SceneObject* t = resolveAccessTarget(pp); return t ? t->id : -1; }
    operator int() const { return get(); }
    int operator()() const { return get(); }
};
struct ObjEnabledProperty {
    SceneObject* const* pp;
    bool get() const { const SceneObject* t = resolveAccessTarget(pp); return t && t->enabled; }
    operator bool() const { return get(); }
    bool operator()() const { return get(); }
    ObjEnabledProperty& operator=(bool value) {
        SceneObject* t = resolveAccessTarget(pp);
        if (t && t->enabled != value) {
            t->enabled = value;
            if (ScriptContext* c = ctxPtr()) c->MarkDirty();
        }
        return *this;
    }
};
template <std::string SceneObject::*Member>
struct ObjTextProperty {
    SceneObject* const* pp;
    const std::string& get() const {
        static const std::string empty;
        const SceneObject* t = resolveAccessTarget(pp);
        return t ? t->*Member : empty;
    }
    operator const std::string&() const { return get(); }
    std::string operator()() const { return get(); }
    bool empty() const { return get().empty(); }
    size_t size() const { return get().size(); }
    size_t length() const { return get().size(); }
    const char* c_str() const { return get().c_str(); }
    template <typename... Args>
    size_t find(const Args&... args) const { return get().find(args...); }
    friend bool operator==(const ObjTextProperty& a, const std::string& b) { return a.get() == b; }
    friend bool operator!=(const ObjTextProperty& a, const std::string& b) { return a.get() != b; }
    friend bool operator==(const std::string& a, const ObjTextProperty& b) { return a == b.get(); }
    friend bool operator!=(const std::string& a, const ObjTextProperty& b) { return a != b.get(); }
    friend bool operator==(const ObjTextProperty& a, const char* b) { return a.get() == b; }
    friend bool operator!=(const ObjTextProperty& a, const char* b) { return a.get() != b; }
    friend bool operator==(const char* a, const ObjTextProperty& b) { return b.get() == a; }
    friend bool operator!=(const char* a, const ObjTextProperty& b) { return b.get() != a; }
    friend std::string operator+(const ObjTextProperty& a, const std::string& b) { return a.get() + b; }
    friend std::string operator+(const std::string& a, const ObjTextProperty& b) { return a + b.get(); }
    friend std::string operator+(const ObjTextProperty& a, const char* b) { return a.get() + b; }
    friend std::string operator+(const char* a, const ObjTextProperty& b) { return a + b.get(); }
};
// Any two text properties compare and join by value (`a.Tag == b.Tag`, `other.Name + other.Tag`).
template <std::string SceneObject::*A, std::string SceneObject::*B>
bool operator==(const ObjTextProperty<A>& a, const ObjTextProperty<B>& b) { return a.get() == b.get(); }
template <std::string SceneObject::*A, std::string SceneObject::*B>
bool operator!=(const ObjTextProperty<A>& a, const ObjTextProperty<B>& b) { return a.get() != b.get(); }
template <std::string SceneObject::*A, std::string SceneObject::*B>
std::string operator+(const ObjTextProperty<A>& a, const ObjTextProperty<B>& b) { return a.get() + b.get(); }
// `other.SurfaceTag` in a collision callback: asks the engine which material was touched.
struct SurfaceTagProperty {
    SceneObject* const* pp;
    std::string get() const {
        const SceneObject* t = resolveAccessTarget(pp);
        ScriptContext* c = ctxPtr();
        return t && c ? c->GetContactTag(t->id) : std::string();
    }
    operator std::string() const { return get(); }
    std::string operator()() const { return get(); }
    bool empty() const { return get().empty(); }
    friend bool operator==(const SurfaceTagProperty& a, const std::string& b) { return a.get() == b; }
    friend bool operator!=(const SurfaceTagProperty& a, const std::string& b) { return a.get() != b; }
    friend bool operator==(const std::string& a, const SurfaceTagProperty& b) { return a == b.get(); }
    friend bool operator!=(const std::string& a, const SurfaceTagProperty& b) { return a != b.get(); }
    friend bool operator==(const SurfaceTagProperty& a, const char* b) { return a.get() == b; }
    friend bool operator!=(const SurfaceTagProperty& a, const char* b) { return a.get() != b; }
    friend bool operator==(const char* a, const SurfaceTagProperty& b) { return b.get() == a; }
    friend bool operator!=(const char* a, const SurfaceTagProperty& b) { return b.get() != a; }
    friend std::string operator+(const SurfaceTagProperty& a, const std::string& b) { return a.get() + b; }
    friend std::string operator+(const std::string& a, const SurfaceTagProperty& b) { return a + b.get(); }
    friend std::string operator+(const SurfaceTagProperty& a, const char* b) { return a.get() + b; }
    friend std::string operator+(const char* a, const SurfaceTagProperty& b) { return a + b.get(); }
};
using ObjNameProperty = ObjTextProperty<&SceneObject::name>;
using ObjTagProperty = ObjTextProperty<&SceneObject::tag>;
} // namespace detail

// The owner's constructors initialize `Id`; the others share its storage.
#define MODUCPP_OBJECT_PROPERTIES() \
    union { \
        ::ModuCPP::detail::ObjIdProperty Id; \
        ::ModuCPP::detail::ObjNameProperty Name; \
        ::ModuCPP::detail::ObjTagProperty Tag; \
        ::ModuCPP::detail::ObjEnabledProperty Enabled; \
    };

struct Rigidbody3DAccess {
    SceneObject* const* pp = nullptr;

    struct Velocity {
        SceneObject* const* pp = nullptr;
        Vector3 get() const;
        void set(const Vector3& v) const;
        operator Vector3() const { return get(); }
        Velocity& operator=(const Vector3& v) { set(v); return *this; }
        Velocity& operator+=(const Vector3& v) { set(get() + v); return *this; }
        Velocity& operator-=(const Vector3& v) { set(get() - v); return *this; }
    };

    struct VelocityYProxy {
        SceneObject* const* pp = nullptr;
        float get() const;
        void set(float v) const;
        operator float() const { return get(); }
        VelocityYProxy& operator=(float v) { set(v); return *this; }
        VelocityYProxy& operator+=(float v) { set(get() + v); return *this; }
        VelocityYProxy& operator-=(float v) { set(get() - v); return *this; }
    };

    Velocity velocity{};
    VelocityYProxy VelocityY{};

    Rigidbody3DAccess() = default;
    explicit Rigidbody3DAccess(SceneObject* const* p) : pp(p), velocity{p}, VelocityY{p} {}
    Rigidbody3DAccess(const Rigidbody3DAccess& o) : pp(o.pp), velocity{o.pp}, VelocityY{o.pp} {}
    Rigidbody3DAccess& operator=(const Rigidbody3DAccess& o) {
        pp = o.pp; velocity.pp = o.pp; VelocityY.pp = o.pp; return *this;
    }

    SceneObject* target() const { return detail::resolveAccessTarget(pp); }
    int targetId() const { auto* t = target(); return t ? t->id : -1; }
    bool Exists() const;
    bool IsKinematic() const { auto* t = target(); return t && t->hasRigidbody && t->rigidbody.isKinematic; }
    bool IsEnabled() const { auto* t = target(); return t && t->hasRigidbody && t->rigidbody.enabled; }
    void Accelerate(const Vector3& direction, float targetSpeed,
                    float acceleration, float deceleration) const;
    void FlattenY() const;
    void AddVelocityY(float y) const;
    void AddForce(const Vector3& force) const;
    void AddImpulse(const Vector3& impulse) const;
};

namespace detail {
// One component of a Vector3 property proxy, so `obj.position.y` reads and writes like a
// field. Every access goes through the owning proxy's get()/set(), which keeps the
// physics/hierarchy sync those setters do.
template <typename Owner>
struct AxisProxy {
    SceneObject* const* pp = nullptr;
    int axis = 0;
    float get() const { return Owner(pp).get()[axis]; }
    void set(float v) const {
        Owner owner(pp);
        Vector3 value = owner.get();
        value[axis] = v;
        owner.set(value);
    }
    operator float() const { return get(); }
    AxisProxy& operator=(float v) { set(v); return *this; }
    AxisProxy& operator=(const AxisProxy& o) { set(o.get()); return *this; }
    AxisProxy& operator+=(float v) { set(get() + v); return *this; }
    AxisProxy& operator-=(float v) { set(get() - v); return *this; }
    AxisProxy& operator*=(float v) { set(get() * v); return *this; }
};

// Shared operators for the Vector3 property proxies (position/rotation). glm's operators
// are templates, so the proxies need their own to take part in `a.position + offset`.
template <typename Proxy>
struct Vec3ProxyOps {
    friend Vector3 operator+(const Proxy& a, const Vector3& b) { return a.get() + b; }
    friend Vector3 operator+(const Vector3& a, const Proxy& b) { return a + b.get(); }
    friend Vector3 operator-(const Proxy& a, const Vector3& b) { return a.get() - b; }
    friend Vector3 operator-(const Vector3& a, const Proxy& b) { return a - b.get(); }
    friend Vector3 operator*(const Proxy& a, float s) { return a.get() * s; }
    friend Vector3 operator*(float s, const Proxy& a) { return a.get() * s; }
    friend Vector3 operator/(const Proxy& a, float s) { return a.get() / s; }
    friend Vector3 operator-(const Proxy& a) { return -a.get(); }
};
} // namespace detail

struct TransformAccess {
    SceneObject* const* pp = nullptr;

    struct PositionProxy : detail::Vec3ProxyOps<PositionProxy> {
        SceneObject* const* pp = nullptr;
        detail::AxisProxy<PositionProxy> x{}, y{}, z{};
        PositionProxy(SceneObject* const* p = nullptr) : pp(p), x{p, 0}, y{p, 1}, z{p, 2} {}
        PositionProxy(const PositionProxy& o) : PositionProxy(o.pp) {}
        void rebind(SceneObject* const* p) { pp = p; x.pp = p; y.pp = p; z.pp = p; }
        Vector3 get() const;
        void set(const Vector3& v) const;
        operator Vector3() const { return get(); }
        PositionProxy& operator=(const PositionProxy& v) { set(v.get()); return *this; }
        PositionProxy& operator=(const Vector3& v) { set(v); return *this; }
        PositionProxy& operator+=(const Vector3& v) { set(get() + v); return *this; }
        PositionProxy& operator-=(const Vector3& v) { set(get() - v); return *this; }
    };

    struct RotationProxy : detail::Vec3ProxyOps<RotationProxy> {
        SceneObject* const* pp = nullptr;
        detail::AxisProxy<RotationProxy> x{}, y{}, z{};
        RotationProxy(SceneObject* const* p = nullptr) : pp(p), x{p, 0}, y{p, 1}, z{p, 2} {}
        RotationProxy(const RotationProxy& o) : RotationProxy(o.pp) {}
        void rebind(SceneObject* const* p) { pp = p; x.pp = p; y.pp = p; z.pp = p; }
        Vector3 get() const;
        void set(const Vector3& v) const;
        operator Vector3() const { return get(); }
        RotationProxy& operator=(const RotationProxy& v) { set(v.get()); return *this; }
        RotationProxy& operator=(const Vector3& v) { set(v); return *this; }
        RotationProxy& operator+=(const Vector3& v) { set(get() + v); return *this; }
        RotationProxy& operator-=(const Vector3& v) { set(get() - v); return *this; }
    };

    // `Position`/`Rotation` are the same storage as the lowercase names, not extra members.
    union { PositionProxy position; PositionProxy Position; };
    union { RotationProxy rotation; RotationProxy Rotation; };

    TransformAccess() : position{}, rotation{} {}
    explicit TransformAccess(SceneObject* const* p) : pp(p), position{p}, rotation{p} {}
    TransformAccess(const TransformAccess& o) : pp(o.pp), position{o.pp}, rotation{o.pp} {}
    TransformAccess& operator=(const TransformAccess& o) {
        pp = o.pp; position.rebind(o.pp); rotation.rebind(o.pp); return *this;
    }

    SceneObject* target() const { return detail::resolveAccessTarget(pp); }
    void Face(const Vector3& direction) const;
    void RotateToward(const Vector3& direction, float degreesPerSecond) const;
    Vector3 Forward() const;
    Vector3 Right() const;
};

struct PhysicsAccess {
    SceneObject* const* pp = nullptr;

    PhysicsAccess() = default;
    explicit PhysicsAccess(SceneObject* const* p) : pp(p) {}

    SceneObject* target() const { return detail::resolveAccessTarget(pp); }
    bool IsGrounded(float distance = 0.1f) const;
    // How many other physics actors this object is touching right now, straight
    // from the backend's live contact set. Unlike OnCollideEnter/Exit this can be
    // asked about *any* object, which is what lets one script reason about two
    // hands (or feet) at once instead of each of them tracking its own state.
    int ContactCount() const;
    bool IsTouching() const { return ContactCount() > 0; }
    // Contact with one named object. Modularity has no collision layers, so this
    // is how a script tells "my hand is on the ground" apart from "my hand is
    // resting against the player it is attached to".
    bool IsTouchingObject(int otherObjectId) const;
    bool Raycast(const Vector3& direction, float distance) const;
    bool RaycastHit(const Vector3& direction, float distance,
                    Vector3& outHitPos, Vector3& outHitNormal) const;
    // Tag of the surface a ray from this object hits first, "" when it hits nothing.
    std::string SurfaceTag(const Vector3& direction, float distance) const;
};

// Read/write proxy for the object's transform lock. It intentionally remains
// writable even while the object is locked so scripts can unlock it again.
// Examples: obj.Invariable = true;  target.Invariable = false;
struct InvariableAccess {
    SceneObject* const* pp = nullptr;

    InvariableAccess() = default;
    explicit InvariableAccess(SceneObject* const* p) : pp(p) {}

    SceneObject* target() const { return detail::resolveAccessTarget(pp); }
    bool get() const { auto* t = target(); return t && t->IsInvariable; }
    void set(bool value) const {
        SceneObject* t = target();
        if (!t || t->IsInvariable == value) return;
        t->IsInvariable = value;
        if (ScriptContext* c = ctxPtr()) c->MarkDirty();
    }
    operator bool() const { return get(); }
    InvariableAccess& operator=(bool value) { set(value); return *this; }
};

// Blend shapes of an object's Renderer by name: `face.BlendShapes["Blink"] = 100;`. Weights are
// percent, like the inspector sliders. An unknown name reads 0 and ignores writes.
struct BlendShapeAccess {
    SceneObject* const* pp = nullptr;
    SceneObject* target() const { return detail::resolveAccessTarget(pp); }

    struct Weight {
        SceneObject* object = nullptr;
        std::string name;
        float get() const { return object ? FindBlendShapeWeight(object->blendShapes, name) : 0.0f; }
        bool set(float value) const {
            ScriptContext* c = ctxPtr();
            return c && object && c->SetObjectBlendShapeWeight(object->id, name, value);
        }
        operator float() const { return get(); }
        const Weight& operator=(float value) const { set(value); return *this; }
        const Weight& operator=(const Weight& o) const { set(o.get()); return *this; }
        const Weight& operator+=(float value) const { set(get() + value); return *this; }
        const Weight& operator-=(float value) const { set(get() - value); return *this; }
        const Weight& operator*=(float value) const { set(get() * value); return *this; }
        const Weight& operator/=(float value) const { set(get() / value); return *this; }
        Weight(SceneObject* o, std::string n) : object(o), name(std::move(n)) {}
        Weight(const Weight&) = default;
    };

    Weight operator[](const std::string& name) const { return Weight(target(), name); }
    int Count() const {
        ScriptContext* c = ctxPtr();
        SceneObject* t = target();
        return c && t ? c->GetObjectBlendShapeCount(t->id) : 0;
    }
    std::string Name(int index) const {
        ScriptContext* c = ctxPtr();
        SceneObject* t = target();
        return c && t ? c->GetObjectBlendShapeName(t->id, index) : std::string();
    }
    float Get(const std::string& name) const { return (*this)[name].get(); }
    bool Set(const std::string& name, float weight) const { return (*this)[name].set(weight); }
};

struct ObjectFacade {
    ScriptContext* scriptCtx = nullptr;
    UILabelProxy UILabel{};
    UIProxy UI;
    Rigidbody3DAccess Rigidbody3D{};
    TransformAccess   Transform{};
    PhysicsAccess     Physics{};
    BlendShapeAccess  BlendShapes{};
    InvariableAccess  Invariable{};
    // V7 shorthands: `obj.position += v;`, `obj.rotation.y`, `obj.SetRotation(r)`.
    union { TransformAccess::PositionProxy position; TransformAccess::PositionProxy Position; };
    union { TransformAccess::RotationProxy rotation; TransformAccess::RotationProxy Rotation; };
    // Direct-read identity, matching SceneObj: `obj.Id` and `obj.Id()` both work.
    MODUCPP_OBJECT_PROPERTIES()

    explicit ObjectFacade(ScriptContext& ctx)
        : scriptCtx(&ctx), UILabel{ &ctx },
          UI(MakeUIProxy(ctx, detail::makeScriptInstanceKey(ctx, "ui"))),
          position{}, rotation{}, Id{nullptr} {}
    ObjectFacade(const ObjectFacade& o)
        : scriptCtx(o.scriptCtx), UILabel(o.UILabel), UI(o.UI), position{}, rotation{}, Id{nullptr} {}

    SceneObject* raw() const {
        return scriptCtx ? scriptCtx->object : nullptr;
    }

    explicit operator bool() const {
        return raw() != nullptr;
    }

    bool operator!() const {
        return raw() == nullptr;
    }

    operator SceneObject*() const {
        return raw();
    }

    SceneObject* operator->() const {
        return raw();
    }

    bool IsInvariable() const { return Invariable.get(); }
    void SetInvariable(bool value) { Invariable.set(value); }

    void SetPosition(const Vector3& v) const { position.set(v); }
    void SetRotation(const Vector3& v) const { rotation.set(v); }
    // Same behaviour as `each list.state(b)`: toggles the object and its colliders.
    void state(bool enabled) const;
};

inline ObjectFacade MakeObjectFacade(ScriptContext& ctx) {
    return ObjectFacade(ctx);
}

namespace Type {
#if __cplusplus >= 201703L
inline constexpr ConsoleMessageType Info = ConsoleMessageType::Info;
inline constexpr ConsoleMessageType Warning = ConsoleMessageType::Warning;
inline constexpr ConsoleMessageType Error = ConsoleMessageType::Error;
inline constexpr ConsoleMessageType Success = ConsoleMessageType::Success;
#else
static constexpr ConsoleMessageType Info = ConsoleMessageType::Info;
static constexpr ConsoleMessageType Warning = ConsoleMessageType::Warning;
static constexpr ConsoleMessageType Error = ConsoleMessageType::Error;
static constexpr ConsoleMessageType Success = ConsoleMessageType::Success;
#endif
} // namespace Type

inline void AddLog(const std::string& message, ConsoleMessageType type = ConsoleMessageType::Info) {
    if (ScriptContext* scriptCtx = ctxPtr()) {
        scriptCtx->AddConsoleMessage(message, type);
    }
}

inline void AddLog(const char* message, ConsoleMessageType type = ConsoleMessageType::Info) {
    AddLog(std::string(message ? message : ""), type);
}

namespace detail {
// Enables/disables an object together with its colliders, the behaviour `each list.state(b)`
// has always had. Shared by SceneObj::state, obj.state and the V7 `each` forms.
inline void setObjectActive(SceneObject* o, bool enabled) {
    if (!o) return;
    bool changed = false;
    if (o->enabled != enabled) { o->enabled = enabled; changed = true; }
    if (o->hasCollider && o->collider.enabled != enabled) { o->collider.enabled = enabled; changed = true; }
    if (o->hasCollider2D && o->collider2D.enabled != enabled) { o->collider2D.enabled = enabled; changed = true; }
    if (changed) {
        if (ScriptContext* c = ctxPtr()) c->MarkDirty();
    }
}

struct SavedMovement {
    bool hadController = false;
    float moveSpeed = 0.0f;
    float runSpeed = 0.0f;
};
inline std::unordered_map<int, SavedMovement>& lockedMovementStore() {
    static std::unordered_map<int, SavedMovement> store;
    return store;
}
} // namespace detail

// `target.Rigidbody.Speed = Locked;` / `= Unlocked;`
enum class MovementLock { Locked, Unlocked };
#if __cplusplus >= 201703L
inline constexpr MovementLock Locked = MovementLock::Locked;
inline constexpr MovementLock Unlocked = MovementLock::Unlocked;
#else
static constexpr MovementLock Locked = MovementLock::Locked;
static constexpr MovementLock Unlocked = MovementLock::Unlocked;
#endif

// Locking zeroes the object's Player Controller move/run speed and its horizontal rigidbody
// velocity; unlocking restores the speeds it had when it was locked. Locking twice keeps the
// first saved speeds, so Unlocked always returns to the pre-lock state.
struct MovementSpeedAccess {
    SceneObject* const* pp = nullptr;
    SceneObject* target() const { return detail::resolveAccessTarget(pp); }
    bool IsLocked() const {
        SceneObject* t = target();
        return t && detail::lockedMovementStore().count(t->id) > 0;
    }
    MovementSpeedAccess& operator=(MovementLock mode) {
        SceneObject* t = target();
        if (!t) return *this;
        auto& store = detail::lockedMovementStore();
        ScriptContext* c = ctxPtr();
        if (mode == MovementLock::Locked) {
            if (store.count(t->id) == 0) {
                detail::SavedMovement saved;
                saved.hadController = t->hasPlayerController;
                if (t->hasPlayerController) {
                    saved.moveSpeed = t->playerController.moveSpeed;
                    saved.runSpeed = t->playerController.runSpeed;
                    t->playerController.moveSpeed = 0.0f;
                    t->playerController.runSpeed = 0.0f;
                }
                store[t->id] = saved;
            }
            if (c && t->hasRigidbody) {
                Vector3 v(0.0f);
                if (c->GetObjectRigidbodyVelocity(t->id, v)) {
                    c->SetObjectRigidbodyVelocity(t->id, Vector3(0.0f, v.y, 0.0f));
                }
            }
        } else {
            auto it = store.find(t->id);
            if (it == store.end()) return *this;
            if (it->second.hadController && t->hasPlayerController) {
                t->playerController.moveSpeed = it->second.moveSpeed;
                t->playerController.runSpeed = it->second.runSpeed;
            }
            store.erase(it);
        }
        if (c) c->MarkDirty();
        return *this;
    }
};

// Rigidbody3D plus the V7 `Speed` lock.
struct RigidbodyAccess : Rigidbody3DAccess {
    MovementSpeedAccess Speed{};
    RigidbodyAccess() = default;
    explicit RigidbodyAccess(SceneObject* const* p) : Rigidbody3DAccess(p), Speed{p} {}
    RigidbodyAccess(const RigidbodyAccess& o) : Rigidbody3DAccess(o), Speed{o.pp} {}
    RigidbodyAccess& operator=(const RigidbodyAccess& o) {
        Rigidbody3DAccess::operator=(o);
        Speed.pp = o.pp;
        return *this;
    }
};

// Read-side access to an object's audio component (direct field reads). The
// action side (play/stop/loop changes) stays in the ObjectAudio:: helpers.
struct AudioAccess {
    SceneObject* const* pp = nullptr;
    SceneObject* target() const { return detail::resolveAccessTarget(pp); }
    bool Exists() const { auto* t = target(); return t && t->hasAudioSource; }
    bool Enabled() const { auto* t = target(); return t && t->hasAudioSource && t->audioSource.enabled; }
    bool Loop() const { auto* t = target(); return t && t->hasAudioSource && t->audioSource.loop; }
    std::string ClipPath() const { auto* t = target(); return (t && t->hasAudioSource) ? t->audioSource.clipPath : std::string(); }
};

// Thin pointer-handle around SceneObject. Implicit conversion to/from
// SceneObject* keeps it interchangeable with existing pointer-based code.
struct SceneObj {
    SceneObject* ptr = nullptr;

    Rigidbody3DAccess Rigidbody3D{&ptr};
    TransformAccess   Transform{&ptr};
    PhysicsAccess     Physics{&ptr};
    AudioAccess       Audio{&ptr};
    BlendShapeAccess  BlendShapes{&ptr};
    InvariableAccess  Invariable{&ptr};

    // Direct-read identity/state (C#-like, no ctx round-trip): Id, Name, Tag, Enabled.
    // `other.Tag` and `other.Tag()` are the same read.
    MODUCPP_OBJECT_PROPERTIES()
    bool HasRigidbody() const { return ptr && ptr->hasRigidbody; }
    bool HasAudio() const { return ptr && ptr->hasAudioSource; }
    bool IsInvariable() const { return Invariable.get(); }
    void SetInvariable(bool value) { Invariable.set(value); }
    // V7 members. position/rotation read and write like fields (`door.position.y += 1;`).
    union { TransformAccess::PositionProxy position; TransformAccess::PositionProxy Position; };
    union { TransformAccess::RotationProxy rotation; TransformAccess::RotationProxy Rotation; };
    RigidbodyAccess Rigidbody{&ptr};
    void SetPosition(const Vector3& v) const { position.set(v); }
    void SetRotation(const Vector3& v) const { rotation.set(v); }
    // Enables/disables the object and its colliders, exactly like `each list.state(b)`.
    void state(bool enabled) const { detail::setObjectActive(ptr, enabled); }
    // Audio source on this object (AudioSource fields are SceneObj handles too).
    bool Play() const { ScriptContext* c = ctxPtr(); return c && ptr && c->PlayObjectAudio(ptr->id); }
    bool Stop() const { ScriptContext* c = ctxPtr(); return c && ptr && c->StopObjectAudio(ptr->id); }
    // Plays a clip once through this object's Audio Source, over whatever it is playing.
    bool PlayOneShot(const std::string& clip, float volumeScale = 1.0f) const {
        ScriptContext* c = ctxPtr();
        return c && ptr && c->PlayObjectAudioOneShot(ptr->id, clip, std::max(0.0f, volumeScale));
    }

    // Enable/disable this object, mirroring the list `each X.state(b)` form.
    void State(bool enabled) const {
        if (ptr && ptr->enabled != enabled) {
            ptr->enabled = enabled;
            if (ScriptContext* c = ctxPtr()) c->MarkDirty();
        }
    }

    SceneObj(SceneObject* p) noexcept : ptr(p), Id{&ptr}, position{&ptr}, rotation{&ptr} {}
    SceneObj() : SceneObj(static_cast<SceneObject*>(nullptr)) {}
    SceneObj(std::nullptr_t) : SceneObj() {}

    // Every accessor points at this handle's own `ptr`, so a copy only takes the pointer.
    SceneObj(const SceneObj& o) : SceneObj(o.ptr) {}
    SceneObj& operator=(const SceneObj& o) {
        ptr = o.ptr;
        return *this;
    }
    SceneObj(SceneObj&& o) noexcept : SceneObj(o.ptr) {}
    SceneObj& operator=(SceneObj&& o) noexcept {
        ptr = o.ptr;
        return *this;
    }
    SceneObj& operator=(SceneObject* p) { ptr = p; return *this; }
    SceneObj& operator=(std::nullptr_t) { ptr = nullptr; return *this; }

    explicit operator bool() const { return ptr != nullptr; }
    bool operator!() const { return ptr == nullptr; }

    SceneObject* operator->() const { return ptr; }
    SceneObject& operator*() const { return *ptr; }
    operator SceneObject*() const { return ptr; }

    friend bool operator==(const SceneObj& a, const SceneObj& b) { return a.ptr == b.ptr; }
    friend bool operator!=(const SceneObj& a, const SceneObj& b) { return a.ptr != b.ptr; }
    friend bool operator==(const SceneObj& a, std::nullptr_t) { return a.ptr == nullptr; }
    friend bool operator!=(const SceneObj& a, std::nullptr_t) { return a.ptr != nullptr; }
    friend bool operator==(const SceneObj& a, const SceneObject* b) { return a.ptr == b; }
    friend bool operator!=(const SceneObj& a, const SceneObject* b) { return a.ptr != b; }
    friend bool operator==(const SceneObject* a, const SceneObj& b) { return a == b.ptr; }
    friend bool operator!=(const SceneObject* a, const SceneObj& b) { return a != b.ptr; }
};

// `public AudioSource sound;`: a handle to an object whose Audio Source plays the sound.
using AudioSource = SceneObj;

// The other object in a collision callback (`OnCollisionEnter(Col other)`). A validated handle:
// `other == null`, `other.Tag`, `other.Id`; `(*other).tag` and `SceneObject*` uses still work.
// `other.Tag` is the whole object's tag. `other.SurfaceTag` is the tag of the material this
// object touched ("Glass" on the windows of a "Concrete" wall), or `other.Tag` when that
// material has no tag of its own.
struct Col : SceneObj {
    detail::SurfaceTagProperty SurfaceTag;

    Col(SceneObject* p) noexcept : SceneObj(p), SurfaceTag{&ptr} {}
    Col() : Col(static_cast<SceneObject*>(nullptr)) {}
    Col(std::nullptr_t) : Col() {}
    Col(const SceneObj& o) : Col(o.ptr) {}
    Col(const Col& o) : Col(o.ptr) {}
    Col& operator=(const Col& o) { ptr = o.ptr; return *this; }
    Col& operator=(const SceneObj& o) { ptr = o.ptr; return *this; }
    Col& operator=(SceneObject* p) { ptr = p; return *this; }
    Col& operator=(std::nullptr_t) { ptr = nullptr; return *this; }
};

// Access proxy implementations

inline Vector3 Rigidbody3DAccess::Velocity::get() const {
    ScriptContext* c = ctxPtr();
    if (!c) return Vector3(0.0f);
    SceneObject* t = detail::resolveAccessTarget(pp);
    if (!t) return Vector3(0.0f);
    Vector3 v(0.0f);
    if (detail::isAccessTargetCurrentCtx(pp)) {
        c->GetRigidbodyVelocity(v);
    } else {
        c->GetObjectRigidbodyVelocity(t->id, v);
    }
    return v;
}

inline void Rigidbody3DAccess::Velocity::set(const Vector3& v) const {
    ScriptContext* c = ctxPtr();
    if (!c) return;
    SceneObject* t = detail::resolveAccessTarget(pp);
    if (!t) return;
    if (detail::isAccessTargetCurrentCtx(pp)) {
        c->SetRigidbodyVelocity(v);
    } else {
        c->SetObjectRigidbodyVelocity(t->id, v);
    }
}

inline float Rigidbody3DAccess::VelocityYProxy::get() const {
    return Rigidbody3DAccess::Velocity{pp}.get().y;
}

inline void Rigidbody3DAccess::VelocityYProxy::set(float y) const {
    Rigidbody3DAccess::Velocity p{pp};
    Vector3 v = p.get();
    v.y = y;
    p.set(v);
}

inline bool Rigidbody3DAccess::Exists() const {
    ScriptContext* c = ctxPtr();
    if (!c) return false;
    SceneObject* t = target();
    if (!t) return false;
    if (detail::isAccessTargetCurrentCtx(pp)) return c->HasRigidbody();
    return t->hasRigidbody;
}

inline void Rigidbody3DAccess::AddVelocityY(float y) const {
    Velocity p{pp};
    Vector3 v = p.get();
    v.y += y;
    p.set(v);
}

inline void Rigidbody3DAccess::FlattenY() const {
    Velocity p{pp};
    Vector3 v = p.get();
    v.y = 0.0f;
    p.set(v);
}

inline void Rigidbody3DAccess::Accelerate(const Vector3& direction, float targetSpeed,
                                          float acceleration, float deceleration) const {
    ScriptContext* c = ctxPtr();
    if (!c) return;
    const float dt = detail::gFrameDeltaTime;
    if (dt <= 0.0f) return;

    Velocity proxy{pp};
    Vector3 current = proxy.get();
    Vector3 planar(current.x, 0.0f, current.z);
    Vector3 dirPlanar(direction.x, 0.0f, direction.z);
    const float dirLen = glm::length(dirPlanar);
    if (dirLen > 1e-4f) dirPlanar /= dirLen; else dirPlanar = Vector3(0.0f);

    Vector3 targetVel = dirPlanar * targetSpeed;
    const float planarMag = glm::length(planar);
    const float targetMag = glm::length(targetVel);
    const float rate = (targetMag >= planarMag - 1e-4f) ? acceleration : deceleration;
    const float maxStep = std::max(0.0f, rate * dt);

    Vector3 delta = targetVel - planar;
    const float deltaLen = glm::length(delta);
    Vector3 newPlanar = (deltaLen <= maxStep || deltaLen <= 1e-6f)
        ? targetVel
        : planar + (delta / deltaLen) * maxStep;

    proxy.set(Vector3(newPlanar.x, current.y, newPlanar.z));
}

inline void Rigidbody3DAccess::AddForce(const Vector3& force) const {
    ScriptContext* c = ctxPtr();
    if (!c) return;
    SceneObject* t = target();
    if (!t) return;
    if (detail::isAccessTargetCurrentCtx(pp)) {
        c->AddRigidbodyForce(force);
    } else {
        c->AddObjectRigidbodyImpulse(t->id, force * detail::gFrameDeltaTime);
    }
}

inline void Rigidbody3DAccess::AddImpulse(const Vector3& impulse) const {
    ScriptContext* c = ctxPtr();
    if (!c) return;
    SceneObject* t = target();
    if (!t) return;
    if (detail::isAccessTargetCurrentCtx(pp)) {
        c->AddRigidbodyImpulse(impulse);
    } else {
        c->AddObjectRigidbodyImpulse(t->id, impulse);
    }
}

inline Vector3 TransformAccess::PositionProxy::get() const {
    SceneObject* t = detail::resolveAccessTarget(pp);
    return t ? t->position : Vector3(0.0f);
}

inline void TransformAccess::PositionProxy::set(const Vector3& v) const {
    ScriptContext* c = ctxPtr();
    if (!c) return;
    SceneObject* t = detail::resolveAccessTarget(pp);
    if (!t || t->IsInvariable) return;
    if (detail::isAccessTargetCurrentCtx(pp)) {
        c->SetPosition(v);
    } else {
        t->position = v;
        // future me: writing the WORLD position alone isn't enough. the engine's
        // hierarchy pass rebuilds obj.position from obj.localPosition (+ parent) every
        // frame, so a raw world write gets reverted before it ever renders (the exact
        // "referenced object won't move/rotate, but audio-by-id works" bug). back-sync
        // local from the world we just set so the pass keeps it.
        c->SyncObjectLocalTransform(t->id);
        c->TeleportObjectRigidbody(t->id, v, t->rotation);
    }
}

inline Vector3 TransformAccess::RotationProxy::get() const {
    SceneObject* t = detail::resolveAccessTarget(pp);
    return t ? t->rotation : Vector3(0.0f);
}

inline void TransformAccess::RotationProxy::set(const Vector3& v) const {
    ScriptContext* c = ctxPtr();
    if (!c) return;
    SceneObject* t = detail::resolveAccessTarget(pp);
    if (!t || t->IsInvariable) return;
    if (detail::isAccessTargetCurrentCtx(pp)) {
        c->SetRotation(v);
    } else {
        t->rotation = v;
        // see the note in PositionProxy::set - sync local from the world rotation we
        // just wrote or the hierarchy pass reverts it next frame.
        c->SyncObjectLocalTransform(t->id);
        c->TeleportObjectRigidbody(t->id, t->position, v);
    }
}

inline void TransformAccess::Face(const Vector3& direction) const {
    SceneObject* t = target();
    if (!t) return;
    Vector3 planar(direction.x, 0.0f, direction.z);
    if (glm::length(planar) < 1e-4f) return;
    const float yawRadians = std::atan2(planar.x, -planar.z);
    Vector3 rot = t->rotation;
    rot.y = glm::degrees(yawRadians);
    rotation.set(rot);
}

inline void TransformAccess::RotateToward(const Vector3& direction, float degreesPerSecond) const {
    SceneObject* t = target();
    if (!t) return;
    Vector3 planar(direction.x, 0.0f, direction.z);
    if (glm::length(planar) < 1e-4f) return;
    const float targetYaw = glm::degrees(std::atan2(planar.x, -planar.z));
    float currentYaw = t->rotation.y;
    float delta = targetYaw - currentYaw;
    while (delta > 180.0f) delta -= 360.0f;
    while (delta < -180.0f) delta += 360.0f;
    const float maxStep = degreesPerSecond * detail::gFrameDeltaTime;
    if (std::abs(delta) > maxStep) delta = (delta > 0.0f) ? maxStep : -maxStep;
    Vector3 rot = t->rotation;
    rot.y = currentYaw + delta;
    rotation.set(rot);
}

inline Vector3 TransformAccess::Forward() const {
    SceneObject* t = target();
    if (!t) return Vector3(0.0f, 0.0f, -1.0f);
    const glm::quat q = glm::quat(glm::radians(t->rotation));
    return glm::normalize(q * Vector3(0.0f, 0.0f, -1.0f));
}

inline Vector3 TransformAccess::Right() const {
    SceneObject* t = target();
    if (!t) return Vector3(1.0f, 0.0f, 0.0f);
    const glm::quat q = glm::quat(glm::radians(t->rotation));
    return glm::normalize(q * Vector3(1.0f, 0.0f, 0.0f));
}

inline bool PhysicsAccess::IsGrounded(float distance) const {
    ScriptContext* c = ctxPtr();
    if (!c) return false;
    SceneObject* t = target();
    if (!t) return false;
    const Vector3 origin = t->position;
    const Vector3 down(0.0f, -1.0f, 0.0f);
    const float probe = std::max(0.0f, distance) + 0.0001f;
    float hitDist = 0.0f;
    if (!c->RaycastClosest(origin, down, probe, nullptr, nullptr, &hitDist)) return false;
    return hitDist <= distance + 1e-4f;
}

inline bool PhysicsAccess::Raycast(const Vector3& direction, float distance) const {
    ScriptContext* c = ctxPtr();
    if (!c) return false;
    SceneObject* t = target();
    if (!t) return false;
    return c->RaycastClosest(t->position, direction, distance, nullptr, nullptr, nullptr);
}

inline bool PhysicsAccess::RaycastHit(const Vector3& direction, float distance,
                                      Vector3& outHitPos, Vector3& outHitNormal) const {
    ScriptContext* c = ctxPtr();
    if (!c) return false;
    SceneObject* t = target();
    if (!t) return false;
    return c->RaycastClosest(t->position, direction, distance, &outHitPos, &outHitNormal, nullptr);
}

inline std::string PhysicsAccess::SurfaceTag(const Vector3& direction, float distance) const {
    ScriptContext* c = ctxPtr();
    SceneObject* t = c ? target() : nullptr;
    if (!t) return std::string();
    Vector3 hit(0.0f);
    int hitId = -1;
    if (!c->RaycastClosestIgnoring(t->position, direction, distance, t->id, &hit, nullptr, nullptr, &hitId)) {
        return std::string();
    }
    return c->GetSurfaceTag(hitId, hit);
}

inline int PhysicsAccess::ContactCount() const {
    ScriptContext* c = ctxPtr();
    if (!c) return 0;
    SceneObject* t = detail::resolveAccessTarget(pp);
    if (!t) return 0;
    return c->GetObjectContactCount(t->id);
}

inline bool PhysicsAccess::IsTouchingObject(int otherObjectId) const {
    ScriptContext* c = ctxPtr();
    if (!c) return false;
    SceneObject* t = detail::resolveAccessTarget(pp);
    if (!t) return false;
    return c->AreObjectsTouching(t->id, otherObjectId);
}

inline void ObjectFacade::state(bool enabled) const { detail::setObjectActive(raw(), enabled); }

inline SceneObj CurrentObject() {
    ScriptContext* c = ctxPtr();
    return SceneObj{ c ? c->object : nullptr };
}

inline SceneObj ResolveObject(const std::string& ref) {
    ScriptContext* c = ctxPtr();
    return SceneObj{ c ? c->ResolveObjectRef(ref) : nullptr };
}

inline SceneObj ObjectById(int id) {
    ScriptContext* c = ctxPtr();
    return SceneObj{ c && id >= 0 ? c->FindObjectById(id) : nullptr };
}

// Resolve by plain scene-object name, or by an "Object.ID-N" / "Object.Name" ref.
// ResolveObject() alone does not handle a bare name - that fallback lives in
// SmartResolveRef - which matters for anything spawned: ModuObj::Instantiate remaps
// ids but not [ObjectRef] strings, so a prefab that needs to find something in the
// scene around it has to go by name.
inline SceneObj FindObject(const std::string& nameOrRef) {
    return SceneObj{ SmartResolveRef(nameOrRef) };
}

// First descendant of parentObjectId named `name`, as a SceneObj, or an empty one.
// This is how a spawned prefab finds its own parts: ModuObj::Instantiate remaps ids
// but not [ObjectRef] strings, so refs baked into a packaged object point at whatever
// happens to hold that id in the scene it landed in.
inline SceneObj FindChild(int parentObjectId, const std::string& name) {
    ScriptContext* c = ctxPtr();
    if (!c) return SceneObj{};
    return ObjectById(c->FindChildByName(parentObjectId, name));
}

inline bool HasUI(const SceneObject* obj) {
    return obj && ::HasUIComponent(*obj);
}

inline bool HasUI(const SceneObject& obj) {
    return ::HasUIComponent(obj);
}

inline void SetActive(SceneObject* obj, bool active) {
    if (!obj) return;
    if (obj->enabled == active) return;
    obj->enabled = active;
    if (ScriptContext* c = ctxPtr()) c->MarkDirty();
}

inline void SetActive(SceneObject& obj, bool active) {
    SetActive(&obj, active);
}

inline bool PlaySound(const std::string& objectRef, float volumeScale = 1.0f) {
    ScriptContext* c = ctxPtr();
    if (!c) return false;
    SceneObject* source = c->ResolveObjectRef(objectRef);
    if (!source || !source->hasAudioSource || source->audioSource.clipPath.empty()) return false;
    return c->PlayObjectAudioOneShot(source->id, source->audioSource.clipPath, volumeScale);
}

inline void MarkDirty() {
    if (ScriptContext* c = ctxPtr()) c->MarkDirty();
}

inline float DeltaTime() {
    return detail::gFrameDeltaTime;
}

inline bool PlaySoundClip(const std::string& clipPath, float volumeScale = 1.0f) {
    ScriptContext* c = ctxPtr();
    if (!c) return false;
    return c->PlayAudioOneShot(clipPath, volumeScale);
}

inline std::string GetSetting(const std::string& key, const std::string& fallback = "") {
    ScriptContext* c = ctxPtr();
    return c ? c->GetSetting(key, fallback) : fallback;
}

inline void SetSetting(const std::string& key, const std::string& value) {
    ScriptContext* c = ctxPtr();
    if (!c) return;
    // ctx.SetSetting always MarkDirty()s; skip the call entirely when the stored value already matches.
    static const std::string kSentinel("\x01__modu_unset__");
    if (c->GetSetting(key, kSentinel) == value) return;
    c->SetSetting(key, value);
}

inline bool GetSettingBool(const std::string& key, bool fallback = false) {
    ScriptContext* c = ctxPtr();
    return c ? c->GetSettingBool(key, fallback) : fallback;
}

inline void SetSettingBool(const std::string& key, bool value) {
    ScriptContext* c = ctxPtr();
    if (!c) return;
    // GetSettingBool falls back when the key is absent, so we must distinguish "absent" from "value matches fallback".
    static const std::string kSentinel("\x01__modu_unset__");
    const std::string raw = c->GetSetting(key, kSentinel);
    const std::string desired = value ? std::string("1") : std::string("0");
    if (raw == desired) return;
    c->SetSettingBool(key, value);
}

inline float GetSettingFloat(const std::string& key, float fallback = 0.0f) {
    ScriptContext* c = ctxPtr();
    return c ? c->GetSettingFloat(key, fallback) : fallback;
}

inline void SetSettingFloat(const std::string& key, float value) {
    ScriptContext* c = ctxPtr();
    if (!c) return;
    static const std::string kSentinel("\x01__modu_unset__");
    const std::string raw = c->GetSetting(key, kSentinel);
    if (raw != kSentinel) {
        try { if (std::stof(raw) == value) return; } catch (...) {}
    }
    c->SetSettingFloat(key, value);
}

inline Vector3 GetSettingVec3(const std::string& key, const Vector3& fallback = Vector3(0.0f)) {
    ScriptContext* c = ctxPtr();
    return c ? c->GetSettingVec3(key, fallback) : fallback;
}

inline void SetSettingVec3(const std::string& key, const Vector3& value) {
    ScriptContext* c = ctxPtr();
    if (!c) return;
    static const std::string kSentinel("\x01__modu_unset__");
    const std::string raw = c->GetSetting(key, kSentinel);
    if (raw != kSentinel) {
        // Re-parse and compare component-wise to avoid float-stringification round-trips.
        Vector3 current = c->GetSettingVec3(key, value);
        if (current == value) return;
    }
    c->SetSettingVec3(key, value);
}

// Cross-script setting writer that auto-dirties on real change.
// Wraps the legacy SetScriptSetting (which only reports change without dirtying).
inline bool WriteScriptSetting(ScriptComponent* script, const std::string& key, const std::string& value) {
    if (!script) return false;
    for (ScriptSetting& setting : script->settings) {
        if (setting.key == key) {
            if (setting.value == value) return false;
            setting.value = value;
            if (ScriptContext* c = ctxPtr()) c->MarkDirty();
            return true;
        }
    }
    script->settings.push_back(ScriptSetting{key, value});
    if (ScriptContext* c = ctxPtr()) c->MarkDirty();
    return true;
}

inline void SaveAutoSettings() {
    if (ScriptContext* c = ctxPtr()) c->SaveAutoSettings();
}

inline void SetPosition(const Vector3& pos) {
    ScriptContext* c = ctxPtr();
    if (!c) return;
    if (c->object && c->object->position == pos) return;
    c->SetPosition(pos);
}

inline void SetRotation(const Vector3& rot) {
    ScriptContext* c = ctxPtr();
    if (!c) return;
    if (c->object && c->object->rotation == rot) return;
    c->SetRotation(rot);
}

inline void SetScale(const Vector3& scl) {
    ScriptContext* c = ctxPtr();
    if (!c) return;
    if (c->object && c->object->scale == scl) return;
    c->SetScale(scl);
}

inline void SetFPSCap(bool enabled, float cap = 120.0f) {
    if (ScriptContext* c = ctxPtr()) c->SetFPSCap(enabled, cap);
}

inline bool EnsureCapsuleCollider(float height, float radius) {
    ScriptContext* c = ctxPtr();
    return c ? c->EnsureCapsuleCollider(height, radius) : false;
}

inline bool EnsureRigidbody(bool useGravity = true, bool kinematic = false) {
    ScriptContext* c = ctxPtr();
    return c ? c->EnsureRigidbody(useGravity, kinematic) : false;
}

namespace UI {
inline bool Button(const char* label) { return ::ModuGUI::Button(label ? label : ""); }
inline bool Checkbox(const char* label, bool* value) { return ::ModuGUI::Checkbox(label ? label : "", value); }
inline bool DragFloat(const char* label, float* v, float speed = 1.0f, float vMin = 0.0f, float vMax = 0.0f, const char* fmt = "%.3f") {
    return ::ModuGUI::DragFloat(label ? label : "", v, speed, vMin, vMax, fmt);
}
inline bool DragFloat2(const char* label, float v[2], float speed = 1.0f, float vMin = 0.0f, float vMax = 0.0f, const char* fmt = "%.3f") {
    return ::ModuGUI::DragFloat2(label ? label : "", v, speed, vMin, vMax, fmt);
}
inline bool DragFloat3(const char* label, float v[3], float speed = 1.0f, float vMin = 0.0f, float vMax = 0.0f, const char* fmt = "%.3f") {
    return ::ModuGUI::DragFloat3(label ? label : "", v, speed, vMin, vMax, fmt);
}
inline bool SliderFloat(const char* label, float* v, float vMin, float vMax, const char* fmt = "%.3f") {
    return ::ModuGUI::SliderFloat(label ? label : "", v, vMin, vMax, fmt);
}
} // namespace UI

} // namespace ModuCPP

#include "ModuCPPV7ScriptApi.h"

#define MODUCPP_JOIN_IMPL(a, b) a##b
#define MODUCPP_JOIN(a, b) MODUCPP_JOIN_IMPL(a, b)
#define MODU_SCRIPT(ctx) \
    ::ModuCPP::Scope MODUCPP_JOIN(_modu_scope_, __LINE__){(ctx)}; \
    auto obj = ::ModuCPP::MakeObjectFacade((ctx))
