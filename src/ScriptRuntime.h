#pragma once

#include "ScriptSdkCommon.h"
#include "SceneObject.h"
#include "IPhysicsBackend.h"
#include "imgui.h"
#include <unordered_map>
#include <unordered_set>

#if defined(_WIN32) && defined(DeleteFile)
#undef DeleteFile
#endif

class Engine;
namespace Modularity::XR { struct XRDeviceDescriptor; }

#if defined(_WIN32)
    #if defined(MODULARITY_SCRIPT_HOST)
        #define MODULARITY_SCRIPT_API __declspec(dllexport)
    #elif defined(MODULARITY_SCRIPT_IMPORTS)
        #define MODULARITY_SCRIPT_API __declspec(dllimport)
    #else
        #define MODULARITY_SCRIPT_API
    #endif
    #define MODULARITY_SCRIPT_EXPORT __declspec(dllexport)
#else
    #define MODULARITY_SCRIPT_API
    #define MODULARITY_SCRIPT_EXPORT __attribute__((visibility("default")))
#endif

// ABI 86: runtime graphics options (Get/SetGraphicsOption, ApplyGraphicsPreset) and player prefs.
// ABI 90: script network events (NetworkSendEvent / NetworkPopEvent) for the Recharge power system.
// ABI 91: screen border control (ScreenBorderSet / Clear / SetEnabled / SetTint).
// ABI 94: XR device descriptor (GetXRDeviceDescriptor) behind Modu.Platform and adjust().
// ABI 95: blend shapes (SceneObject::blendShapes, Get/SetBlendShapeWeight and friends).
// ABI 96: several materials per renderer (SceneObject::meshParts, materialTags,
// ColliderComponent::materialSlot) and surface tags (GetSurfaceTag, GetContactTag).
#define MODULARITY_NATIVE_SCRIPT_ABI_VERSION 96

#define MODULARITY_SCRIPT_LAYOUT_SIGNATURE() \
    ((static_cast<unsigned long long>(sizeof(SceneObject)) << 40) ^ \
     (static_cast<unsigned long long>(sizeof(ScriptComponent)) << 20) ^ \
     static_cast<unsigned long long>(sizeof(ScriptContext)))

// Engine-side: clears the cross-script store behind ScriptContext::SetSharedValue.
namespace ScriptSharedValues { void Clear(); }

struct MODULARITY_SCRIPT_API ScriptContext {
    Engine* engine = nullptr;
    SceneObject* object = nullptr;
    ScriptComponent* script = nullptr;
    enum class AutoSettingType { Bool, Float, Int, Vec3, StringBuf, String };
    struct AutoSettingEntry {
        AutoSettingType type;
        std::string key;
        void* ptr = nullptr;
        size_t bufSize = 0;
        bool initialBool = false;
        float initialFloat = 0.0f;
        int initialInt = 0;
        glm::vec3 initialVec3 = glm::vec3(0.0f);
        std::string initialString;
    };
    std::vector<AutoSettingEntry> autoSettings;

    // Convenience helpers for scripts
    /// @summary Resolve the first scene object with an exact name match.
    /// @usage Useful for cross-object links in gameplay scripts.
    /// @howto Call once (for example in Begin) and cache the id/name you need.
    /// @param name Scene object name to match exactly.
    /// @returns Matching object pointer, or nullptr when not found.
    SceneObject* FindObjectByName(const std::string& name);
    SceneObject* FindObjectById(int id);
    // First descendant of parentObjectId with this exact name, or -1. Scene objects
    // only store parentId, so this walks each candidate's parent chain rather than a
    // child list. Needed because ModuObj::Instantiate remaps ids, parentId and
    // children when it spawns a packaged object but does NOT remap [ObjectRef]
    // strings - so a prefab cannot reference its own parts by ref and has to find
    // them by name at runtime.
    int FindChildByName(int parentObjectId, const std::string& name) const;
    SceneObject* ResolveObjectRef(const std::string& ref);
    void SyncObjectLocalTransform(int objectId);
    int GetSceneObjectCount() const;
    int GetSceneObjectIdAt(int index) const;
    const SceneObject* GetSceneObjectAt(int index) const;
    bool IsObjectEnabled() const;
    void SetObjectEnabled(bool enabled);
    int GetLayer() const;
    void SetLayer(int layer);
    std::string GetTag() const;
    void SetTag(const std::string& tag);
    bool HasTag(const std::string& tag) const;
    bool IsInLayer(int layer) const;
    void SetPosition(const glm::vec3& pos);
    void SetPosition2D(const glm::vec2& pos);
    void SetRotation(const glm::vec3& rot);
    void SetScale(const glm::vec3& scl);
    void GetPlanarYawPitchVectors(float pitchDeg, float yawDeg, glm::vec3& outForward, glm::vec3& outRight) const;
    glm::vec3 GetMoveInputWASD(float pitchDeg, float yawDeg) const;
    // Also keeps the mouse captured while it is applying (see RequestMouseCapture).
    bool ApplyMouseLook(float& pitchDeg, float& yawDeg, float sensitivity, float maxDelta, float deltaTime,
                        bool requireMouseButton) const;
    // The game only captures the mouse (hidden + locked) while something asks for it. Call
    // this every frame the mouse steers the camera/character; stop and the pointer returns.
    void RequestMouseCapture();
    bool IsMouseCaptured() const;
    // GLFW button index: 0 = left, 1 = right, 2 = middle.
    bool IsMouseButtonDown(int glfwButton) const;
    // Show a project image as the pointer while it is visible over the game. Hotspot is a
    // 0..1 fraction of the image (0,0 = top-left); height is pixels at 100% display scale.
    void SetCursorImage(const std::string& path, float hotspotX, float hotspotY, float heightPx);
    void ClearCursorImage();
    int GetSelectedObjectId() const;
    bool IsSprintDown() const;
    bool IsJumpDown() const;
    bool IsKeyDown(int glfwKey, ImGuiKey imguiKey = ImGuiKey_None) const;
    bool IsKeyPressed(int glfwKey, ImGuiKey imguiKey = ImGuiKey_None) const;
    int GetTouchCount() const;
    bool GetTouch(int index, float& x, float& y) const;
    bool GetPrimaryTouch(float& x, float& y) const;
    bool IsTouchActive() const;
    // Microphone input. RequestMicrophone opens the default input device and keeps it open
    // until ReleaseMicrophone or play stops; on Android the first request shows the
    // RECORD_AUDIO prompt and capture starts once it is granted. Level is RMS and peak is a
    // decaying peak, both 0..1; both read 0 until the device is active.
    void RequestMicrophone();
    void ReleaseMicrophone();
    bool IsMicrophoneActive() const;
    float GetMicrophoneLevel() const;
    float GetMicrophonePeak() const;
    std::string GetMicrophoneStatus() const;
    bool IsXRActive() const;
    bool IsXRDeviceTracked(int device) const;
    int GetXRTrackingState(int device) const;
    bool GetXRButton(int device, int button) const;
    bool GetXRButtonDown(int device, int button) const;
    bool GetXRButtonUp(int device, int button) const;
    bool IsXRButtonBound(int device, int button) const;
    float GetXRAxis(int device, int axis) const;
    bool GetXRAxis2D(int device, int axis, float& x, float& y) const;
    bool GetXRPose(int device, int poseKind, glm::vec3& position, glm::quat& rotation) const;
    bool GetXRVelocity(int device, glm::vec3& linear, glm::vec3& angular) const;
    void XRHapticPulse(int device, float amplitude, float duration, float frequency = 0.0f) const;
    std::string GetXRInteractionProfile(int device) const;
    // Engine-owned and stable for the life of the process; its contents change with the hardware.
    const Modularity::XR::XRDeviceDescriptor& GetXRDeviceDescriptor() const;

    // --- Networking (ModuNetwork) -------------------------------------------
    //
    // Flat by design: every parameter and return is an int, float, string or glm
    // vector, so no Net:: type ever crosses into a compiled script and the ABI does
    // not move when the networking internals do. ModuNetworkScriptApi.h is the
    // facade that makes these read like an API.
    //
    // With no session running every query reports a neutral value - disconnected,
    // no players, no authority - and every command is a no-op returning false, so a
    // networked script still runs in a single-player scene without guards.
    bool IsNetworkActive() const;
    bool IsNetworkOffline() const;
    int GetNetworkState() const;
    int GetNetworkPing() const;
    std::string GetNetworkRegion() const;
    std::string GetNetworkBackendName() const;
    bool NetworkConnect();
    void NetworkDisconnect();

    bool IsInNetworkRoom() const;
    bool NetworkJoinOrCreateRoom(const std::string& name, int maxPlayers);
    bool NetworkJoinRandomRoom();
    bool NetworkLeaveRoom();

    // Lobby / room list. After connecting, call NetworkJoinLobby() then
    // NetworkRefreshRoomList() to populate the list, then query it with
    // GetRoomCount()/GetRoomName()/GetRoomPlayerCount()/GetRoomMaxPlayers().
    bool NetworkJoinLobby();
    bool NetworkRefreshRoomList();
    int GetRoomCount() const;
    std::string GetRoomName(int index) const;
    int GetRoomPlayerCount(int index) const;
    int GetRoomMaxPlayers(int index) const;

    int GetLocalNetworkPlayerId() const;
    int GetNetworkHostPlayerId() const;
    bool IsNetworkHost() const;
    int GetNetworkPlayerCount() const;
    int GetNetworkPlayerIdAt(int index) const;
    std::string GetNetworkPlayerNickname(int playerId) const;
    bool SetNetworkNickname(const std::string& nickname);

    // NetworkId is unsigned on the wire; 0 is kInvalidNetworkId and is what every
    // one of these returns when it fails, so a caller can test the result directly.
    unsigned int NetworkSpawn(const std::string& assetId,
                              const glm::vec3& position,
                              const glm::vec3& rotationDegrees,
                              const glm::vec3& scale);
    bool NetworkDespawn(unsigned int networkId);
    bool NetworkHasAuthority(unsigned int networkId) const;
    bool NetworkTransferOwnership(unsigned int networkId, int newOwner);
    int GetNetworkObjectOwner(unsigned int networkId) const;
    int GetNetworkObjectSceneId(unsigned int networkId) const;
    unsigned int FindNetworkIdForObject(int sceneObjectId) const;
    int GetNetworkObjectCount() const;
    unsigned int GetNetworkObjectIdAt(int index) const;

    // Avatar pose channel - the per-player stream a rig uses for parts that move
    // independently of the object root. Rotations are quaternions here because a
    // headset orientation does not survive a Euler round trip.
    void SetLocalAvatarPose(int slot, const glm::vec3& position, const glm::quat& rotation);
    void ClearLocalAvatarPose(int slot);
    bool GetAvatarPose(int playerId, int slot, glm::vec3& position, glm::quat& rotation) const;

    // Script events: a named string payload to other players (target 0=Others 1=All 2=Host
    // 3=one player, targetPlayer), received with NetworkPopEvent. ModuNetworkScriptApi.h wraps these.
    bool NetworkSendEvent(const std::string& name, const std::string& payload, int target, bool reliable, int targetPlayer);
    bool NetworkPopEvent(const std::string& name, int& outSender, std::string& outPayload);

    // HTTP(S). ModuHttpScriptApi.h is the script-facing wrapper. Requests run off the
    // main thread; onComplete runs later on the main thread (never inside HttpSend),
    // then onRelease runs. When play mode stops before a request finishes, only
    // onRelease runs, so the script can free its captured state without reaching a
    // destroyed instance. `headers` is "Name: value" lines separated by '\n'.
    // Plain function pointers keep std::function out of the cross-module ABI.
    // `ctx` is rebuilt for the object/script that sent the request (object is null
    // when that object no longer exists), valid only for the duration of the call.
    using HttpCompleteFn = void (*)(void* user, ScriptContext& ctx, int status, const char* body,
                                    size_t bodyLength, const char* error);
    using HttpReleaseFn = void (*)(void* user);
    unsigned int HttpSend(const std::string& method, const std::string& url, const std::string& headers,
                          const std::string& body, int timeoutSeconds,
                          HttpCompleteFn onComplete, HttpReleaseFn onRelease, void* user);
    bool IsHttpAvailable(std::string& reason) const;
    // Anonymous, stable per-machine id (hashed), like Unity's deviceUniqueIdentifier.
    std::string GetDeviceUniqueId() const;

    // String store shared by every script module. Each script is its own shared
    // library loaded RTLD_LOCAL, so a header-level static is per-script; services
    // (sessions, auth tokens) keep cross-script state here instead. Cleared when
    // play mode starts and stops. Revision increments on every write to a key.
    void SetSharedValue(const std::string& key, const std::string& value);
    std::string GetSharedValue(const std::string& key, const std::string& fallback = std::string()) const;
    bool HasSharedValue(const std::string& key) const;
    void EraseSharedValue(const std::string& key);
    unsigned int GetSharedValueRevision(const std::string& key) const;

    // Rotation conversion in the engine's own convention (Rx*Ry*Rz, degrees), which
    // is NOT glm's default quat(vec3) composition - the two agree only while a
    // single axis is non-zero. Exposed here rather than as free functions so a
    // compiled script picks up the engine's implementation instead of linking its
    // own, and so scripts converting XR poses cannot get the convention wrong.
    glm::vec3 QuatToEulerDegrees(const glm::quat& rotation) const;
    glm::quat EulerDegreesToQuat(const glm::vec3& degrees) const;
    bool IsXRHovered() const;
    bool IsXRSelected() const;
    bool XRHoverEntered() const;
    bool XRHoverExited() const;
    bool XRSelectEntered() const;
    bool XRSelectExited() const;
    bool XRActivated() const;
    bool XRDeactivated() const;
    int GetXRInteractorId() const;
    bool ResolveGround(float capsuleHalf, float probeExtra, float groundSnap, float verticalVelocity,
                       glm::vec3* outHitPos = nullptr, bool* outHitGround = nullptr,
                       glm::vec3* outHitNormal = nullptr, int* outHitActorId = nullptr,
                       glm::vec3* outHitActorVelocity = nullptr,
                       float* outHitStaticFriction = nullptr,
                       float* outHitDynamicFriction = nullptr) const;
    void ApplyVelocity(const glm::vec3& velocity, float deltaTime);
    struct StandaloneMovementSettings {
        glm::vec3 moveTuning = glm::vec3(4.5f, 7.5f, 6.5f);
        glm::vec3 lookTuning = glm::vec3(0.12f, 200.0f, 0.0f);
        glm::vec3 capsuleTuning = glm::vec3(1.8f, 0.4f, 0.2f);
        glm::vec3 gravityTuning = glm::vec3(-9.81f, 0.4f, 30.0f);
        glm::vec3 locomotionTuning = glm::vec3(24.0f, 8.0f, 16.0f);
        glm::vec3 surfaceTuning = glm::vec3(0.2f, 40.0f, 1.0f);
        bool enableMouseLook = true;
        bool requireMouseButton = false;
        bool enforceCollider = true;
        bool enforceRigidbody = true;
    };
    struct StandaloneMovementState {
        float pitch = 0.0f;
        float yaw = 0.0f;
        float verticalVelocity = 0.0f;
        glm::vec2 localVelocity = glm::vec2(0.0f);
        glm::vec3 slideVelocity = glm::vec3(0.0f);
        glm::vec3 lastGroundHitPos = glm::vec3(0.0f);
        bool hasGroundSample = false;
    };
    struct StandaloneMovementDebug {
        glm::vec3 velocity = glm::vec3(0.0f);
        glm::vec2 localVelocity = glm::vec2(0.0f);
        glm::vec3 platformVelocity = glm::vec3(0.0f);
        float surfaceFriction = 0.0f;
        float slopeDegrees = 0.0f;
        bool grounded = false;
    };
    void BindStandaloneMovementSettings(StandaloneMovementSettings& settings);
    void DrawStandaloneMovementInspector(StandaloneMovementSettings& settings, bool* showDebug = nullptr);
    void TickStandaloneMovement(StandaloneMovementState& state, StandaloneMovementSettings& settings,
                                float deltaTime, StandaloneMovementDebug* debug = nullptr);
    // UI helpers
    bool IsUIButtonPressed() const;
    bool IsUIHovered() const;
    bool IsUIActive() const;
    bool IsUIInteractable() const;
    void SetUIInteractable(bool interactable);
    float GetUISliderValue() const;
    void SetUISliderValue(float value);
    void SetUISliderRange(float minValue, float maxValue);
    void SetUILabel(const std::string& label);
    void SetUIColor(const glm::vec4& color);
    int GetSpriteClipCount() const;
    int GetSpriteClipIndex() const;
    std::string GetSpriteClipName() const;
    std::string GetSpriteClipNameAt(int index) const;
    bool SetSpriteClipIndex(int index);
    bool SetSpriteClipName(const std::string& name);
    bool SetObjectSprite(int objectId, const Sprite& sprite);
    bool SetSpriteTexture(const std::string& path);
    float GetSpriteAlpha() const;
    void SetSpriteAlpha(float alpha);
    bool FadeSpriteAlpha(float targetAlpha, float duration, float deltaTime);
    bool FadeSpriteToClipIndex(int clipIndex, float fadeOutDuration, float fadeInDuration, float deltaTime);
    bool FadeSpriteToClipName(const std::string& clipName,
                              float fadeOutDuration, float fadeInDuration, float deltaTime);
    float GetUITextScale() const;
    void SetUITextScale(float scale);
    void SetUISliderStyle(UISliderStyle style);
    void SetUIButtonStyle(UIButtonStyle style);
    void SetUIStylePreset(const std::string& name);
    void RegisterUIStylePreset(const std::string& name, const ImGuiStyle& style, bool replace = false);
    void SetFPSCap(bool enabled, float cap = 120.0f);
    bool HasRigidbody() const;
    bool HasRigidbody2D() const;
    bool EnsureCapsuleCollider(float height, float radius);
    bool EnsureRigidbody(bool useGravity = true, bool kinematic = false);
    bool SetRigidbody2DVelocity(const glm::vec2& velocity);
    bool GetRigidbody2DVelocity(glm::vec2& outVelocity) const;
    bool SetRigidbodyVelocity(const glm::vec3& velocity);
    bool GetRigidbodyVelocity(glm::vec3& outVelocity) const;
    bool GetRigidbodyPose(glm::vec3& outPosition, glm::vec3& outRotationDeg) const;
    bool SetContinuousCollisionDetection(bool enabled = true);
    bool AddRigidbodyVelocity(const glm::vec3& deltaVelocity);
    bool SetRigidbodyAngularVelocity(const glm::vec3& velocity);
    bool GetRigidbodyAngularVelocity(glm::vec3& outVelocity) const;
    bool AddRigidbodyForce(const glm::vec3& force);
    bool AddRigidbodyImpulse(const glm::vec3& impulse);
    bool AddRigidbodyTorque(const glm::vec3& torque);
    bool AddRigidbodyAngularImpulse(const glm::vec3& impulse);
    bool SetObjectRigidbodyVelocity(int objectId, const glm::vec3& velocity);
    bool GetObjectRigidbodyVelocity(int objectId, glm::vec3& outVelocity) const;
    bool GetObjectRigidbodyPose(int objectId, glm::vec3& outPosition,
                                glm::vec3& outRotationDeg) const;
    int GetContactCount() const;
    int GetObjectContactCount(int objectId) const;
    bool IsTouchingObject(int otherObjectId) const;
    bool AreObjectsTouching(int objectAId, int objectBId) const;
    bool GetContactNormal(glm::vec3& outNormal) const;
    bool GetObjectContactNormal(int objectId, glm::vec3& outNormal) const;
    // What a surface is made of. A renderer with several materials can tag each material slot;
    // these return the tag of the material that was hit, or the object's own tag when that
    // material has none. GetSurfaceTag: at a world point, such as a raycast hit.
    // GetContactTag: where this object touches `otherObjectId` (also inside OnCollide*).
    std::string GetSurfaceTag(int objectId, const glm::vec3& worldPoint) const;
    std::string GetContactTag(int otherObjectId) const;
    std::string GetObjectContactTag(int objectId, int otherObjectId) const;
    bool SetObjectsCollisionIgnored(int objectAId, int objectBId, bool ignored = true);
    bool AddObjectRigidbodyImpulse(int objectId, const glm::vec3& impulse);
    bool TeleportObjectRigidbody(int objectId, const glm::vec3& pos, const glm::vec3& rotDeg);
    bool SetRigidbodyYaw(float yawDegrees);
    float GetProjectGravityScale() const;
    float FixedDeltaTime() const;
    void SetProjectGravityScale(float scale);
    bool RaycastClosest(const glm::vec3& origin, const glm::vec3& dir, float distance,
                        glm::vec3* hitPos = nullptr, glm::vec3* hitNormal = nullptr,
                        float* hitDistance = nullptr) const;
    bool RaycastClosestDetailed(const glm::vec3& origin, const glm::vec3& dir, float distance,
                                glm::vec3* hitPos = nullptr, glm::vec3* hitNormal = nullptr,
                                float* hitDistance = nullptr, int* hitObjectId = nullptr,
                                glm::vec3* hitObjectVelocity = nullptr,
                                float* hitStaticFriction = nullptr,
                                float* hitDynamicFriction = nullptr) const;
    bool SetRigidbodyRotation(const glm::vec3& rotDeg);
    bool TeleportRigidbody(const glm::vec3& pos, const glm::vec3& rotDeg);
    // --- Point forces and physics-truth queries (ABI 72) --------------------------------
    // All points/vectors are world space. Self variants act on this script's object; the
    // Object* variants take a scene object id. Forces accumulate into the NEXT physics step
    // and are cleared after it, so call force functions from FixedUpdate for exact per-step
    // application (impulses change velocity immediately and work from any hook). Bodies are
    // woken when a force/impulse is applied. All return false when the object has no
    // simulated dynamic body (kinematic/static bodies reject forces).
    bool AddRigidbodyForceAtPosition(const glm::vec3& force, const glm::vec3& worldPoint);
    bool AddObjectRigidbodyForceAtPosition(int objectId, const glm::vec3& force, const glm::vec3& worldPoint);
    bool AddRigidbodyImpulseAtPosition(const glm::vec3& impulse, const glm::vec3& worldPoint);
    bool AddObjectRigidbodyImpulseAtPosition(int objectId, const glm::vec3& impulse, const glm::vec3& worldPoint);
    bool AddObjectRigidbodyForce(int objectId, const glm::vec3& force);
    bool AddObjectRigidbodyTorque(int objectId, const glm::vec3& torque);
    // Velocity of a world-space point rigidly attached to the body (linear + angular x r).
    bool GetRigidbodyPointVelocity(const glm::vec3& worldPoint, glm::vec3& outVelocity) const;
    bool GetObjectRigidbodyPointVelocity(int objectId, const glm::vec3& worldPoint, glm::vec3& outVelocity) const;
    // World-space center of mass (honours rbUseCustomCenterOfMass/rbCenterOfMass).
    bool GetRigidbodyCenterOfMass(glm::vec3& outWorldCenterOfMass) const;
    bool GetObjectRigidbodyCenterOfMass(int objectId, glm::vec3& outWorldCenterOfMass) const;
    // World angular velocity in rad/s.
    bool GetObjectRigidbodyAngularVelocity(int objectId, glm::vec3& outVelocity) const;
    bool SetObjectRigidbodyAngularVelocity(int objectId, const glm::vec3& velocity);
    // Live simulated body-origin pose straight from the physics engine (not the interpolated
    // render pose in obj.position/rotation). Use this for physics math, especially in FixedUpdate.
    bool GetRigidbodyPhysicsPose(glm::vec3& outPosition, glm::quat& outRotation) const;
    bool GetObjectRigidbodyPhysicsPose(int objectId, glm::vec3& outPosition, glm::quat& outRotation) const;
    // Simulated mass in kg (after the project mass unit is applied).
    bool GetObjectRigidbodyMass(int objectId, float& outMassKg) const;
    // Closest ray hit ignoring ignoreObjectId (-1 = ignore nothing) and, when skipSensors is
    // true, every trigger/sensor collider. dir need not be normalized. hitFriction is the hit
    // body's combined friction (0.9 when nothing was hit). Unused outputs may be nullptr.
    bool RaycastClosestIgnoring(const glm::vec3& origin, const glm::vec3& dir, float distance,
                                int ignoreObjectId,
                                glm::vec3* hitPos = nullptr, glm::vec3* hitNormal = nullptr,
                                float* hitDistance = nullptr, int* hitObjectId = nullptr,
                                float* hitFriction = nullptr, bool skipSensors = true) const;
    // Audio helpers
    bool HasAudioSource() const;
    bool PlayAudio();
    bool StopAudio();
    bool PlayObjectAudio(int objectId);
    bool StopObjectAudio(int objectId);
    bool SetObjectAudioLoop(int objectId, bool loop);
    bool PlayObjectAudioOneShot(int objectId, const std::string& clipPath, float volumeScale = 1.0f);
    bool SetAudioLoop(bool loop);
    bool SetAudioVolume(float volume);
    // Per-frame runtime audio controls: they do NOT mark the project dirty. Pitch is a
    // playback-rate multiplier clamped to [0.05, 4] (combined with any AudioFX pitch effect);
    // volume is clamped to [0, 2].
    bool SetAudioPitch(float pitch);
    bool SetObjectAudioPitch(int objectId, float pitch);
    bool SetObjectAudioVolume(int objectId, float volume);
    // Last rendered game frame. cpuFrameMs is the unclamped wall-clock frame interval;
    // gpuFrameMs comes from the profiler GPU timer and is -1 when not available (the timer
    // only runs while the profiler records). Cheap: reads cached counters.
    void GetRenderStats(int& drawCalls, int& triangles, float& cpuFrameMs, float& gpuFrameMs) const;
    bool SetAudioClip(const std::string& path);
    bool PlayAudioOneShot(const std::string& clipPath = "", float volumeScale = 1.0f);
    // Animation helpers
    bool HasAnimation() const;
    bool PlayAnimation(bool restart = true);
    bool StopAnimation(bool resetTime = true);
    bool PauseAnimation(bool pause = true);
    bool ReverseAnimation(bool restartIfStopped = true);
    bool SetAnimationTime(float timeSeconds);
    float GetAnimationTime() const;
    bool IsAnimationPlaying() const;
    bool SetAnimationLoop(bool loop);
    bool SetAnimationPlaySpeed(float speed);
    bool SetAnimationPlayOnAwake(bool playOnAwake);
    // Blend shapes (shape keys) of a Renderer's mesh, by the name shown in the inspector. Weights
    // are percent: 0 = off, 100 = the full shape; values outside that range exaggerate or invert
    // it. A mesh split into one object per material moves as one. Like the audio controls these
    // do NOT mark the project dirty. Set returns false when the mesh has no such shape.
    int GetBlendShapeCount() const;
    std::string GetBlendShapeName(int index) const;
    float GetBlendShapeWeight(const std::string& name) const;
    bool SetBlendShapeWeight(const std::string& name, float weight);
    int GetObjectBlendShapeCount(int objectId) const;
    std::string GetObjectBlendShapeName(int objectId, int index) const;
    float GetObjectBlendShapeWeight(int objectId, const std::string& name) const;
    bool SetObjectBlendShapeWeight(int objectId, const std::string& name, float weight);
    // Settings helpers (auto-mark dirty)
    std::string GetSetting(const std::string& key, const std::string& fallback = "") const;
    void SetSetting(const std::string& key, const std::string& value);
    bool GetSettingBool(const std::string& key, bool fallback = false) const;
    void SetSettingBool(const std::string& key, bool value);
    float GetSettingFloat(const std::string& key, float fallback = 0.0f) const;
    void SetSettingFloat(const std::string& key, float value);
    glm::vec3 GetSettingVec3(const std::string& key, const glm::vec3& fallback = glm::vec3(0.0f)) const;
    void SetSettingVec3(const std::string& key, const glm::vec3& value);
    // Utility I/O helpers
    std::string HttpPost(const std::string& url, const std::string& contentType,
                         const std::string& body, const std::string& headers = "");
    int StartHttpPost(const std::string& url, const std::string& contentType,
                      const std::string& body, const std::string& headers = "",
                      bool stream = false);
    bool PollHttpPost(int requestId, std::string& outChunk, bool& outDone, bool& outSuccess);
    void CancelHttpPost(int requestId);
    int StartProcess(const std::string& command, const std::string& workingDir = "",
                     bool interactive = false);
    bool WriteProcessStdin(int processId, const std::string& data);
    bool PollProcess(int processId, std::string& outChunk, bool& outDone,
                     bool& outSuccess, int& outExitCode);
    void CancelProcess(int processId);
    std::string RunProcess(const std::string& command, const std::string& workingDir = "",
                           int timeoutMs = 15000, int* exitCode = nullptr);
    bool ReadProcessLine(int processId, std::string& outLine, int timeoutMs = 15000);
    std::string ReadFileText(const std::string& path) const;
    std::string ReadFileBase64(const std::string& path, size_t maxBytes = 16 * 1024 * 1024) const;
    bool WriteFileText(const std::string& path, const std::string& content);
    bool DeleteFile(const std::string& path);
    std::string ListFiles(const std::string& path, bool recursive = false, int maxEntries = 200) const;
    std::string SearchFiles(const std::string& root, const std::string& query, int maxResults = 50) const;
    std::string GetProgramRootPath() const;
    std::string GetPersistentDataPath(const std::string& subFolder = "") const;
    std::string GetEngineDocsRootPath() const;
    ImTextureID GetUIImageTexture(const std::string& path, int* outWidth = nullptr, int* outHeight = nullptr) const;
    // Unity-style reference slots for script inspectors (icon, name, drop highlight, picker,
    // right-click menu), the same ones the built-in components use. Editor only: they return
    // false in runtime-only builds.
    //   objectRef: "Object.ID-N" (names/legacy refs are read, written back as ids on change).
    //   requiredComponent: 0 = any SceneOBJ, 1 = must have an Audio Source.
    //   assetKind: 0 = any file, 1 = audio clip, 2 = scene, 3 = ModuOBJ (a SceneOBJ -> "Object.ID-N",
    //   or a packaged .moduobj -> its path), 4 = texture, 5 = model.
    bool DrawObjectReferenceField(const char* label, std::string& objectRef, const char* typeName,
                                  int requiredComponent = 0);
    bool DrawAssetReferenceField(const char* label, std::string& assetPath, int assetKind, const char* typeName);
    bool SaveProject();
    std::string GetSelectedFilePath() const;
    std::string GetSelectedObjectInfo() const;
    std::string GetProjectName() const;
    std::string GetCurrentSceneName() const;
    std::string GetSceneHierarchy(int maxObjects = 0) const;
    int  CreateSceneObject(const std::string& type, const std::string& name, int parentId = -1);
    bool DeleteSceneObject(int objectId);
    bool RenameSceneObject(int objectId, const std::string& name);
    bool SetSceneObjectParent(int objectId, int parentId);
    bool SetSceneObjectTransform(int objectId, const glm::vec3& position,
                                 const glm::vec3& rotationDeg, const glm::vec3& scale);
    bool SetSceneObjectEnabled(int objectId, bool enabled);
    bool AddObjectComponent(int objectId, const std::string& component);
    bool AttachObjectScript(int objectId, const std::string& scriptPath);
    // Console helper
    void AddConsoleMessage(const std::string& message, ConsoleMessageType type = ConsoleMessageType::Info);
    // Auto-binding helpers: bind once per call, optionally load stored value.
    void AutoSetting(const std::string& key, bool& value);
    void AutoSetting(const std::string& key, float& value);
    void AutoSetting(const std::string& key, int& value);
    void AutoSetting(const std::string& key, glm::vec3& value);
    void AutoSetting(const std::string& key, char* buffer, size_t bufferSize);
    void AutoSetting(const std::string& key, std::string& value);
    void SaveAutoSettings();
    // IEnum helpers
    void StartIEnum(void(*fn)(ScriptContext&, float));
    void StopIEnum(void(*fn)(ScriptContext&, float));
    void EnsureIEnum(void(*fn)(ScriptContext&, float));
    bool IsIEnumRunning(void(*fn)(ScriptContext&, float)) const;
    void StopAllIEnums();
    void MarkDirty();
    // Weather (ABI 73): mode is a WeatherMode value - 0 Clear, 1 Overcast, 2 DarkCloudy,
    // 3 Rain, 4 Thunderstorm; intensity 0..1 blends from clear toward that mode. Changes
    // the running scene's weather only: no undo, no dirty flag, not saved with the scene.
    // SetWeather also enables the scene's weather. Both return false without an engine
    // (and SetWeather for an out-of-range mode); GetWeather reports mode -1 / 0 when the
    // scene's weather is disabled.
    bool SetWeather(int mode, float intensity);
    bool GetWeather(int& mode, float& intensity) const;
    // Graphics (ABI 86): runtime-only, never saved. Keys: renderScale, vsync, targetFps, shadows (0-3),
    // shadowDistance, volumetrics, gi, bloom, lod, additionalLights. Get returns -1 for unknown key.
    float GetGraphicsOption(const std::string& key) const;
    bool SetGraphicsOption(const std::string& key, float value);
    bool ApplyGraphicsPreset(int preset); // 0 Low, 1 Balanced, 2 High
    // Screen border (ABI 91): runtime-only, never saved; in the editor it reverts to the
    // project's defaults when play stops. frames is one image/spritesheet or a ';'-separated
    // frame list. fadeSeconds < 0 uses the project's default fade. frameCount 0 = cols*rows.
    // ModuEngineScriptApi.h's ScreenBorder namespace wraps these.
    bool ScreenBorderSet(const std::string& frames, float fadeSeconds, int columns, int rows,
                         int frameCount, float fps, float scrollX, float scrollY);
    void ScreenBorderClear(float fadeSeconds);
    void ScreenBorderSetEnabled(bool enabled, float fadeSeconds);
    bool ScreenBorderIsEnabled() const;
    void ScreenBorderSetTint(float r, float g, float b, float a, float fadeSeconds);
    std::string ScreenBorderCurrent() const;
};

enum class ScriptLoadFailure {
    None,
    Unreadable,
    AbiMismatch,
    LayoutMismatch,
    NoExports
};

class ScriptRuntime {
public:
    using AbiVersionFn = int(*)();
    using LayoutSignatureFn = unsigned long long(*)();
    using BeginFn = void(*)(ScriptContext&, float);
    using SpecFn = void(*)(ScriptContext&, float);
    using TestEditorFn = void(*)(ScriptContext&, float);
    using UpdateFn = void(*)(ScriptContext&, float);
    using TickUpdateFn = void(*)(ScriptContext&, float);
    using FixedUpdateFn = void(*)(ScriptContext&, float);
    using InspectorFn = void(*)(ScriptContext&);
    using EditorRenderFn = void(*)(ScriptContext&);
    using EditorExitFn = void(*)(ScriptContext&);
    using IEnumFn = void(*)(ScriptContext&, float);
    using CollisionFn = void(*)(ScriptContext&, SceneObject*);
    using CollisionHoldDurationFn = float(*)();
    using ResetStateFn = void(*)();

    InspectorFn getInspector(const fs::path& binaryPath);
    // deltaTime is the frame time: Update(), Spec(), TestEditor() and IEnum tasks run once per
    // call with it. TickUpdate() runs tickCount times with tickDeltaTime (a fixed step, or the
    // frame time when the project's Script Tick Rate is 0).
    void tickModule(const fs::path& binaryPath, ScriptContext& ctx, float deltaTime,
                    int tickCount, float tickDeltaTime, bool runSpec, bool runTest);
    // Runs Script_FixedUpdate for an already-loaded module (no file stat). Skips objects whose
    // Begin has not run yet; tickModule loads modules and runs Begin first.
    void fixedUpdateModule(const fs::path& binaryPath, ScriptContext& ctx, float fixedDeltaTime);
    void dispatchCollision(const fs::path& binaryPath, ScriptContext& ctx,
                           SceneObject* other, PhysicsCollisionPhase phase, float deltaTime);
    void unloadAll();
    const std::string& getLastError() const { return lastError; }
    ScriptLoadFailure getLastFailure() const { return lastFailure; }
    // Editor extension hooks: load RenderEditorWindow/ExitRenderEditorWindow from a script binary.
    bool hasEditorWindow(const fs::path& binaryPath);
    void callEditorWindow(const fs::path& binaryPath, ScriptContext& ctx);
    void callExitEditorWindow(const fs::path& binaryPath, ScriptContext& ctx);

    void setCompiledScriptsRoot(const fs::path& root) { compiledScriptsRoot_ = root; }

private:
    struct Module {
        void* handle = nullptr;
        fs::path loadedPath;
        fs::file_time_type binaryWriteTime{};
        uintmax_t binarySize = 0;
        bool loadedFromShadowCopy = false;
        InspectorFn inspector = nullptr;
        BeginFn begin = nullptr;
        SpecFn spec = nullptr;
        TestEditorFn testEditor = nullptr;
        UpdateFn update = nullptr;
        TickUpdateFn tickUpdate = nullptr;
        FixedUpdateFn fixedUpdate = nullptr;
        EditorRenderFn editorRender = nullptr;
        EditorExitFn editorExit = nullptr;
        ResetStateFn resetState = nullptr;
        CollisionFn collideEnter = nullptr;
        CollisionFn collideHold = nullptr;
        CollisionFn collideExit = nullptr;
        CollisionHoldDurationFn collideHoldDuration = nullptr;
        struct CollisionHoldState {
            float elapsed = 0.0f;
            bool fired = false;
        };
        std::unordered_map<uint64_t, CollisionHoldState> collisionHoldStates;
        std::unordered_set<int> beginCalledObjects;
    };
    Module* getModule(const fs::path& binaryPath);
    std::unordered_map<std::string, Module> loaded;
    std::string lastError;
    ScriptLoadFailure lastFailure = ScriptLoadFailure::None;
    fs::path compiledScriptsRoot_;
};

// Lightweight coroutine-style helpers (opt-in and no-ops unless used by scripts).
#ifndef IEnum
#define IEnum
#endif

#ifndef IEnum_Start
#define IEnum_Start(fn) ctx.StartIEnum(fn)
#endif
#ifndef IEnum_Stop
#define IEnum_Stop(fn) ctx.StopIEnum(fn)
#endif
#ifndef IEnum_Ensure
#define IEnum_Ensure(fn) ctx.EnsureIEnum(fn)
#endif

#undef MODULARITY_SCRIPT_API
