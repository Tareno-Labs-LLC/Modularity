#pragma once

// ModuCPP V7 language runtime. Included by ModuCPPScriptApi.h (so `add ModuCPP;` is enough);
// everything here backs syntax the transpiler lowers:
//   Timer fields ............ Timer (ticked by the generated TickUpdate before user code)
//   typed SceneObj fields ... ObjRef (a SceneObj handle bound to the field's stored ref string)
//   each forms .............. EachItems(...)
//   ctx.PhysicsPose() etc ... CtxExt::*
//   SCL helpers ............. RollingAverage, ContactSet, MotionHistory, Math.* additions
// Header-only: nothing here changes the engine <-> script ABI.

#include <cmath>
#include <string>
#include <vector>
#include <array>
#include <filesystem>
#if !defined(_WIN32)
#include <dlfcn.h>
#endif

// `#if MODU_EDITOR` in scripts: true in editor builds, false in the standalone player.
#ifndef MODU_EDITOR
#if defined(MODULARITY_RUNTIME_ONLY) && MODULARITY_RUNTIME_ONLY
#define MODU_EDITOR 0
#else
#define MODU_EDITOR 1
#endif
#endif

namespace ModuCPP {

// ---------------------------------------------------------------------------------------
// Math additions
// ---------------------------------------------------------------------------------------
namespace Math {
// Non-template overloads so mixed literals work: Math.Max(0, someFloat).
inline float Max(float a, float b) { return std::max(a, b); }
inline float Min(float a, float b) { return std::min(a, b); }
inline float Clamp(float value, float minValue, float maxValue) { return std::clamp(value, minValue, maxValue); }

// Rotates a direction about +Y by `degrees`, the same convention as the transform's
// rotation.y (glm::rotate about (0,1,0)).
inline Vector3 RotateY(const Vector3& v, float degrees) {
    const glm::mat4 yaw = glm::rotate(glm::mat4(1.0f), glm::radians(degrees), Vector3(0.0f, 1.0f, 0.0f));
    return Vector3(yaw * glm::vec4(v, 0.0f));
}

// Frame-rate independent approach: current + (target - current) * (1 - e^(-rate*dt)).
inline float ExpApproach(float current, float target, float rate, float dt) {
    return current + (target - current) * (1.0f - std::exp(-rate * dt));
}
inline Vector3 ExpApproach(const Vector3& current, const Vector3& target, float rate, float dt) {
    return current + (target - current) * (1.0f - std::exp(-rate * dt));
}

inline Vector3 ClampMagnitude(const Vector3& v, float maxLength) {
    const float length = glm::length(v);
    if (length > maxLength && length > 0.0f) return v * (maxLength / length);
    return v;
}

inline Vector3 ProjectOnPlane(const Vector3& v, const Vector3& normal) {
    return v - normal * glm::dot(v, normal);
}

// Drops only the part of `v` pointing into the surface (against `normal`).
inline Vector3 RemoveInwardComponent(const Vector3& v, const Vector3& normal) {
    return v - normal * std::min(0.0f, glm::dot(v, normal));
}

// Damps the tangent (sliding) part of `velocity` by `retained`; an outward component is
// kept as-is, an inward one is damped too.
inline Vector3 DampAlongSurface(const Vector3& velocity, const Vector3& normal, float retained) {
    const float outwardSpeed = glm::dot(velocity, normal);
    const Vector3 slide = velocity - normal * outwardSpeed;
    const float keptOutward = (outwardSpeed > 0.0f) ? outwardSpeed : outwardSpeed * retained;
    return slide * retained + normal * keptOutward;
}

// Makes sure `velocity` moves at least |requested| * scale along requested's direction,
// adding only the missing speed (never slows it down).
inline Vector3 EnsureDirectionalSpeed(const Vector3& velocity, const Vector3& requested, float scale = 1.0f) {
    const float requestedSpeed = glm::length(requested);
    if (requestedSpeed <= 0.001f) return velocity;
    const Vector3 direction = requested / requestedSpeed;
    const float wanted = requestedSpeed * scale;
    const float along = glm::dot(velocity, direction);
    if (wanted > along) return velocity + direction * (wanted - along);
    return velocity;
}

// Stable implicit PD spring (frequency in Hz-ish units, damping ratio-like). Returns the
// new velocity: current + acceleration * step * clamp(authority, 0, 1).
inline Vector3 SpringVelocity(const Vector3& toTarget, const Vector3& currentVelocity, const Vector3& referenceVelocity,
                              float frequency, float damping, float step, float authority = 1.0f) {
    const float kp = (6.0f * frequency) * (6.0f * frequency) * 0.25f;
    const float kd = 4.5f * frequency * damping;
    const float g = 1.0f / (1.0f + kd * step + kp * step * step);
    const float ksg = kp * g;
    const float kdg = (kd + kp * step) * g;
    const Vector3 acceleration = toTarget * ksg + (referenceVelocity - currentVelocity) * kdg;
    return currentVelocity + acceleration * step * std::clamp(authority, 0.0f, 1.0f);
}

// Euler degrees (X then Y then Z, as qx*qy*qz) to quaternion.
inline glm::quat EulerToQuaternion(const Vector3& degrees) {
    const Vector3 radians = glm::radians(degrees);
    const glm::quat qx = glm::angleAxis(radians.x, Vector3(1.0f, 0.0f, 0.0f));
    const glm::quat qy = glm::angleAxis(radians.y, Vector3(0.0f, 1.0f, 0.0f));
    const glm::quat qz = glm::angleAxis(radians.z, Vector3(0.0f, 0.0f, 1.0f));
    return qx * qy * qz;
}

// Angular version of SpringVelocity, shortest arc. Rotations are Euler degrees.
inline Vector3 AngularSpringVelocity(const Vector3& targetEuler, const Vector3& currentEuler,
                                     const Vector3& angularVelocity, float frequency, float damping, float step) {
    const float kp = (6.0f * frequency) * (6.0f * frequency) * 0.25f;
    const float kd = 4.5f * frequency * damping;
    const float g = 1.0f / (1.0f + kd * step + kp * step * step);
    const float ksg = kp * g;
    const float kdg = (kd + kp * step) * g;
    glm::quat delta = EulerToQuaternion(targetEuler) * glm::inverse(EulerToQuaternion(currentEuler));
    if (delta.w < 0.0f) delta = glm::quat(-delta.w, -delta.x, -delta.y, -delta.z);
    const float w = std::clamp(delta.w, -1.0f, 1.0f);
    const float angle = 2.0f * std::acos(w);
    const float sinHalf = std::sqrt(std::max(0.0f, 1.0f - w * w));
    Vector3 torque = -angularVelocity * kdg;
    if (sinHalf > 0.0001f) {
        const Vector3 axis = Vector3(delta.x, delta.y, delta.z) / sinHalf;
        torque = axis * (angle * ksg) - angularVelocity * kdg;
    }
    return angularVelocity + torque * step;
}
} // namespace Math

// ---------------------------------------------------------------------------------------
// Timer: a typed countdown. Any field name works (`private Timer cooldown;`).
// The generated TickUpdate calls Tick(dt) on every Timer field before user code.
// Ready stays true after expiry until Start/Restart/Stop. Running is true only while
// positive time remains and the timer is not paused.
// ---------------------------------------------------------------------------------------
struct Timer {
    bool Ready = false;
    bool Running = false;
    float Remaining = 0.0f;
    float Progress = 0.0f;

    void Start(float seconds) {
        if (seconds < 0.0f) {
            if (ScriptContext* c = ctxPtr()) {
                c->AddConsoleMessage("Timer.Start: negative duration clamped to 0", ConsoleMessageType::Warning);
            }
            seconds = 0.0f;
        }
        duration_ = seconds;
        Remaining = seconds;
        started_ = true;
        paused_ = false;
        Ready = seconds <= 0.0f;
        Running = !Ready;
        Progress = Ready ? 1.0f : 0.0f;
    }
    void Restart() { Start(duration_); }
    void Pause() {
        if (!Running) return;
        paused_ = true;
        Running = false;
    }
    void Resume() {
        if (!paused_) return;
        paused_ = false;
        Running = Remaining > 0.0f;
    }
    void Stop() {
        started_ = false;
        paused_ = false;
        Ready = false;
        Running = false;
        Remaining = 0.0f;
        Progress = 0.0f;
    }
    float Duration() const { return duration_; }

    // Advances once per active node tick (called by generated code).
    void Tick(float dt) {
        if (!started_ || paused_ || Ready) return;
        Remaining -= std::max(0.0f, dt);
        if (Remaining <= 0.0f) {
            Remaining = 0.0f;
            Ready = true;
            Running = false;
            Progress = 1.0f;
        } else {
            Progress = duration_ > 0.0f ? 1.0f - Remaining / duration_ : 1.0f;
        }
    }

private:
    float duration_ = 0.0f;
    bool started_ = false;
    bool paused_ = false;
};

// The transpiler lowers `x.Start(s)` / `x.Ready` to StartTimer/TimerReady for any `x`
// (legacy float timers). These overloads route a typed Timer to its own members.
inline void StartTimer(Timer& timer, float seconds) { timer.Start(seconds); }
inline bool TimerReady(Timer& timer) { return timer.Ready; }

// ---------------------------------------------------------------------------------------
// Object references
// ---------------------------------------------------------------------------------------
namespace detail {
inline bool refIsAllDigits(const std::string& value) {
    if (value.empty()) return false;
    size_t start = (value[0] == '-' || value[0] == '+') ? 1u : 0u;
    if (start >= value.size()) return false;
    for (size_t i = start; i < value.size(); ++i) {
        if (!std::isdigit(static_cast<unsigned char>(value[i]))) return false;
    }
    return true;
}

// Same resolution order the generated list helpers use: "Object.ID-N"/"Object.Name"
// refs, then a bare numeric id, then a bare object name.
inline SceneObject* resolveRefString(const std::string& ref) {
    ScriptContext* c = ctxPtr();
    if (!c || ref.empty()) return nullptr;
    size_t start = 0, end = ref.size();
    while (start < end && std::isspace(static_cast<unsigned char>(ref[start]))) ++start;
    while (end > start && std::isspace(static_cast<unsigned char>(ref[end - 1]))) --end;
    if (start >= end) return nullptr;
    const std::string trimmed = ref.substr(start, end - start);
    if (SceneObject* o = c->ResolveObjectRef(trimmed)) return o;
    if (refIsAllDigits(trimmed)) return c->FindObjectById(std::atoi(trimmed.c_str()));
    return c->FindObjectByName(trimmed);
}
} // namespace detail

// A typed `public SceneObj door;` / `public AudioSource sound;` field inside a method.
// It is a SceneObj (door.position, door.state(true), door.Play(), door.Transform...)
// bound to the field's serialized ref string, which it still converts to, so existing
// string-based helpers (SetLabel(door, ...), door.UI.Position, door.empty()) keep working.
// `if (door)` is true when the reference is assigned AND the object exists.
struct ObjRef : SceneObj {
    std::string* ref = nullptr;

    explicit ObjRef(std::string& storedRef) : SceneObj(detail::resolveRefString(storedRef)), ref(&storedRef) {}
    ObjRef(const ObjRef& o) : SceneObj(o), ref(o.ref) {}

    operator std::string&() const { return *ref; }
    const std::string& Ref() const { return *ref; }
    bool empty() const { return !ref || ref->empty(); }
    const char* c_str() const { return ref ? ref->c_str() : ""; }
    size_t size() const { return ref ? ref->size() : 0u; }
    size_t length() const { return size(); }

    ObjRef& operator=(const ObjRef& o) { return assign(o.ptr); }
    ObjRef& operator=(const std::string& value) {
        if (ref) *ref = value;
        ptr = detail::resolveRefString(value);
        return *this;
    }
    ObjRef& operator=(const char* value) { return *this = std::string(value ? value : ""); }
    ObjRef& operator=(SceneObject* o) { return assign(o); }
    ObjRef& operator=(const SceneObj& o) { return assign(o.ptr); }
    ObjRef& operator=(std::nullptr_t) { return assign(nullptr); }

    friend bool operator==(const ObjRef& a, const std::string& b) { return a.ref && *a.ref == b; }
    friend bool operator==(const std::string& a, const ObjRef& b) { return b == a; }
    friend bool operator!=(const ObjRef& a, const std::string& b) { return !(a == b); }
    friend bool operator!=(const std::string& a, const ObjRef& b) { return !(b == a); }
    friend bool operator==(const ObjRef& a, const char* b) { return a == std::string(b ? b : ""); }
    friend bool operator!=(const ObjRef& a, const char* b) { return !(a == b); }
    friend bool operator==(const ObjRef& a, std::nullptr_t) { return a.ptr == nullptr; }
    friend bool operator!=(const ObjRef& a, std::nullptr_t) { return a.ptr != nullptr; }
    friend std::string operator+(const std::string& a, const ObjRef& b) { return a + b.Ref(); }
    friend std::string operator+(const ObjRef& a, const std::string& b) { return a.Ref() + b; }
    friend std::string operator+(const char* a, const ObjRef& b) { return std::string(a) + b.Ref(); }

private:
    ObjRef& assign(SceneObject* o) {
        ptr = o;
        if (ref) *ref = o ? std::string("Object.ID-") + std::to_string(o->id) : std::string();
        if (ScriptContext* c = ctxPtr()) c->MarkDirty();
        return *this;
    }
};

// Items of an `each` collection, in order, with missing/destroyed references dropped.
inline std::vector<SceneObj> EachItems(const std::vector<std::string>& refs) {
    std::vector<SceneObj> items;
    items.reserve(refs.size());
    for (const std::string& ref : refs) {
        if (SceneObject* o = detail::resolveRefString(ref)) items.emplace_back(o);
    }
    return items;
}
inline std::vector<SceneObj> EachItems(const std::string& encodedRefs) {
    std::vector<std::string> refs;
    std::string current;
    bool escaped = false;
    for (char ch : encodedRefs) {
        if (escaped) { current.push_back(ch); escaped = false; continue; }
        if (ch == '\\') { escaped = true; continue; }
        if (ch == ';') { refs.push_back(current); current.clear(); continue; }
        current.push_back(ch);
    }
    refs.push_back(current);
    return EachItems(refs);
}
inline std::vector<SceneObj> EachItems(const std::vector<SceneObject*>& objects) {
    std::vector<SceneObj> items;
    items.reserve(objects.size());
    for (SceneObject* o : objects) {
        if (o) items.emplace_back(o);
    }
    return items;
}
inline std::vector<SceneObj> EachItems(const std::vector<SceneObj>& objects) {
    std::vector<SceneObj> items;
    items.reserve(objects.size());
    for (const SceneObj& o : objects) {
        if (o) items.emplace_back(o.ptr);
    }
    return items;
}
// Anything else (vectors of numbers, structs, ...) is iterated as-is.
template <typename Collection>
inline const Collection& EachItems(const Collection& collection) { return collection; }

// ---------------------------------------------------------------------------------------
// ctx.* conveniences. The transpiler lowers `ctx.Name(args)` for these names to
// CtxExt::Name(ctx, args); they are built only from existing ScriptContext calls.
// ---------------------------------------------------------------------------------------
struct PhysicsPose {
    Vector3 position{0.0f};
    Vector3 rotation{0.0f};
};

namespace CtxExt {
// This object's rigidbody pose when it has one, otherwise its transform.
inline ::ModuCPP::PhysicsPose PhysicsPose(ScriptContext& ctx) {
    ::ModuCPP::PhysicsPose pose;
    if (ctx.object) {
        pose.position = ctx.object->position;
        pose.rotation = ctx.object->rotation;
    }
    ctx.GetRigidbodyPose(pose.position, pose.rotation);
    return pose;
}
inline ::ModuCPP::PhysicsPose PhysicsPose(ScriptContext& ctx, const SceneObj& target) {
    ::ModuCPP::PhysicsPose pose;
    if (!target) return pose;
    pose.position = target->position;
    pose.rotation = target->rotation;
    ctx.GetObjectRigidbodyPose(target.Id(), pose.position, pose.rotation);
    return pose;
}
inline Vector3 RigidbodyVelocity(ScriptContext& ctx) {
    Vector3 v(0.0f);
    ctx.GetRigidbodyVelocity(v);
    return v;
}
inline Vector3 RigidbodyAngularVelocity(ScriptContext& ctx) {
    Vector3 v(0.0f);
    ctx.GetRigidbodyAngularVelocity(v);
    return v;
}
// Clears BOTH linear and angular velocity.
inline void ClearRigidbodyVelocity(ScriptContext& ctx) {
    ctx.SetRigidbodyVelocity(Vector3(0.0f));
    ctx.SetRigidbodyAngularVelocity(Vector3(0.0f));
}
// Null-safe: an unassigned/missing reference is ignored.
inline bool IgnoreCollisionWith(ScriptContext& ctx, const SceneObj& other, bool ignored = true) {
    if (!ctx.object || !other) return false;
    return ctx.SetObjectsCollisionIgnored(ctx.object->id, other.Id(), ignored);
}
// Turns this rigidbody `degrees` about +Y around `pivot` (teleport, so the physics actor
// does not snap it back). Returns the new position.
inline Vector3 TeleportRigidbodyAround(ScriptContext& ctx, const Vector3& pivot, float degrees) {
    if (!ctx.object) return pivot;
    const Vector3 position = ctx.object->position;
    Vector3 rotation = ctx.object->rotation;
    const Vector3 newPosition = pivot + Math::RotateY(position - pivot, degrees);
    rotation.y += degrees;
    ctx.TeleportRigidbody(newPosition, rotation);
    return newPosition;
}
} // namespace CtxExt

// ---------------------------------------------------------------------------------------
// Project paths
// ---------------------------------------------------------------------------------------
namespace Project {
namespace detail {
static void libraryAnchor() {}
} // namespace detail

// <project>/Library/<fileName>. Found from where this compiled script lives
// (Library/CompiledScripts/...), falling back to the persistent data folder.
inline std::string LibraryPath(const std::string& fileName = std::string()) {
    namespace fs = std::filesystem;
    fs::path modulePath;
#if defined(_WIN32)
    HMODULE module = nullptr;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCSTR>(&detail::libraryAnchor), &module)) {
        char buffer[MAX_PATH] = {};
        if (GetModuleFileNameA(module, buffer, MAX_PATH) > 0) modulePath = buffer;
    }
#else
    Dl_info info{};
    if (dladdr(reinterpret_cast<void*>(&detail::libraryAnchor), &info) && info.dli_fname) modulePath = info.dli_fname;
#endif
    fs::path library;
    for (fs::path dir = modulePath.parent_path(); !dir.empty(); dir = dir.parent_path()) {
        if (dir.filename() == "Library") { library = dir; break; }
        if (dir == dir.parent_path()) break;
    }
    if (library.empty()) {
        if (ScriptContext* c = ctxPtr()) library = c->GetPersistentDataPath();
    }
    return fileName.empty() ? library.string() : (library / fileName).string();
}
} // namespace Project

// ---------------------------------------------------------------------------------------
// Small stateful helpers
// ---------------------------------------------------------------------------------------
namespace detail {
template <typename T> inline T rotateSampleY(const T& value, float) { return value; }
inline Vector3 rotateSampleY(const Vector3& value, float degrees) { return Math::RotateY(value, degrees); }
} // namespace detail

// Zero-filled fixed-size ring of samples with a running Mean.
template <typename T>
struct RollingAverage {
    T Mean{};

    void Reset(int size) {
        samples_.assign(static_cast<size_t>(std::max(1, size)), T{});
        index_ = 0;
        Mean = T{};
    }
    void ResizeIfChanged(int size) {
        if (static_cast<int>(samples_.size()) != std::max(1, size)) Reset(size);
    }
    // Replaces the oldest sample and recomputes Mean.
    void Push(const T& value) {
        if (samples_.empty()) Reset(1);
        index_ = (index_ + 1) % samples_.size();
        samples_[index_] = value;
        T sum{};
        for (const T& s : samples_) sum = sum + s;
        Mean = sum / static_cast<float>(samples_.size());
    }
    // Rotates every sample (and Mean) about +Y; for world-space vector histories.
    void RotateY(float degrees) {
        for (T& s : samples_) s = detail::rotateSampleY(s, degrees);
        Mean = detail::rotateSampleY(Mean, degrees);
    }
    int Size() const { return static_cast<int>(samples_.size()); }

private:
    std::vector<T> samples_;
    size_t index_ = 0;
};

// Up to `capacity` unique collider ids with the surface tag captured when each was added.
// Count/LastTag read like fields.
struct ContactSet {
    int Count = 0;
    std::string LastTag;

    explicit ContactSet(int capacity = 16) : capacity_(std::max(1, capacity)) {
        ids_.reserve(static_cast<size_t>(capacity_));
        tags_.reserve(static_cast<size_t>(capacity_));
    }
    bool Contains(int id) const {
        for (int known : ids_) if (known == id) return true;
        return false;
    }
    bool TryAdd(int id, const std::string& tag) {
        if (Contains(id) || static_cast<int>(ids_.size()) >= capacity_) return false;
        ids_.push_back(id);
        tags_.push_back(tag);
        sync();
        return true;
    }
    // Drops entries that are no longer touching `selfId` (live pair check rather than exit
    // events, since mesh seams can exit while another face still touches). Reverse order,
    // swap-remove.
    void Prune(int selfId) {
        ScriptContext* c = ctxPtr();
        if (!c) return;
        for (int i = static_cast<int>(ids_.size()) - 1; i >= 0; --i) {
            if (!c->AreObjectsTouching(selfId, ids_[static_cast<size_t>(i)])) {
                ids_[static_cast<size_t>(i)] = ids_.back();
                tags_[static_cast<size_t>(i)] = tags_.back();
                ids_.pop_back();
                tags_.pop_back();
            }
        }
        sync();
    }
    void Clear() {
        ids_.clear();
        tags_.clear();
        sync();
    }

private:
    void sync() {
        Count = static_cast<int>(ids_.size());
        LastTag = tags_.empty() ? std::string() : tags_.back();
    }
    int capacity_ = 16;
    std::vector<int> ids_;
    std::vector<std::string> tags_;
};

// Frame-delta velocity of a tracked point, rejecting tracking discontinuities.
struct MotionHistory {
    // Returns (position - previous) / dt, or zero on the first sample, after a frame longer
    // than maxFrame seconds, or when the speed exceeds maxSpeed. Every call records position.
    Vector3 Sample(const Vector3& position, float dt, float maxFrame = 0.1f, float maxSpeed = 12.0f) {
        Vector3 velocity(0.0f);
        if (have_ && dt > 0.0f && dt <= maxFrame) {
            velocity = (position - previous_) / dt;
            if (glm::length(velocity) > maxSpeed) velocity = Vector3(0.0f);
        }
        previous_ = position;
        have_ = true;
        return velocity;
    }
    void Reset() { have_ = false; }

private:
    Vector3 previous_{0.0f};
    bool have_ = false;
};

// Uniformly picks one non-empty entry of a sound set; "" when every slot is empty.
template <size_t N>
inline std::string ChooseNonEmpty(const std::array<std::string, N>& set) {
    int valid[N > 0 ? N : 1];
    int count = 0;
    for (size_t i = 0; i < N; ++i) {
        if (!set[i].empty()) valid[count++] = static_cast<int>(i);
    }
    if (count == 0) return std::string();
    return set[static_cast<size_t>(valid[Random::Range(0, count)])];
}
inline std::string ChooseNonEmpty(const std::vector<std::string>& set) {
    std::vector<size_t> valid;
    for (size_t i = 0; i < set.size(); ++i) {
        if (!set[i].empty()) valid.push_back(i);
    }
    if (valid.empty()) return std::string();
    return set[valid[static_cast<size_t>(Random::Range(0, static_cast<int>(valid.size())))]];
}

} // namespace ModuCPP
