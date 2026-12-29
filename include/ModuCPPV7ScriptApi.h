#pragma once

// ModuCPP V7 language runtime. Included by ModuCPPScriptApi.h (so `add ModuCPP;` is enough);
// everything here backs syntax the transpiler lowers:
//   Timer fields ............ Timer (ticked by the generated TickUpdate before user code)
//   typed SceneObj fields ... ObjRef (a SceneObj handle bound to the field's stored ref string)
//   each forms .............. EachItems(...)
//   ctx.PhysicsPose() etc ... CtxExt::*
//   SCL helpers ............. RollingAverage, ContactSet, MotionHistory, Math.* additions
//   native collections ...... AudioClip, SoundSet[N], SoundSet[], Dictionary(K, V)
//   device adjustment ....... Modu.Platform, adjust(Context, Value)
// Header-only. The one engine call V7-B3 added is ScriptContext::GetXRDeviceDescriptor (ABI 94).

#include <cmath>
#include <string>
#include <vector>
#include <array>
#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <type_traits>
#include "XR/XRDeviceDescriptor.h"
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

// `private SceneObj target;` / `private AudioSource source;` and object values stored in a
// Dictionary. Scene objects move in memory when the scene grows and disappear when destroyed,
// so the handle keeps the object's id and looks the pointer up again (generated code calls
// Refresh() when a method starts). A destroyed object therefore reads as null, never as a
// dangling pointer.
struct ObjHandle : SceneObj {
    ObjHandle() = default;
    ObjHandle(const SceneObj& o) : SceneObj(o), id_(o.ptr ? o.ptr->id : -1) {}
    ObjHandle(SceneObject* o) : SceneObj(o), id_(o ? o->id : -1) {}
    ObjHandle(std::nullptr_t) {}
    ObjHandle(const ObjHandle& o) : SceneObj(o), id_(o.id_) {}

    ObjHandle& operator=(const ObjHandle& o) { ptr = o.ptr; id_ = o.id_; return *this; }
    ObjHandle& operator=(const SceneObj& o) { return assign(o.ptr); }
    ObjHandle& operator=(SceneObject* o) { return assign(o); }
    ObjHandle& operator=(std::nullptr_t) { return assign(nullptr); }

    void Refresh() {
        if (id_ < 0) return;
        ScriptContext* c = ctxPtr();
        ptr = c ? c->FindObjectById(id_) : nullptr;
    }

private:
    ObjHandle& assign(SceneObject* o) {
        ptr = o;
        id_ = o ? o->id : -1;
        return *this;
    }
    int id_ = -1;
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
    // The capitalized names are the same storage as the lowercase ones.
    union { Vector3 position{0.0f}; Vector3 Position; };
    union { Vector3 rotation{0.0f}; Vector3 Rotation; };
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

namespace Physics {
// `Physics.Pose.Position`: this object's rigidbody pose, or its Transform without a rigidbody.
inline PhysicsPose Pose() {
    if (ScriptContext* c = ctxPtr()) return CtxExt::PhysicsPose(*c);
    return PhysicsPose{};
}
// `Physics.GetContactNormal(out normal)`: false (and `normal` untouched) without a contact.
inline bool GetContactNormal(Vector3& normal) {
    ScriptContext* c = ctxPtr();
    return c && c->GetContactNormal(normal);
}
} // namespace Physics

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

// Up to `capacity` unique collider ids, each with the tag of the surface being touched. Prune
// keeps the tags current: a hand sliding from a wall's concrete onto its glass turns "Glass".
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
        surfaces_.emplace_back();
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
            const size_t index = static_cast<size_t>(i);
            if (!c->AreObjectsTouching(selfId, ids_[index])) {
                ids_[index] = ids_.back();
                tags_[index] = tags_.back();
                surfaces_[index] = surfaces_.back();
                ids_.pop_back();
                tags_.pop_back();
                surfaces_.pop_back();
                continue;
            }
            // Only a change of surface replaces the tag the script added the contact with.
            const std::string surface = c->GetObjectContactTag(selfId, ids_[index]);
            if (!surfaces_[index].empty() && surfaces_[index] != surface) tags_[index] = surface;
            surfaces_[index] = surface;
        }
        sync();
    }
    void Clear() {
        ids_.clear();
        tags_.clear();
        surfaces_.clear();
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
    std::vector<std::string> surfaces_;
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
// Picks uniformly among the non-empty entries of a slot array with no temporary storage and a
// single random draw. Returns null when every slot is empty.
template <typename Slot>
inline Slot* ChooseNonEmptySlot(Slot* slots, size_t count) {
    int filled = 0;
    for (size_t i = 0; i < count; ++i) {
        if (!slots[i].empty()) ++filled;
    }
    if (filled == 0) return nullptr;
    int pick = Random::Range(0, filled);
    for (size_t i = 0; i < count; ++i) {
        if (!slots[i].empty() && pick-- == 0) return &slots[i];
    }
    return nullptr;
}
inline std::string ChooseNonEmpty(const std::vector<std::string>& set) {
    std::vector<size_t> valid;
    for (size_t i = 0; i < set.size(); ++i) {
        if (!set[i].empty()) valid.push_back(i);
    }
    if (valid.empty()) return std::string();
    return set[valid[static_cast<size_t>(Random::Range(0, static_cast<int>(valid.size())))]];
}

// ---------------------------------------------------------------------------------------
// Native strings. `text.Contains("x")` lowers to TextOps::Contains(text, "x"); a receiver that
// is not text keeps its own member (ContactSet.Contains, Dictionary.Contains, ...), and a
// List without one is searched.
// ---------------------------------------------------------------------------------------
namespace detail {
template <typename T>
inline constexpr bool isText = std::is_convertible_v<T, const std::string&>;

template <typename T, typename Arg, typename = void>
struct HasContains : std::false_type {};
template <typename T, typename Arg>
struct HasContains<T, Arg, std::void_t<decltype(std::declval<T>().Contains(std::declval<Arg>()))>> : std::true_type {};

inline std::string mapText(std::string text, int (*fn)(int)) {
    for (char& ch : text) ch = static_cast<char>(fn(static_cast<unsigned char>(ch)));
    return text;
}
} // namespace detail

namespace TextOps {
inline bool contains(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }
inline bool contains(const std::string& text, char part) { return text.find(part) != std::string::npos; }
inline bool startsWith(const std::string& text, const std::string& part) { return text.compare(0, part.size(), part) == 0; }
inline bool endsWith(const std::string& text, const std::string& part) {
    return text.size() >= part.size() && text.compare(text.size() - part.size(), part.size(), part) == 0;
}
inline int indexOf(const std::string& text, const std::string& part) {
    const size_t at = text.find(part);
    return at == std::string::npos ? -1 : static_cast<int>(at);
}
inline std::string trim(const std::string& text) {
    size_t start = 0, end = text.size();
    while (start < end && std::isspace(static_cast<unsigned char>(text[start]))) ++start;
    while (end > start && std::isspace(static_cast<unsigned char>(text[end - 1]))) --end;
    return text.substr(start, end - start);
}
inline std::string replace(std::string text, const std::string& from, const std::string& to) {
    if (from.empty()) return text;
    for (size_t at = text.find(from); at != std::string::npos; at = text.find(from, at + to.size())) {
        text.replace(at, from.size(), to);
    }
    return text;
}

template <typename T, typename Arg>
inline decltype(auto) Contains(T&& target, Arg&& arg) {
    if constexpr (detail::isText<T&&>) return contains(target, std::forward<Arg>(arg));
    else if constexpr (detail::HasContains<T&&, Arg&&>::value) {
        return std::forward<T>(target).Contains(std::forward<Arg>(arg));
    } else {
        return std::find(target.begin(), target.end(), arg) != target.end();
    }
}
#define MODUCPP_TEXT_OP(Name, fn) \
    template <typename T, typename... Args> \
    inline decltype(auto) Name(T&& target, Args&&... args) { \
        if constexpr (detail::isText<T&&>) return fn(target, std::forward<Args>(args)...); \
        else return std::forward<T>(target).Name(std::forward<Args>(args)...); \
    }
inline std::string toLower(const std::string& text) { return detail::mapText(text, [](int c) { return std::tolower(c); }); }
inline std::string toUpper(const std::string& text) { return detail::mapText(text, [](int c) { return std::toupper(c); }); }
MODUCPP_TEXT_OP(StartsWith, startsWith)
MODUCPP_TEXT_OP(EndsWith, endsWith)
MODUCPP_TEXT_OP(IndexOf, indexOf)
MODUCPP_TEXT_OP(ToLower, toLower)
MODUCPP_TEXT_OP(ToUpper, toUpper)
MODUCPP_TEXT_OP(Trim, trim)
MODUCPP_TEXT_OP(Replace, replace)
#undef MODUCPP_TEXT_OP
} // namespace TextOps

// ---------------------------------------------------------------------------------------
// AudioClip: a typed reference to an audio asset. AssetPath is the project path the engine
// plays. It is a string underneath, so scripts that treated `public AudioClip x;` as a path
// keep working, and `clip == null` means no clip is assigned.
// ---------------------------------------------------------------------------------------
struct AudioClip : std::string {
    const std::string& AssetPath = *this;

    AudioClip() = default;
    AudioClip(std::nullptr_t) {}
    AudioClip(const char* path) : std::string(path ? path : "") {}
    AudioClip(const std::string& path) : std::string(path) {}
    AudioClip(std::string&& path) noexcept : std::string(std::move(path)) {}
    AudioClip(const AudioClip& o) : std::string(o) {}
    AudioClip(AudioClip&& o) noexcept : std::string(std::move(static_cast<std::string&>(o))) {}
    AudioClip& operator=(const AudioClip& o) { std::string::operator=(o); return *this; }
    AudioClip& operator=(AudioClip&& o) noexcept {
        std::string::operator=(std::move(static_cast<std::string&>(o)));
        return *this;
    }
    AudioClip& operator=(const std::string& path) { std::string::operator=(path); return *this; }
    AudioClip& operator=(const char* path) { std::string::operator=(path ? path : ""); return *this; }
    AudioClip& operator=(std::nullptr_t) { clear(); return *this; }

    explicit operator bool() const { return !empty(); }
    friend bool operator==(const AudioClip& a, std::nullptr_t) { return a.empty(); }
    friend bool operator!=(const AudioClip& a, std::nullptr_t) { return !a.empty(); }
};

// ---------------------------------------------------------------------------------------
// Collection references that cannot dangle. An owner (a SoundSet field) registers itself the
// first time a reference to it is taken and unregisters when destroyed; a reference holds a
// table slot plus the generation it saw, so one that outlives its owner reads as empty.
// ---------------------------------------------------------------------------------------
namespace detail {
struct LiveRefTable {
    struct Slot {
        const void* owner = nullptr;
        std::uint32_t generation = 0;
    };
    std::vector<Slot> slots;
    std::vector<std::uint32_t> free;
};
inline LiveRefTable& liveRefs() {
    // Never destroyed: owners living in the config stores are torn down after it otherwise.
    static LiveRefTable* table = new LiveRefTable();
    return *table;
}

// Embedded in the owner. Copying an owner copies its data, not its identity.
struct LiveRefAnchor {
    LiveRefAnchor() = default;
    LiveRefAnchor(const LiveRefAnchor&) {}
    LiveRefAnchor& operator=(const LiveRefAnchor&) { return *this; }
    ~LiveRefAnchor() {
        if (slot_ == kNone) return;
        LiveRefTable& table = liveRefs();
        table.slots[slot_].owner = nullptr;
        ++table.slots[slot_].generation;
        table.free.push_back(slot_);
    }
    std::uint32_t slot(const void* owner) const {
        if (slot_ == kNone) {
            LiveRefTable& table = liveRefs();
            if (table.free.empty()) {
                slot_ = static_cast<std::uint32_t>(table.slots.size());
                table.slots.emplace_back();
            } else {
                slot_ = table.free.back();
                table.free.pop_back();
            }
            table.slots[slot_].owner = owner;
        }
        return slot_;
    }

private:
    static constexpr std::uint32_t kNone = 0xffffffffu;
    mutable std::uint32_t slot_ = kNone;
};
} // namespace detail

// `SoundSet[4] grass;` owns four AudioClip slots; `SoundSet[] sounds = grass;` is a reference
// to them (SoundSet<0>). Assigning a reference re-points it and never copies the clips.
template <size_t N = 0>
struct SoundSet;

template <>
struct SoundSet<0> {
    SoundSet() = default;
    SoundSet(std::nullptr_t) {}
    template <size_t N, typename = std::enable_if_t<(N > 0)>>
    SoundSet(SoundSet<N>& set)
        : slot_(set.anchor_.slot(&set)), generation_(detail::liveRefs().slots[slot_].generation),
          clips_(set.clips_.data()), count_(N) {}
    template <size_t N, typename = std::enable_if_t<(N > 0)>>
    SoundSet(const SoundSet<N>&& set) = delete; // a reference to a temporary set

    // False once the set this refers to is gone (component reset, destroyed owner).
    bool IsValid() const { return clips_ && detail::liveRefs().slots[slot_].generation == generation_; }
    size_t size() const { return IsValid() ? count_ : 0u; }
    int Count() const { return static_cast<int>(size()); }
    AudioClip* begin() const { return IsValid() ? clips_ : nullptr; }
    AudioClip* end() const { return IsValid() ? clips_ + count_ : nullptr; }
    // Out of range reads as an empty clip.
    AudioClip operator[](int index) const {
        return index >= 0 && static_cast<size_t>(index) < size() ? clips_[index] : AudioClip();
    }

    bool HasAnyClip() const {
        for (const AudioClip& clip : *this) if (!clip.empty()) return true;
        return false;
    }
    AudioClip RandomNonEmpty() const {
        const AudioClip* clip = ChooseNonEmptySlot(begin(), size());
        return clip ? *clip : AudioClip();
    }
    // True when both refer to the same live collection, whatever the clips are.
    bool SameReference(const SoundSet& other) const {
        return IsValid() && other.IsValid() && slot_ == other.slot_;
    }

    explicit operator bool() const { return IsValid(); }
    friend bool operator==(const SoundSet& a, const SoundSet& b) {
        return a.SameReference(b) || (!a.IsValid() && !b.IsValid());
    }
    friend bool operator!=(const SoundSet& a, const SoundSet& b) { return !(a == b); }
    friend bool operator==(const SoundSet& a, std::nullptr_t) { return !a.IsValid(); }
    friend bool operator!=(const SoundSet& a, std::nullptr_t) { return a.IsValid(); }

private:
    std::uint32_t slot_ = 0;
    std::uint32_t generation_ = 0;
    AudioClip* clips_ = nullptr;
    size_t count_ = 0;
};

template <size_t N>
struct SoundSet {
    SoundSet() = default;
    SoundSet(std::initializer_list<AudioClip> clips) {
        size_t i = 0;
        for (const AudioClip& clip : clips) {
            if (i >= N) break;
            clips_[i++] = clip;
        }
    }

    size_t size() const { return N; }
    int Count() const { return static_cast<int>(N); }
    AudioClip* begin() { return clips_.data(); }
    AudioClip* end() { return clips_.data() + N; }
    const AudioClip* begin() const { return clips_.data(); }
    const AudioClip* end() const { return clips_.data() + N; }
    // Out of range reads as an empty clip and drops writes.
    AudioClip& operator[](size_t index) {
        static thread_local AudioClip outOfRange;
        if (index < N) return clips_[index];
        outOfRange.clear();
        return outOfRange;
    }
    const AudioClip& operator[](size_t index) const { return const_cast<SoundSet&>(*this)[index]; }

    bool HasAnyClip() const {
        for (const AudioClip& clip : clips_) if (!clip.empty()) return true;
        return false;
    }
    AudioClip RandomNonEmpty() const {
        const AudioClip* clip = ChooseNonEmptySlot(clips_.data(), N);
        return clip ? *clip : AudioClip();
    }
    bool SameReference(const SoundSet<0>& other) { return SoundSet<0>(*this).SameReference(other); }

private:
    friend struct SoundSet<0>;
    std::array<AudioClip, N> clips_{};
    detail::LiveRefAnchor anchor_;
};

// Persists a set as `<name>0` .. `<name>N-1`, the keys `[SoundSet] string[N]` fields use, so
// assigned clips survive a field changing from one form to the other.
template <size_t N>
inline void BindSoundSet(ScriptContext& ctx, const std::string& keyPrefix, SoundSet<N>& set) {
    for (size_t i = 0; i < N; ++i) BindSetting(ctx, keyPrefix + std::to_string(i), set[i]);
}

// Inspector for a SoundSet field: the label, then one audio clip slot per sound.
template <size_t N>
inline bool EditSoundSet(ScriptContext& ctx, const char* heading, SoundSet<N>& set) {
    bool changed = false;
    ModuGUI::PushID(heading);
    ModuGUI::TextUnformatted(heading);
    for (size_t i = 0; i < N; ++i) {
        const std::string label = "Sound " + std::to_string(i + 1);
        changed |= DrawAssetRefInput(ctx, label.c_str(), set[i], 1, "AudioClip");
    }
    ModuGUI::PopID();
    return changed;
}
template <size_t N>
inline bool EditSoundSet(const char* heading, SoundSet<N>& set) {
    ScriptContext* c = ctxPtr();
    return c && EditSoundSet(*c, heading, set);
}

// ---------------------------------------------------------------------------------------
// Dictionary(KeyType, ValueType): keys keep the order they were added in. Lookups scan small
// dictionaries directly and use a hash index past kLinearLimit entries. Scene object values
// are stored as ids and resolved on access, so a destroyed object comes back as null.
// ---------------------------------------------------------------------------------------
namespace detail {
template <typename V> struct DictionaryValue { using type = V; };
template <> struct DictionaryValue<SceneObj> { using type = ObjHandle; };
template <> struct DictionaryValue<SceneObject*> { using type = ObjHandle; };

template <typename V> inline void refreshValue(V&) {}
inline void refreshValue(ObjHandle& handle) { handle.Refresh(); }

template <typename K, typename = void> struct IsHashable : std::false_type {};
template <typename K>
struct IsHashable<K, std::void_t<decltype(std::hash<K>{}(std::declval<const K&>()))>> : std::true_type {};
} // namespace detail

template <typename K, typename V>
struct Dictionary {
    using Stored = typename detail::DictionaryValue<V>::type;
    struct Pair {
        K Key;
        Stored Value;
    };

    int Count = 0;

    Dictionary() = default;
    Dictionary(std::nullptr_t) {}
    // A repeated key keeps its first position and takes the last value.
    Dictionary(std::initializer_list<Pair> pairs) {
        pairs_.reserve(pairs.size());
        for (const Pair& pair : pairs) Set(pair.Key, pair.Value);
    }

    // Adds the key with a default value when it is missing.
    Stored& operator[](const K& key) {
        if (Stored* value = Find(key)) return *value;
        return append(key, Stored{});
    }
    // The value, or `fallback` when the key is missing. Never adds the key.
    V GetOrDefault(const K& key, const V& fallback = V{}) const {
        const Stored* value = Find(key);
        return value ? static_cast<V>(*value) : fallback;
    }
    // `if (sounds.TryGetValue(tag, out set))`
    template <typename Out>
    bool TryGetValue(const K& key, Out& outValue) const {
        const Stored* value = Find(key);
        if (!value) return false;
        outValue = *value;
        return true;
    }
    bool ContainsKey(const K& key) const { return indexOf(key) != kMissing; }
    bool Contains(const K& key) const { return ContainsKey(key); }

    void Set(const K& key, const Stored& value) {
        if (Stored* existing = Find(key)) *existing = value;
        else append(key, value);
    }
    // False, leaving the stored value alone, when the key already exists.
    bool Add(const K& key, const Stored& value) {
        if (ContainsKey(key)) return false;
        append(key, value);
        return true;
    }
    bool Remove(const K& key) {
        const size_t index = indexOf(key);
        if (index == kMissing) return false;
        pairs_.erase(pairs_.begin() + static_cast<std::ptrdiff_t>(index));
        reindex();
        Count = static_cast<int>(pairs_.size());
        return true;
    }
    void Clear() {
        pairs_.clear();
        reindex();
        Count = 0;
    }

    // Pointer to the stored value, null when missing. Valid until the dictionary changes.
    Stored* Find(const K& key) const {
        const size_t index = indexOf(key);
        if (index == kMissing) return nullptr;
        Stored& value = pairs_[index].Value;
        detail::refreshValue(value);
        return &value;
    }

    size_t size() const { return pairs_.size(); }
    bool empty() const { return pairs_.empty(); }
    // `for (auto& pair : sounds)`: pair.Key, pair.Value.
    typename std::vector<Pair>::iterator begin() const {
        for (Pair& pair : pairs_) detail::refreshValue(pair.Value);
        return pairs_.begin();
    }
    typename std::vector<Pair>::iterator end() const { return pairs_.end(); }

private:
    static constexpr size_t kMissing = static_cast<size_t>(-1);
    static constexpr size_t kLinearLimit = 16;
    struct NoIndex {
        void clear() {}
    };
    using Index = std::conditional_t<detail::IsHashable<K>::value, std::unordered_map<K, size_t>, NoIndex>;

    size_t indexOf(const K& key) const {
        if constexpr (detail::IsHashable<K>::value) {
            if (pairs_.size() > kLinearLimit) {
                const auto it = index_.find(key);
                return it == index_.end() ? kMissing : it->second;
            }
        }
        for (size_t i = 0; i < pairs_.size(); ++i) {
            if (pairs_[i].Key == key) return i;
        }
        return kMissing;
    }
    Stored& append(const K& key, const Stored& value) {
        pairs_.push_back(Pair{key, value});
        Count = static_cast<int>(pairs_.size());
        if constexpr (detail::IsHashable<K>::value) {
            if (pairs_.size() == kLinearLimit + 1) reindex();
            else if (pairs_.size() > kLinearLimit) index_.emplace(key, pairs_.size() - 1);
        }
        return pairs_.back().Value;
    }
    void reindex() {
        index_.clear();
        if constexpr (detail::IsHashable<K>::value) {
            if (pairs_.size() <= kLinearLimit) return;
            for (size_t i = 0; i < pairs_.size(); ++i) index_.emplace(pairs_[i].Key, i);
        }
    }

    // mutable: resolving a stored object handle refreshes it in place.
    mutable std::vector<Pair> pairs_;
    Index index_;
};

// ---------------------------------------------------------------------------------------
// Modu.Platform and adjust(Context, Value)
// ---------------------------------------------------------------------------------------
namespace detail {
inline const ::Modularity::XR::XRDeviceDescriptor& deviceDescriptor() {
    static const ::Modularity::XR::XRDeviceDescriptor none;
    const ScriptContext* c = ctxPtr();
    return c ? c->GetXRDeviceDescriptor() : none;
}
} // namespace detail

namespace Modu {
// Values of Modu.Platform.Id.
inline constexpr int AndroidXR = static_cast<int>(::Modularity::XR::XRPlatformId::AndroidStandalone);
inline constexpr int PCVR = static_cast<int>(::Modularity::XR::XRPlatformId::PCVR);

// The device the game is running on, as the engine last detected it. Reading a property only
// reads the engine's descriptor; detection happens when the headset or a profile changes.
struct PlatformDescriptor {
#define MODUCPP_PLATFORM_PROPERTY(Type, Name, expression) \
    struct Name##Property { \
        Type Value() const { const auto& device = detail::deviceDescriptor(); (void)device; return expression; } \
        operator Type() const { return Value(); } \
        Type operator()() const { return Value(); } \
    }; \
    Name##Property Name{};
#define MODUCPP_PLATFORM_TEXT(Name, expression) \
    struct Name##Property { \
        const std::string& Value() const { return expression; } \
        operator const std::string&() const { return Value(); } \
        const std::string& operator()() const { return Value(); } \
        bool empty() const { return Value().empty(); } \
        const char* c_str() const { return Value().c_str(); } \
        friend bool operator==(const Name##Property& a, const std::string& b) { return a.Value() == b; } \
        friend bool operator!=(const Name##Property& a, const std::string& b) { return a.Value() != b; } \
        friend std::string operator+(const std::string& a, const Name##Property& b) { return a + b.Value(); } \
        friend std::string operator+(const Name##Property& a, const std::string& b) { return a.Value() + b; } \
    }; \
    Name##Property Name{};

    MODUCPP_PLATFORM_PROPERTY(int, Id, static_cast<int>(device.platform)) // 0 Android / standalone XR, 1 PCVR
    MODUCPP_PLATFORM_TEXT(Headset, detail::deviceDescriptor().headset)
    MODUCPP_PLATFORM_TEXT(Controller, detail::deviceDescriptor().controller().name)
    MODUCPP_PLATFORM_TEXT(InteractionProfile, detail::deviceDescriptor().controller().interactionProfile)
    MODUCPP_PLATFORM_PROPERTY(float, HapticScale, device.controller().hapticScale)
    MODUCPP_PLATFORM_PROPERTY(bool, SupportsHaptics, device.controller().supportsHaptics)
    MODUCPP_PLATFORM_PROPERTY(bool, SupportsHapticFrequency, device.controller().supportsHapticFrequency)
    MODUCPP_PLATFORM_PROPERTY(int, Revision, static_cast<int>(device.revision)) // changes with the hardware
#undef MODUCPP_PLATFORM_PROPERTY
#undef MODUCPP_PLATFORM_TEXT

    float Adjust(float value) const { return value * detail::deviceDescriptor().controller().hapticScale; }
};
inline constexpr PlatformDescriptor Platform{};
} // namespace Modu

// Any context with an Adjust(float) member works: Modu.Platform, an XRController, your own type.
template <typename Context>
inline auto adjust(const Context& context, float value) -> decltype(context.Adjust(value)) {
    return context.Adjust(value);
}

// Per-device gains a component saved before it moved to one baseline field. `index<Field>` and
// `quest<Field>` settings are left untouched on the component; the transpiler hands them to
// adjust() so a customized device keeps its calibration while the baseline still scales it.
struct LegacyDeviceGains {
    void Load(ScriptContext& ctx, const char* indexKey, const char* questKey, float baselineDefault) {
        if (loaded_) return;
        loaded_ = true;
        if (baselineDefault <= 0.0f) return;
        indexScale_ = read(ctx, indexKey, baselineDefault);
        questScale_ = read(ctx, questKey, baselineDefault);
    }
    float Scale(const ::Modularity::XR::XRControllerDescriptor& controller) const {
        using Family = ::Modularity::XR::XRControllerFamily;
        if (controller.family == Family::ValveIndex && indexScale_ >= 0.0f) return indexScale_;
        if (controller.family == Family::MetaTouch && questScale_ >= 0.0f) return questScale_;
        return controller.hapticScale;
    }

private:
    static float read(ScriptContext& ctx, const char* key, float baselineDefault) {
        const std::string raw = ctx.GetSetting(key, "");
        if (raw.empty()) return -1.0f;
        char* end = nullptr;
        const float value = std::strtof(raw.c_str(), &end);
        return end != raw.c_str() && std::isfinite(value) && value >= 0.0f ? value / baselineDefault : -1.0f;
    }
    bool loaded_ = false;
    float indexScale_ = -1.0f;
    float questScale_ = -1.0f;
};
inline float adjust(const Modu::PlatformDescriptor&, float value, const LegacyDeviceGains& legacy) {
    return value * legacy.Scale(detail::deviceDescriptor().controller());
}

} // namespace ModuCPP
