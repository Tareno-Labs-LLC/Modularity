#pragma once

#include "NetworkBackend.h"
#include "NetworkSerializer.h"
#include "../ModuObj.h"

#include <array>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace Net {

struct SceneBridge {
    std::vector<SceneObject>* sceneObjects = nullptr;
    int* nextObjectId = nullptr;
    std::function<const ModuObj::Asset*(const std::string& assetId, std::string& outError)> resolveAsset;
    std::function<void(int sceneObjectId)> syncLocalTransform;

    bool valid() const { return sceneObjects && nextObjectId && resolveAsset; }
};

struct NetworkObject {
    NetworkId networkId = kInvalidNetworkId;
    PlayerId owner = kInvalidPlayerId;
    std::string assetId;
    std::string instanceId;
    int rootSceneObjectId = -1;
    bool spawned = false;
    bool hasAuthority = false;
};

using RpcHandler = std::function<void(PlayerId sender, Reader& payload)>;

class NetworkSession {
public:
    NetworkSession();
    ~NetworkSession();

    bool start(const SessionConfig& config, const SceneBridge& bridge);

    bool startWithBackend(const SessionConfig& config,
                          const SceneBridge& bridge,
                          std::unique_ptr<NetworkBackend> backend);
    void shutdown();
    void tick(float deltaSeconds);

    bool isOffline() const { return offline; }
    const char* backendName() const;

    bool connect();
    void disconnect();
    bool reconnect();
    ConnectionState state() const;
    int pingMs() const;
    const std::string& region() const;
    const NetworkError& lastError() const { return error; }

    bool joinLobby();
    bool refreshRoomList();
    const std::vector<RoomInfo>& roomList() const;
    bool createRoom(const std::string& name, const RoomOptions& options);
    bool joinRoom(const std::string& name);
    bool joinOrCreateRoom(const std::string& name, const RoomOptions& options);
    bool joinRandomRoom();
    bool leaveRoom();
    bool inRoom() const { return state() == ConnectionState::InRoom; }

    const std::vector<NetworkPlayer>& players() const;
    PlayerId localPlayerId() const;
    PlayerId hostPlayerId() const;
    bool isHost() const;
    bool setNickname(const std::string& nickname);
    bool setPlayerProperty(const std::string& key, const std::string& value);
    bool setRoomProperty(const std::string& key, const std::string& value);

    NetworkId spawn(const std::string& assetId,
                    const float position[3] = nullptr,
                    const float rotation[3] = nullptr,
                    const float scale[3] = nullptr,
                    NetworkId parent = kInvalidNetworkId,
                    bool spawnDisabled = false);

    bool despawn(NetworkId networkId);

    bool transferOwnership(NetworkId networkId, PlayerId newOwner);

    void setSyncSettings(NetworkId networkId, const SyncSettings& settings);
    const SyncSettings* syncSettings(NetworkId networkId) const;

    size_t bufferedSnapshotCount(NetworkId networkId) const;

    // Avatar pose channel. Keyed by player rather than by network object, because
    // transform sync moves one transform per object and a rig needs several moving
    // independently - see the block comment in NetworkTypes.h.
    //
    // Setting a slot marks it live; it streams to the room at serializationRateHz
    // for as long as it stays set. Poses are sent unreliably: a dropped one is
    // replaced by the next in ~50ms, and re-sending a stale head position is worse
    // than missing it.
    void setLocalAvatarPose(int slot, const float position[3], const float rotationXyzw[4]);
    void clearLocalAvatarPose(int slot);

    // Latest pose received for a player, or the local one for the local player id.
    // Returns false for an unknown player, an out-of-range slot, or a slot that has
    // never been set - callers should treat that as "not tracked" rather than zero.
    bool avatarPose(PlayerId player, int slot, AvatarPose& out) const;
    void clearAvatarPoses(PlayerId player);

    const BandwidthStats& bandwidth() const { return stats; }
    void resetBandwidthStats() { stats = BandwidthStats{}; }

    double now() const { return clock; }

    const NetworkObject* findObject(NetworkId networkId) const;
    NetworkId findNetworkIdForSceneObject(int sceneObjectId) const;
    std::vector<NetworkId> allObjects() const;
    bool hasAuthority(NetworkId networkId) const;

    // Script events: named string payloads sent through the RPC channel as "ev:<name>" and
    // queued in an inbox the receiving script polls (Net.SendEvent / Net.PopEvent). Kept as
    // strings so the script ABI does not depend on the Writer/Reader types.
    struct ScriptEvent {
        std::string name;
        PlayerId sender = kInvalidPlayerId;
        std::string payload;
    };
    bool sendScriptEvent(const std::string& name,
                         const std::string& payload,
                         RpcTarget target,
                         SendMode mode,
                         PlayerId targetPlayer = kInvalidPlayerId);
    // Removes and returns the oldest queued event with this name. False when none is waiting.
    bool popScriptEvent(const std::string& name, ScriptEvent& out);

    void registerRpc(const std::string& name, RpcHandler handler);
    void unregisterRpc(const std::string& name);
    bool callRpc(const std::string& name,
                 const Writer& args,
                 RpcTarget target,
                 SendMode mode = SendMode::Reliable,
                 PlayerId targetPlayer = kInvalidPlayerId);

    std::function<void(ConnectionState)> onStateChanged;
    std::function<void(const NetworkError&)> onError;
    std::function<void(const NetworkPlayer&)> onPlayerJoined;
    std::function<void(PlayerId)> onPlayerLeft;
    std::function<void(NetworkId)> onObjectSpawned;
    std::function<void(NetworkId)> onObjectDespawned;
    // Asked when a networked object is about to be removed. Returns how many seconds the
    // object should stay on screen first (so a despawn effect can play), or 0 to remove
    // it at once. The session keeps the scene objects until that time has passed.
    std::function<float(NetworkId, const std::string& instanceId)> despawnEffectDuration;
    // Instance id of a spawned object's scene objects (empty if unknown).
    std::string instanceIdOf(NetworkId id) const;
    std::function<void(NetworkId, PlayerId)> onOwnershipChanged;

    std::function<void(LogLevel, const std::string&)> onLog;

    std::string describeConfig() const;

private:
    void wireCallbacks();
    void handleEvent(PlayerId sender, uint8_t code, const std::vector<uint8_t>& payload);
    void applySpawn(const SpawnRequest& request, bool local);
    void applyDespawn(NetworkId networkId, bool allowEffect = true);
    // Removes objects whose despawn effect has finished playing.
    void processDyingObjects();
    struct DyingObject {
        NetworkId id = kInvalidNetworkId;
        std::string instanceId;
        double endTime = 0.0;
    };
    std::vector<DyingObject> dyingObjects;
    NetworkId allocateNetworkId();
    void fail(ErrorCode code, const std::string& message);
    void log(LogLevel level, const std::string& message) const;

    void sendOwnedTransforms(float deltaSeconds);
    // Reliable, one-recipient copy of every owned object's current transform. A player who
    // joins late only ever sees the spawn packet (the position at spawn time) and then
    // nothing from a stationary object, so it would sit at a stale spot until it moved.
    void sendTransformsTo(PlayerId player);
    void sendAvatarPoses();
    void handleAvatarPose(PlayerId sender, Reader& reader);
    void applyRemoteTransforms(float deltaSeconds);
    void handleStateSync(PlayerId sender, Reader& reader);
    SceneObject* findSceneObject(int sceneObjectId);

    struct SyncState {
        SyncSettings settings;
        double lastSendTime = -1.0;
        bool hasLastSent = false;
        float lastSentPosition[3] = {0.0f, 0.0f, 0.0f};
        float lastSentRotation[3] = {0.0f, 0.0f, 0.0f};
        float lastSentScale[3] = {1.0f, 1.0f, 1.0f};
        std::vector<TransformSnapshot> snapshots;
        // Where playback is up to on the SENDER's clock. It advances with the receiver's
        // own frame time, so motion is continuous between packets instead of stepping
        // once per packet.
        double playbackTime = 0.0;
        bool playbackValid = false;
        // Newest packet playback had been given when it last ran. Playback sitting on it
        // means the buffer ran dry (the sender was idle), which matters when the next
        // packet arrives.
        double lastNewestTimestamp = -1.0;
        // Last time a packet really went out, so a still object keeps sending the
        // occasional keepalive instead of going silent for good.
        double lastPacketTime = -1.0;
    };
    std::unordered_map<NetworkId, SyncState> syncStates;

    // Local slots are the source for outgoing packets; remote ones are the latest
    // received per player. Both are fixed-size so a player costs a known amount and
    // a bad slot index cannot reach past the end.
    std::array<AvatarPose, kAvatarSlotCount> localAvatar{};
    bool localAvatarLive = false;
    double lastAvatarSendTime = -1.0;
    std::unordered_map<PlayerId, std::array<AvatarPose, kAvatarSlotCount>> remoteAvatars;

    BandwidthStats stats;
    double clock = 0.0;
    double budgetWindowStart = 0.0;
    uint64_t budgetWindowBytes = 0;

    // Active calls retain their backend if a callback shuts down/restarts the session.
    std::shared_ptr<NetworkBackend> backend;
    uint64_t backendGeneration = 0;
    SessionConfig config;
    SceneBridge scene;
    NetworkError error;
    bool offline = false;
    bool running = false;

    NetworkId nextLocalNetworkId = 0;

    std::unordered_map<NetworkId, NetworkObject> objects;
    std::unordered_map<std::string, RpcHandler> rpcHandlers;
    std::deque<ScriptEvent> scriptEvents;
};

}  // namespace Net
