#include "NetworkSession.h"

#include "SceneAssetBinding.h"

#include <algorithm>
#include <cmath>

namespace Net {
namespace {

constexpr int kPlayerShift = 20;
constexpr NetworkId kPerPlayerCapacity = 1u << kPlayerShift;

NetworkId FirstIdForPlayer(PlayerId player) {
    if (player <= 0) return 1;
    return static_cast<NetworkId>(player) * kPerPlayerCapacity + 1;
}

}  // namespace

NetworkSession::NetworkSession() = default;

NetworkSession::~NetworkSession() { shutdown(); }

bool NetworkSession::start(const SessionConfig& cfg, const SceneBridge& bridge) {
    const bool wantOffline =
        cfg.offlineMode || !IsPhotonBackendAvailable() || cfg.appId.empty();
    std::unique_ptr<NetworkBackend> chosen =
        wantOffline ? CreateLoopbackBackend() : CreatePhotonBackend();
    if (!chosen) chosen = CreateLoopbackBackend();

    if (!startWithBackend(cfg, bridge, std::move(chosen))) return false;
    offline = wantOffline;
    if (wantOffline && !cfg.offlineMode) {
        if (!IsPhotonBackendAvailable()) {
            log(LogLevel::Warning,
                "[Network] This build has no Photon backend (no Photon SDK for this platform was "
                "found at build time). Running OFFLINE: other instances will not see this one. "
                "Install the photon.realtime-sdk package for this platform and rebuild.");
        } else {
            log(LogLevel::Warning,
                "[Network] No Photon App ID configured. Running OFFLINE: other instances will "
                "not see this one.");
        }
    }
    return true;
}

bool NetworkSession::startWithBackend(const SessionConfig& cfg,
                                      const SceneBridge& bridge,
                                      std::unique_ptr<NetworkBackend> injected) {
    shutdown();

    config = cfg;
    scene = bridge;
    error = NetworkError{};

    if (!scene.valid()) {
        fail(ErrorCode::OperationFailed, "Networking started without a valid scene bridge.");
        return false;
    }
    if (!injected) {
        fail(ErrorCode::BackendUnavailable, "No networking backend supplied.");
        return false;
    }
    backend = std::move(injected);
    offline = (std::string(backend->name()) == "Offline");

    const auto activeBackend = backend;
    const uint64_t generation = backendGeneration;
    BackendCallbacks callbacks;
    callbacks.onStateChanged = [this, generation](ConnectionState s) {
        if (generation != backendGeneration) return;
        LogLevel level = LogLevel::Info;
        if (s == ConnectionState::InRoom || s == ConnectionState::ConnectedToMaster) {
            level = LogLevel::Success;
        } else if (s == ConnectionState::Failed) {
            level = LogLevel::Error;
        } else if (s == ConnectionState::Disconnected) {
            level = LogLevel::Warning;
        }
        log(level, std::string("[Network] State: ") + ToString(s));
        if (generation != backendGeneration) return;
        if (onStateChanged) onStateChanged(s);
    };
    callbacks.onError = [this, generation](const NetworkError& e) {
        if (generation != backendGeneration) return;
        error = e;
        std::string text = std::string("[Network] ") + ToString(e.code);
        if (!e.message.empty()) text += ": " + e.message;
        if (e.nativeCode != 0) text += " (backend code " + std::to_string(e.nativeCode) + ")";
        log(LogLevel::Error, text);
        if (generation != backendGeneration) return;
        if (onError) onError(e);
    };
    callbacks.onPlayerJoined = [this, generation](const NetworkPlayer& p) {
        if (generation != backendGeneration) return;
        std::string who = p.nickname.empty() ? ("player " + std::to_string(p.id)) : p.nickname;
        log(LogLevel::Success, "[Network] " + who + " joined (id " + std::to_string(p.id) + ")" +
                               (p.isLocal ? " [local]" : "") + (p.isHost ? " [host]" : ""));

        // Yeah, uh, I forgot to add this LMFAO.
        if (generation != backendGeneration) return;
        if (!p.isLocal) sendTransformsTo(p.id);
        if (generation != backendGeneration) return;
        if (onPlayerJoined) onPlayerJoined(p);
    };
    callbacks.onPlayerLeft = [this, generation](PlayerId id) {
        if (generation != backendGeneration) return;
        if (config.despawnObjectsOnOwnerLeave) {
            // Everything the leaver spawned goes with them (avatars, mostly). Every
            // client runs this on its own, so nothing needs to be sent. Their cached spawn
            // events are dropped by the room, so later joiners never see them either.
            const auto ids = allObjects();
            for (NetworkId objectId : ids) {
                auto it = objects.find(objectId);
                if (it == objects.end() || it->second.owner != id) continue;
                applyDespawn(objectId);
                if (generation != backendGeneration) return;
            }
        } else if (isHost()) {
            const auto ids = allObjects();
            for (NetworkId objectId : ids) {
                auto it = objects.find(objectId);
                if (it == objects.end() || it->second.owner != id) continue;
                const PlayerId owner = hostPlayerId();
                it->second.owner = owner;
                it->second.hasAuthority = true;
                if (onOwnershipChanged) onOwnershipChanged(objectId, owner);
                if (generation != backendGeneration) return;
            }
        }
        remoteAvatars.erase(id);
        log(LogLevel::Warning, "[Network] Player " + std::to_string(id) + " left the room.");
        if (generation != backendGeneration) return;
        if (onPlayerLeft) onPlayerLeft(id);
    };
    callbacks.onJoinedRoom = [this, generation](const std::string& roomName) {
        if (generation != backendGeneration) return;
        nextLocalNetworkId = FirstIdForPlayer(backend->localPlayerId());
        log(LogLevel::Success,
            "[Network] Joined room \"" + roomName + "\" as player " +
            std::to_string(backend->localPlayerId()) +
            (backend->isHost() ? " (host)" : "") +
            " via " + backend->name() +
            (region().empty() ? "" : " [" + region() + "]"));
    };
    callbacks.onLeftRoom = [this, generation]() {
        if (generation != backendGeneration) return;
        log(LogLevel::Info, "[Network] Left the room; releasing " +
                            std::to_string(objects.size()) + " networked object(s).");
        if (generation != backendGeneration) return;
        std::vector<NetworkId> ids;
        ids.reserve(objects.size());
        for (const auto& entry : objects) ids.push_back(entry.first);
        for (NetworkId id : ids) {
            applyDespawn(id, false);
            if (generation != backendGeneration) return;
        }
        objects.clear();
        remoteAvatars.clear();
        lastAvatarSendTime = -1.0;
    };
    callbacks.onHostChanged = [this, generation](PlayerId newHost) {
        if (generation != backendGeneration) return;
        log(LogLevel::Info, "[Network] Host is now player " + std::to_string(newHost) +
                            (newHost == localPlayerId() ? " (this client)" : ""));
    };
    callbacks.onEvent = [this, generation](PlayerId sender, uint8_t code, const std::vector<uint8_t>& payload) {
        if (generation != backendGeneration) return;
        handleEvent(sender, code, payload);
    };

    const bool initialized = activeBackend->initialize(config, callbacks);
    if (generation != backendGeneration) return false;
    if (!initialized) {
        fail(ErrorCode::OperationFailed, "Backend failed to initialize.");
        if (generation == backendGeneration) backend.reset();
        return false;
    }

    nextLocalNetworkId = FirstIdForPlayer(backend->localPlayerId());
    running = true;
    log(LogLevel::Info, "[Network] Session started: " + describeConfig());
    return generation == backendGeneration;
}

void NetworkSession::shutdown() {
    ++backendGeneration; // Reject callbacks still queued by the previous session.
    auto previousBackend = std::move(backend);
    if (previousBackend) previousBackend->shutdown();
    objects.clear();
    dyingObjects.clear();
    syncStates.clear();
    rpcHandlers.clear();
    localAvatar = {};
    localAvatarLive = false;
    lastAvatarSendTime = -1.0;
    remoteAvatars.clear();
    stats = BandwidthStats{};
    clock = 0.0;
    budgetWindowStart = 0.0;
    budgetWindowBytes = 0;
    running = false;
    offline = false;
    nextLocalNetworkId = 0;
}

void NetworkSession::tick(float deltaSeconds) {
    const auto activeBackend = backend;
    const uint64_t generation = backendGeneration;
    if (!activeBackend) return;

    clock += deltaSeconds;

    if (clock - budgetWindowStart >= 1.0) {
        budgetWindowStart = clock;
        budgetWindowBytes = 0;
    }

    activeBackend->tick(deltaSeconds);
    if (generation != backendGeneration) return;

    if (inRoom()) {
        sendOwnedTransforms(deltaSeconds);
        sendAvatarPoses();
    }
    processDyingObjects();
    applyRemoteTransforms(deltaSeconds);
}

void NetworkSession::sendTransformsTo(PlayerId player) { // About time I added this one!
    const auto activeBackend = backend;
    const uint64_t generation = backendGeneration;
    if (!activeBackend || !scene.valid() || !inRoom() || player == kInvalidPlayerId) return;

    for (auto& entry : objects) {
        const NetworkObject& object = entry.second;
        if (!object.hasAuthority || object.rootSceneObjectId < 0) continue;

        const SceneObject* obj = findSceneObject(object.rootSceneObjectId);
        if (!obj) continue;
        const SyncSettings& settings = syncStates[entry.first].settings;
        if (!settings.syncPosition && !settings.syncRotation && !settings.syncScale) continue;

        Writer writer;
        writer.writeNetworkId(entry.first);
        writer.writeDouble(clock);
        uint8_t mask = 0;
        if (settings.syncPosition) mask |= 0x1;
        if (settings.syncRotation) mask |= 0x2;
        if (settings.syncScale) mask |= 0x4;
        writer.writeUInt8(mask);
        if (settings.syncPosition) {
            const float position[3] = {obj->position.x, obj->position.y, obj->position.z};
            writer.writeVec3(position);
        }
        if (settings.syncRotation) {
            const float rotation[3] = {obj->rotation.x, obj->rotation.y, obj->rotation.z};
            writer.writeVec3(rotation);
        }
        if (settings.syncScale) {
            const float scaleValues[3] = {obj->scale.x, obj->scale.y, obj->scale.z};
            writer.writeVec3(scaleValues);
        }

        activeBackend->sendEvent(EventCode::kStateSync, writer.data(),
                                 RpcTarget::Target, SendMode::Reliable, player);
        if (generation != backendGeneration) return;
    }
}

void NetworkSession::setSyncSettings(NetworkId networkId, const SyncSettings& settings) {
    syncStates[networkId].settings = settings;
}

const SyncSettings* NetworkSession::syncSettings(NetworkId networkId) const {
    auto it = syncStates.find(networkId);
    return it == syncStates.end() ? nullptr : &it->second.settings;
}

size_t NetworkSession::bufferedSnapshotCount(NetworkId networkId) const {
    auto it = syncStates.find(networkId);
    return it == syncStates.end() ? 0 : it->second.snapshots.size();
}

SceneObject* NetworkSession::findSceneObject(int sceneObjectId) {
    if (!scene.sceneObjects || sceneObjectId < 0) return nullptr;
    for (SceneObject& obj : *scene.sceneObjects) {
        if (obj.id == sceneObjectId) return &obj;
    }
    return nullptr;
}

void NetworkSession::sendOwnedTransforms(float) {
    const auto activeBackend = backend;
    const uint64_t generation = backendGeneration;
    if (!scene.valid()) return;

    for (auto& entry : objects) {
        NetworkObject& object = entry.second;
        if (!object.hasAuthority || object.rootSceneObjectId < 0) continue;

        SyncState& sync = syncStates[entry.first];
        const SyncSettings& settings = sync.settings;
        if (!settings.syncPosition && !settings.syncRotation &&
            !settings.syncScale && !settings.syncVelocity) {
            continue;
        }

        const int rate = settings.sendRateHz > 0 ? settings.sendRateHz
                                                 : std::max(1, config.serializationRateHz);
        const double interval = 1.0 / static_cast<double>(rate);
        if (sync.lastSendTime >= 0.0 && (clock - sync.lastSendTime) < interval) {
            continue;
        }

        const SceneObject* obj = findSceneObject(object.rootSceneObjectId);
        if (!obj) continue;

        const float position[3] = {obj->position.x, obj->position.y, obj->position.z};
        const float rotation[3] = {obj->rotation.x, obj->rotation.y, obj->rotation.z};
        const float scaleValues[3] = {obj->scale.x, obj->scale.y, obj->scale.z};

        if (sync.hasLastSent) {
            auto within = [](const float* a, const float* b, float threshold) {
                if (threshold <= 0.0f) return false;
                for (int i = 0; i < 3; ++i) {
                    if (std::fabs(a[i] - b[i]) > threshold) return false;
                }
                return true;
            };
            const bool positionStill =
                !settings.syncPosition || within(position, sync.lastSentPosition, settings.positionThreshold);
            const bool rotationStill =
                !settings.syncRotation || within(rotation, sync.lastSentRotation, settings.rotationThreshold);
            const bool scaleStill =
                !settings.syncScale || within(scaleValues, sync.lastSentScale, settings.scaleThreshold);
            // Keepalive: unreliable packets get lost and late joiners miss the earlier ones,
            // so an object that has stopped moving still re-sends about twice a second.
            constexpr double kKeepAliveSeconds = 0.5;
            const bool keepAliveDue = sync.lastPacketTime < 0.0 ||
                                      (clock - sync.lastPacketTime) >= kKeepAliveSeconds;
            if (positionStill && rotationStill && scaleStill && !keepAliveDue) {
                ++stats.sendsSkippedByThreshold;
                sync.lastSendTime = clock;
                continue;
            }
        }

        Writer writer;
        writer.writeNetworkId(entry.first);
        writer.writeDouble(clock);
        uint8_t mask = 0;
        if (settings.syncPosition) mask |= 0x1;
        if (settings.syncRotation) mask |= 0x2;
        if (settings.syncScale) mask |= 0x4;
        if (settings.syncVelocity) mask |= 0x8;
        writer.writeUInt8(mask);
        if (settings.syncPosition) writer.writeVec3(position);
        if (settings.syncRotation) writer.writeVec3(rotation);
        if (settings.syncScale) writer.writeVec3(scaleValues);
        if (settings.syncVelocity) {
            float velocity[3] = {0.0f, 0.0f, 0.0f};
            if (sync.hasLastSent && sync.lastSendTime >= 0.0) {
                const double dt = clock - sync.lastSendTime;
                if (dt > 1e-6) {
                    for (int i = 0; i < 3; ++i) {
                        velocity[i] = static_cast<float>((position[i] - sync.lastSentPosition[i]) / dt);
                    }
                }
            }
            writer.writeVec3(velocity);
        }

        const size_t packetBytes = writer.size();
        if (config.maxOutboundBytesPerSecond > 0 &&
            budgetWindowBytes + packetBytes >
                static_cast<uint64_t>(config.maxOutboundBytesPerSecond)) {
            ++stats.sendsSkippedByBudget;
            continue;
        }

        if (activeBackend->sendEvent(EventCode::kStateSync, writer.data(),
                               RpcTarget::Others, SendMode::Unreliable)) {
            if (generation != backendGeneration) return;
            budgetWindowBytes += packetBytes;
            stats.bytesSent += packetBytes;
            ++stats.packetsSent;
        }

        if (generation != backendGeneration) return;
        sync.lastSendTime = clock;
        sync.lastPacketTime = clock;
        sync.hasLastSent = true;
        std::copy(position, position + 3, sync.lastSentPosition);
        std::copy(rotation, rotation + 3, sync.lastSentRotation);
        std::copy(scaleValues, scaleValues + 3, sync.lastSentScale);
    }
}


void NetworkSession::setLocalAvatarPose(int slot, const float position[3], const float rotationXyzw[4]) {
    if (slot < 0 || slot >= kAvatarSlotCount) return;
    AvatarPose& pose = localAvatar[static_cast<size_t>(slot)];
    pose.valid = true;
    pose.timestamp = clock;
    if (position) std::copy(position, position + 3, pose.position);
    if (rotationXyzw) std::copy(rotationXyzw, rotationXyzw + 4, pose.rotation);
    localAvatarLive = true;
}

void NetworkSession::clearLocalAvatarPose(int slot) {
    if (slot < 0 || slot >= kAvatarSlotCount) return;
    localAvatar[static_cast<size_t>(slot)] = AvatarPose{};
    localAvatarLive = false;
    for (const AvatarPose& pose : localAvatar) {
        if (pose.valid) {
            localAvatarLive = true;
            break;
        }
    }
}

bool NetworkSession::avatarPose(PlayerId player, int slot, AvatarPose& out) const {
    if (slot < 0 || slot >= kAvatarSlotCount) return false;

    // The local player reads back what it set this frame rather than waiting for a
    // round trip, so a rig can drive itself and remote copies through one code path.
    if (player == localPlayerId()) {
        const AvatarPose& pose = localAvatar[static_cast<size_t>(slot)];
        if (!pose.valid) return false;
        out = pose;
        return true;
    }

    auto it = remoteAvatars.find(player);
    if (it == remoteAvatars.end()) return false;
    const AvatarPose& pose = it->second[static_cast<size_t>(slot)];
    if (!pose.valid) return false;
    out = pose;
    return true;
}

void NetworkSession::clearAvatarPoses(PlayerId player) {
    remoteAvatars.erase(player);
}

void NetworkSession::sendAvatarPoses() {
    const auto activeBackend = backend;
    const uint64_t generation = backendGeneration;
    if (!backend || !localAvatarLive) return;

    const int rate = std::max(1, config.serializationRateHz);
    const double interval = 1.0 / static_cast<double>(rate);
    if (lastAvatarSendTime >= 0.0 && (clock - lastAvatarSendTime) < interval) return;

    // One packet carries every live slot: the parts of a rig are only meaningful
    // together, and splitting them would let a head and its hands arrive a frame
    // apart. A bitmask keeps absent slots off the wire entirely.
    uint8_t mask = 0;
    for (int slot = 0; slot < kAvatarSlotCount; ++slot) {
        if (localAvatar[static_cast<size_t>(slot)].valid) mask |= static_cast<uint8_t>(1u << slot);
    }
    if (mask == 0) {
        localAvatarLive = false;
        return;
    }

    Writer writer;
    writer.writeDouble(clock);
    writer.writeUInt8(mask);
    for (int slot = 0; slot < kAvatarSlotCount; ++slot) {
        const AvatarPose& pose = localAvatar[static_cast<size_t>(slot)];
        if (!pose.valid) continue;
        writer.writeVec3(pose.position);
        writer.writeQuat(pose.rotation);
    }

    const size_t packetBytes = writer.size();
    if (config.maxOutboundBytesPerSecond > 0 &&
        budgetWindowBytes + packetBytes >
            static_cast<uint64_t>(config.maxOutboundBytesPerSecond)) {
        ++stats.sendsSkippedByBudget;
        return;
    }

    if (activeBackend->sendEvent(EventCode::kAvatarPose, writer.data(),
                           RpcTarget::Others, SendMode::Unreliable)) {
        if (generation != backendGeneration) return;
        budgetWindowBytes += packetBytes;
        stats.bytesSent += packetBytes;
        ++stats.packetsSent;
    }
    if (generation == backendGeneration) lastAvatarSendTime = clock;
}

void NetworkSession::handleAvatarPose(PlayerId sender, Reader& reader) {
    const double timestamp = reader.readDouble();
    const uint8_t mask = reader.readUInt8();
    if (reader.failed()) {
        fail(ErrorCode::OperationFailed, "Malformed avatar pose packet ignored.");
        return;
    }

    // Decode into a local copy first. A packet that runs out part-way would
    // otherwise leave a rig with some slots from this frame and some from the last,
    // which reads as a hand detaching from its arm.
    std::array<AvatarPose, kAvatarSlotCount> decoded{};
    for (int slot = 0; slot < kAvatarSlotCount; ++slot) {
        if ((mask & (1u << slot)) == 0) continue;
        AvatarPose& pose = decoded[static_cast<size_t>(slot)];
        reader.readVec3(pose.position);
        reader.readQuat(pose.rotation);
        pose.timestamp = timestamp;
        pose.valid = true;
    }
    if (reader.failed()) {
        fail(ErrorCode::OperationFailed, "Truncated avatar pose packet ignored.");
        return;
    }

    // Slots absent from this packet keep their previous value rather than being
    // cleared: a sender that stops streaming its hands (controllers put down) should
    // not make them snap to the origin.
    auto& slots = remoteAvatars[sender];
    for (int slot = 0; slot < kAvatarSlotCount; ++slot) {
        if ((mask & (1u << slot)) == 0) continue;
        slots[static_cast<size_t>(slot)] = decoded[static_cast<size_t>(slot)];
    }
}
void NetworkSession::handleStateSync(PlayerId, Reader& reader) {
    const NetworkId networkId = reader.readNetworkId();
    const double timestamp = reader.readDouble();
    const uint8_t mask = reader.readUInt8();

    TransformSnapshot snapshot;
    snapshot.timestamp = timestamp;
    if (mask & 0x1) { reader.readVec3(snapshot.position); snapshot.hasPosition = true; }
    if (mask & 0x2) { reader.readVec3(snapshot.rotation); snapshot.hasRotation = true; }
    if (mask & 0x4) { reader.readVec3(snapshot.scale);    snapshot.hasScale = true; }
    if (mask & 0x8) { reader.readVec3(snapshot.velocity); snapshot.hasVelocity = true; }
    if (reader.failed()) {
        fail(ErrorCode::OperationFailed, "Malformed state-sync packet ignored.");
        return;
    }

    auto objectIt = objects.find(networkId);
    if (objectIt == objects.end()) return;
    if (objectIt->second.hasAuthority) return;

    SyncState& sync = syncStates[networkId];

    if (!sync.snapshots.empty() && timestamp <= sync.snapshots.back().timestamp) {
        return;
    }
    sync.snapshots.push_back(snapshot);

    constexpr size_t kMaxSnapshots = 32;
    if (sync.snapshots.size() > kMaxSnapshots) {
        sync.snapshots.erase(sync.snapshots.begin(),
                             sync.snapshots.begin() +
                                 static_cast<std::ptrdiff_t>(sync.snapshots.size() - kMaxSnapshots));
    }
}

void NetworkSession::applyRemoteTransforms(float deltaSeconds) {
    if (!scene.valid()) return;

    for (auto& entry : objects) {
        NetworkObject& object = entry.second;
        if (object.hasAuthority || object.rootSceneObjectId < 0) continue;

        auto syncIt = syncStates.find(entry.first);
        if (syncIt == syncStates.end() || syncIt->second.snapshots.empty()) continue;
        SyncState& sync = syncIt->second;
        const SyncSettings& settings = sync.settings;

        SceneObject* obj = findSceneObject(object.rootSceneObjectId);
        if (!obj) continue;

        const TransformSnapshot& newest = sync.snapshots.back();

        auto assign = [&](const TransformSnapshot& s) {
            if (settings.syncPosition && s.hasPosition) {
                obj->position = glm::vec3(s.position[0], s.position[1], s.position[2]);
            }
            if (settings.syncRotation && s.hasRotation) {
                obj->rotation = glm::vec3(s.rotation[0], s.rotation[1], s.rotation[2]);
            }
            if (settings.syncScale && s.hasScale) {
                obj->scale = glm::vec3(s.scale[0], s.scale[1], s.scale[2]);
            }
            if (scene.syncLocalTransform) scene.syncLocalTransform(obj->id); // There we go, pretty much done here!
        };

        if (settings.mode == SyncMode::Snapshot) {
            assign(newest);
            if (sync.snapshots.size() > 1) {
                sync.snapshots.erase(sync.snapshots.begin(),
                                     sync.snapshots.end() - 1);
            }
            continue;
        }

        // Interpolate against a playback clock that runs on the receiver's frame time.
        // Deriving the render time from the newest packet alone (newest - delay) only
        // changes when a packet lands, so the object sat still between packets and
        // jumped at the send rate - visible as stutter on a moving player. The delay
        // is kept at least 1.5 send intervals so there is always a packet ahead to
        // blend toward.
        const double sendRate = static_cast<double>(
            settings.sendRateHz > 0 ? settings.sendRateHz : std::max(1, config.serializationRateHz));
        const double delay = std::max(static_cast<double>(settings.interpolationDelay), 1.5 / sendRate);
        const double target = newest.timestamp - delay;

        // A fresh packet after the buffer ran dry (the sender stood still, then moved):
        // playback is parked on the old newest packet, so easing toward the new target
        // would crawl through the gap and the body would trail the hands for a second.
        // Jump the clock to the target instead; the blend between the last idle packet
        // and the new one keeps it continuous.
        const bool newPacket = newest.timestamp > sync.lastNewestTimestamp;
        const bool wasStarved = sync.playbackValid && sync.lastNewestTimestamp >= 0.0 && sync.playbackTime >= sync.lastNewestTimestamp - 1e-4;
        sync.lastNewestTimestamp = newest.timestamp;
        if (!sync.playbackValid || (newPacket && wasStarved) ||
            std::fabs(target - sync.playbackTime) > 0.5) {
            // First packet, or playback fell far behind or ahead (a stall, or the sender
            // restarted its clock): resynchronise instead of steering across the gap.
            sync.playbackTime = target;
            sync.playbackValid = true;
        } else {
            sync.playbackTime += static_cast<double>(deltaSeconds);
            // Ease toward the target so a drifting clock converges without visible speed-ups.
            sync.playbackTime += (target - sync.playbackTime) *
                                 std::min(1.0, static_cast<double>(deltaSeconds) * 0.5);
        }
        sync.playbackTime = std::min(sync.playbackTime, newest.timestamp);
        const double renderTime = sync.playbackTime;

        const TransformSnapshot* older = nullptr;
        const TransformSnapshot* newer = nullptr;
        for (size_t i = 0; i + 1 < sync.snapshots.size(); ++i) {
            if (sync.snapshots[i].timestamp <= renderTime &&
                sync.snapshots[i + 1].timestamp >= renderTime) {
                older = &sync.snapshots[i];
                newer = &sync.snapshots[i + 1];
                break;
            }
        }

        if (older && newer) {
            const double span = newer->timestamp - older->timestamp;
            const float t = (span > 1e-9)
                ? static_cast<float>((renderTime - older->timestamp) / span)
                : 1.0f;
            TransformSnapshot blended = *newer;
            auto lerp3 = [t](const float* a, const float* b, float* out) {
                for (int i = 0; i < 3; ++i) out[i] = a[i] + (b[i] - a[i]) * t;
            };
            if (older->hasPosition && newer->hasPosition) lerp3(older->position, newer->position, blended.position);
            if (older->hasRotation && newer->hasRotation) {
                // Euler degrees wrap at +-180: blend along the shortest arc so a body
                // turning through the seam does not spin the long way round.
                for (int i = 0; i < 3; ++i) {
                    float delta = newer->rotation[i] - older->rotation[i];
                    while (delta > 180.0f) delta -= 360.0f;
                    while (delta < -180.0f) delta += 360.0f;
                    blended.rotation[i] = older->rotation[i] + delta * t;
                }
            }
            if (older->hasScale && newer->hasScale)       lerp3(older->scale, newer->scale, blended.scale);
            assign(blended);
        } else if (settings.mode == SyncMode::Extrapolate && newest.hasVelocity) {
            const double ahead = std::min(static_cast<double>(settings.maxExtrapolation),
                                          std::max(0.0, renderTime - newest.timestamp));
            TransformSnapshot projected = newest;
            for (int i = 0; i < 3; ++i) {
                projected.position[i] = newest.position[i] +
                                        newest.velocity[i] * static_cast<float>(ahead);
            }
            assign(projected);
        } else {
            assign(newest);
        }

        size_t keepFrom = 0;
        for (size_t i = 0; i + 1 < sync.snapshots.size(); ++i) {
            if (sync.snapshots[i + 1].timestamp < renderTime) keepFrom = i + 1;
        }
        if (keepFrom > 0) {
            sync.snapshots.erase(sync.snapshots.begin(),
                                 sync.snapshots.begin() + static_cast<std::ptrdiff_t>(keepFrom));
        }
    }
}

const char* NetworkSession::backendName() const {
    return backend ? backend->name() : "None";
}

bool NetworkSession::connect() { const auto active = backend; return active && active->connect(); }
void NetworkSession::disconnect() { const auto active = backend; if (active) active->disconnect(); }
bool NetworkSession::reconnect() { const auto active = backend; return active && active->reconnect(); }

ConnectionState NetworkSession::state() const {
    return backend ? backend->state() : ConnectionState::Disconnected;
}

int NetworkSession::pingMs() const { return backend ? backend->roundTripTimeMs() : 0; }

const std::string& NetworkSession::region() const {
    static const std::string kNone;
    return backend ? backend->region() : kNone;
}

bool NetworkSession::joinLobby() { const auto active = backend; return active && active->joinLobby(); }
bool NetworkSession::refreshRoomList() { const auto active = backend; return active && active->refreshRoomList(); }

const std::vector<RoomInfo>& NetworkSession::roomList() const {
    static const std::vector<RoomInfo> kEmpty;
    return backend ? backend->roomList() : kEmpty;
}

bool NetworkSession::createRoom(const std::string& name, const RoomOptions& options) {
    const auto active = backend;
    return active && active->createRoom(name, options);
}
bool NetworkSession::joinRoom(const std::string& name) {
    const auto active = backend;
    return active && active->joinRoom(name);
}
bool NetworkSession::joinOrCreateRoom(const std::string& name, const RoomOptions& options) {
    const auto active = backend;
    return active && active->joinOrCreateRoom(name, options);
}
bool NetworkSession::joinRandomRoom() { const auto active = backend; return active && active->joinRandomRoom(); }
bool NetworkSession::leaveRoom() { const auto active = backend; return active && active->leaveRoom(); }

const std::vector<NetworkPlayer>& NetworkSession::players() const {
    static const std::vector<NetworkPlayer> kEmpty;
    return backend ? backend->players() : kEmpty;
}
PlayerId NetworkSession::localPlayerId() const {
    return backend ? backend->localPlayerId() : kInvalidPlayerId;
}
PlayerId NetworkSession::hostPlayerId() const {
    return backend ? backend->hostPlayerId() : kInvalidPlayerId;
}
bool NetworkSession::isHost() const { const auto active = backend; return active && active->isHost(); }
bool NetworkSession::setNickname(const std::string& n) { const auto active = backend; return active && active->setNickname(n); }
bool NetworkSession::setPlayerProperty(const std::string& k, const std::string& v) {
    const auto active = backend;
    return active && active->setPlayerProperty(k, v);
}
bool NetworkSession::setRoomProperty(const std::string& k, const std::string& v) {
    const auto active = backend;
    return active && active->setRoomProperty(k, v);
}

NetworkId NetworkSession::allocateNetworkId() { return nextLocalNetworkId++; }

NetworkId NetworkSession::spawn(const std::string& assetId,
                                const float position[3],
                                const float rotation[3],
                                const float scale[3],
                                NetworkId parent,
                                bool spawnDisabled) {
    const auto activeBackend = backend;
    const uint64_t generation = backendGeneration;
    if (!backend) {
        fail(ErrorCode::BackendUnavailable, "No networking backend.");
        return kInvalidNetworkId;
    }
    if (assetId.empty()) {
        fail(ErrorCode::OperationFailed, "Spawn requires a ModuOBJ asset id.");
        return kInvalidNetworkId;
    }

    SpawnRequest request;
    request.networkId = allocateNetworkId();
    request.assetId = assetId;
    request.instanceId = "minst-" + ModuObj::GenerateAssetId().substr(5);
    request.owner = localPlayerId();
    request.parentNetworkId = parent;
    request.spawnDisabled = spawnDisabled;
    if (position) std::copy(position, position + 3, request.position);
    if (rotation) std::copy(rotation, rotation + 3, request.rotation);
    if (scale) std::copy(scale, scale + 3, request.scale);

    const size_t before = objects.size();
    applySpawn(request, true);
    if (generation != backendGeneration) return kInvalidNetworkId;
    if (objects.size() == before) {
        return kInvalidNetworkId;
    }

    if (inRoom()) {
        Writer writer;
        writer.writeSpawnRequest(request);
        activeBackend->sendEvent(EventCode::kSpawn, writer.data(),
                           RpcTarget::OthersBuffered, SendMode::Reliable);
    }
    return request.networkId;
}

void NetworkSession::applySpawn(const SpawnRequest& request, bool local) {
    const auto activeBackend = backend;
    const uint64_t generation = backendGeneration;
    if (!scene.valid()) {
        fail(ErrorCode::OperationFailed, "Spawn without a valid scene bridge.");
        return;
    }
    if (objects.count(request.networkId)) {
        return;
    }

    std::string resolveError;
    const ModuObj::Asset* asset = scene.resolveAsset(request.assetId, resolveError);
    if (!asset) {
        fail(ErrorCode::OperationFailed,
             "Cannot spawn: ModuOBJ asset " + request.assetId + " unavailable. " + resolveError);
        return;
    }

    int parentSceneId = -1;
    if (request.parentNetworkId != kInvalidNetworkId) {
        auto parentIt = objects.find(request.parentNetworkId);
        if (parentIt == objects.end()) {
            fail(ErrorCode::OperationFailed,
                 "Cannot spawn: parent network object not present.");
            return;
        }
        parentSceneId = parentIt->second.rootSceneObjectId;
    }

    const glm::vec3 pos(request.position[0], request.position[1], request.position[2]);
    const glm::vec3 rot(request.rotation[0], request.rotation[1], request.rotation[2]);
    const glm::vec3 scl(request.scale[0], request.scale[1], request.scale[2]);

    ModuObj::InstanceResult result = ModuObj::SpawnIntoScene(
        *asset, *scene.sceneObjects, *scene.nextObjectId,
        parentSceneId, &pos, &rot, &scl, request.spawnDisabled);
    if (!result.success) {
        fail(ErrorCode::OperationFailed, "ModuOBJ spawn failed: " + result.error);
        return;
    }

    // Instantiate copies the prefab's meshPath/meshSourceIndex but leaves meshId at
    // -1, so a spawned model would render nothing until the user pressed Reload in
    // the Inspector. Bind the assets here, the same way a deferred scene load does.
    // SpawnIntoScene appends copies of result.objects to the end of the scene, so the
    // binding has to land on that tail - resolving result.objects itself only updates
    // the throwaway copies and leaves the spawned objects invisible.
    std::string meshError;
    std::vector<SceneObject>& sceneObjects = *scene.sceneObjects;
    const size_t spawnedCount = std::min(result.objects.size(), sceneObjects.size());
    SceneAssetBinding::ResolveMeshes(sceneObjects.data() + (sceneObjects.size() - spawnedCount),
                                     spawnedCount, &meshError);
    if (!meshError.empty()) {
        log(LogLevel::Warning,
            "[Network] Spawned object " + request.assetId +
                " has an unresolved mesh: " + meshError);
    }

    // Nevermind, forgot this one, gotta do it real quick lol.
    if (scene.syncLocalTransform) {
        for (int rootId : result.rootObjectIds) scene.syncLocalTransform(rootId);
    }

    NetworkObject object;
    object.networkId = request.networkId;
    object.owner = request.owner;
    object.assetId = request.assetId;
    object.instanceId = result.instanceId;
    object.rootSceneObjectId = result.rootObjectIds.empty() ? -1 : result.rootObjectIds.front();
    object.spawned = true;
    object.hasAuthority = (request.owner == localPlayerId());
    objects.emplace(request.networkId, object);

    if (!local && request.networkId >= nextLocalNetworkId &&
        request.networkId < FirstIdForPlayer(localPlayerId()) + kPerPlayerCapacity) {
        nextLocalNetworkId = request.networkId + 1;
    }

    log(LogLevel::Info,
        "[Network] Spawned network object " + std::to_string(request.networkId) +
        " from " + request.assetId + (local ? " (local)" : " (remote)") +
        ", owner " + std::to_string(request.owner));
    if (generation == backendGeneration && onObjectSpawned) onObjectSpawned(request.networkId);
}

bool NetworkSession::despawn(NetworkId networkId) {
    const auto activeBackend = backend;
    const uint64_t generation = backendGeneration;
    auto it = objects.find(networkId);
    if (it == objects.end()) {
        fail(ErrorCode::OperationFailed, "Despawn: unknown network id.");
        return false;
    }
    if (!it->second.hasAuthority && !isHost()) {
        fail(ErrorCode::NotAuthorized, "Despawn: local peer has no authority over this object.");
        return false;
    }

    if (inRoom() && backend) {
        Writer writer;
        writer.writeNetworkId(networkId);
        activeBackend->sendEvent(EventCode::kDespawn, writer.data(),
                           RpcTarget::OthersBuffered, SendMode::Reliable);
    }
    if (generation != backendGeneration) return false;
    applyDespawn(networkId);
    return true;
}

void NetworkSession::applyDespawn(NetworkId networkId, bool allowEffect) {
    auto it = objects.find(networkId);
    if (it == objects.end()) return;

    if (scene.valid() && !it->second.instanceId.empty()) {
        // Let the engine play a despawn effect first: the scene objects stay until it has
        // finished, while the network side forgets the object straight away.
        float effectSeconds = 0.0f;
        if (allowEffect && despawnEffectDuration) {
            effectSeconds = despawnEffectDuration(networkId, it->second.instanceId);
        }
        if (effectSeconds > 0.0f) {
            dyingObjects.push_back({networkId, it->second.instanceId, clock + static_cast<double>(effectSeconds)});
        } else {
            ModuObj::DestroyInstance(it->second.instanceId, *scene.sceneObjects);
        }
    }
    objects.erase(it);
    syncStates.erase(networkId);
    log(LogLevel::Info, "[Network] Despawned network object " + std::to_string(networkId) + ".");
    if (onObjectDespawned) onObjectDespawned(networkId);
}

bool NetworkSession::transferOwnership(NetworkId networkId, PlayerId newOwner) {
    const auto activeBackend = backend;
    const uint64_t generation = backendGeneration;
    auto it = objects.find(networkId);
    if (it == objects.end()) {
        fail(ErrorCode::OperationFailed, "Ownership transfer: unknown network id.");
        return false;
    }
    if (!it->second.hasAuthority && !isHost()) {
        fail(ErrorCode::NotAuthorized, "Ownership transfer requires ownership or host.");
        return false;
    }

    it->second.owner = newOwner;
    it->second.hasAuthority = (newOwner == localPlayerId());

    if (inRoom() && backend) {
        Writer writer;
        writer.writeNetworkId(networkId);
        writer.writePlayerId(newOwner);
        activeBackend->sendEvent(EventCode::kOwnershipTransfer, writer.data(),
                           RpcTarget::OthersBuffered, SendMode::Reliable);
    }
    if (generation != backendGeneration) return false;
    log(LogLevel::Info, "[Network] Object " + std::to_string(networkId) +
                        " ownership transferred to player " + std::to_string(newOwner) + ".");
    if (generation == backendGeneration && onOwnershipChanged) onOwnershipChanged(networkId, newOwner);
    return true;
}

const NetworkObject* NetworkSession::findObject(NetworkId networkId) const {
    auto it = objects.find(networkId);
    return it == objects.end() ? nullptr : &it->second;
}

NetworkId NetworkSession::findNetworkIdForSceneObject(int sceneObjectId) const {
    for (const auto& entry : objects) {
        if (entry.second.rootSceneObjectId == sceneObjectId) return entry.first;
    }
    return kInvalidNetworkId;
}

std::string NetworkSession::instanceIdOf(NetworkId id) const {
    auto it = objects.find(id);
    return it == objects.end() ? std::string() : it->second.instanceId;
}

void NetworkSession::processDyingObjects() {
    if (dyingObjects.empty() || !scene.valid()) return;
    std::vector<DyingObject> finished;
    for (auto it = dyingObjects.begin(); it != dyingObjects.end();) {
        if (clock >= it->endTime) {
            finished.push_back(std::move(*it));
            it = dyingObjects.erase(it);
        } else {
            ++it;
        }
    }
    for (const DyingObject& dead : finished) {
        ModuObj::DestroyInstance(dead.instanceId, *scene.sceneObjects);
        // The engine caches ids and script bindings for the scene; tell it they changed.
        if (onObjectDespawned) onObjectDespawned(dead.id);
    }
}

std::vector<NetworkId> NetworkSession::allObjects() const {
    std::vector<NetworkId> ids;
    ids.reserve(objects.size());
    for (const auto& entry : objects) ids.push_back(entry.first);
    std::sort(ids.begin(), ids.end());
    return ids;
}

bool NetworkSession::hasAuthority(NetworkId networkId) const {
    const NetworkObject* object = findObject(networkId);
    return object && object->hasAuthority;
}

void NetworkSession::registerRpc(const std::string& name, RpcHandler handler) {
    if (name.empty() || !handler) return;
    rpcHandlers[name] = std::move(handler);
}

void NetworkSession::unregisterRpc(const std::string& name) { rpcHandlers.erase(name); }

bool NetworkSession::callRpc(const std::string& name,
                             const Writer& args,
                             RpcTarget target,
                             SendMode mode,
                             PlayerId targetPlayer) {
    if (name.empty()) {
        fail(ErrorCode::OperationFailed, "RPC requires a name.");
        return false;
    }
    if (!backend) {
        fail(ErrorCode::BackendUnavailable, "No networking backend.");
        return false;
    }

    Writer packet;
    packet.writeString(name);
    packet.writeBytes(args.data().data(), args.data().size());

    if (target == RpcTarget::Local) {
        Reader reader(packet.data());
        reader.readString();
        auto it = rpcHandlers.find(name);
        if (it != rpcHandlers.end()) {
            // A handler may unregister itself or shut down the session. Keep
            // its captures alive until the active invocation returns.
            auto handler = it->second;
            handler(localPlayerId(), reader);
        }
        return true;
    }
    const auto active = backend;
    return active->sendEvent(EventCode::kRpc, packet.data(), target, mode, targetPlayer);
}

namespace {
constexpr const char* kScriptEventPrefix = "ev:";
constexpr size_t kScriptEventInboxLimit = 512;
}  // namespace

bool NetworkSession::sendScriptEvent(const std::string& name,
                                     const std::string& payload,
                                     RpcTarget target,
                                     SendMode mode,
                                     PlayerId targetPlayer) {
    if (name.empty()) return false;
    // Local delivery is the sender's own business: a script applies its own effects directly,
    // and an "All" send still reaches the sender through the backend, so nothing queues here.
    if (target == RpcTarget::Local) return false;
    Writer args;
    args.writeString(payload);
    return callRpc(std::string(kScriptEventPrefix) + name, args, target, mode, targetPlayer);
}

bool NetworkSession::popScriptEvent(const std::string& name, ScriptEvent& out) {
    for (auto it = scriptEvents.begin(); it != scriptEvents.end(); ++it) {
        if (it->name != name) continue;
        out = std::move(*it);
        scriptEvents.erase(it);
        return true;
    }
    return false;
}

void NetworkSession::handleEvent(PlayerId sender, uint8_t code, const std::vector<uint8_t>& payload) {
    stats.bytesReceived += payload.size();
    ++stats.packetsReceived;

    Reader reader(payload);

    switch (code) {
        case EventCode::kSpawn: {
            const SpawnRequest request = reader.readSpawnRequest();
            if (reader.failed()) {
                fail(ErrorCode::OperationFailed, "Malformed spawn packet ignored.");
                return;
            }
            log(LogLevel::Info, "[Network] Received spawn " + std::to_string(request.networkId) +
                                    " from player " + std::to_string(sender) + "."); // Need to know uh, if it ACTUALLY spawned instead of just assuming it.
            applySpawn(request, false);
            return;
        }
        case EventCode::kDespawn: {
            const NetworkId id = reader.readNetworkId();
            if (reader.failed()) {
                fail(ErrorCode::OperationFailed, "Malformed despawn packet ignored.");
                return;
            }
            applyDespawn(id);
            return;
        }
        case EventCode::kOwnershipTransfer: {
            const NetworkId id = reader.readNetworkId();
            const PlayerId owner = reader.readPlayerId();
            if (reader.failed()) {
                fail(ErrorCode::OperationFailed, "Malformed ownership packet ignored.");
                return;
            }
            auto it = objects.find(id);
            if (it == objects.end()) return;
            it->second.owner = owner;
            it->second.hasAuthority = (owner == localPlayerId());
            if (onOwnershipChanged) onOwnershipChanged(id, owner);
            return;
        }
        case EventCode::kStateSync: {
            handleStateSync(sender, reader);
            return;
        }
        case EventCode::kAvatarPose: {
            handleAvatarPose(sender, reader);
            return;
        }
        case EventCode::kRpc: {
            const std::string name = reader.readString();
            if (reader.failed()) {
                fail(ErrorCode::OperationFailed, "Malformed RPC packet ignored.");
                return;
            }
            auto it = rpcHandlers.find(name);
            if (it == rpcHandlers.end()) {
                // No engine-side handler: a "ev:" name is a script event, queued for polling.
                if (name.compare(0, 3, kScriptEventPrefix) == 0) {
                    ScriptEvent event;
                    event.name = name.substr(3);
                    event.sender = sender;
                    event.payload = reader.readString();
                    if (reader.failed()) return;
                    if (scriptEvents.size() >= kScriptEventInboxLimit) scriptEvents.pop_front();
                    scriptEvents.push_back(std::move(event));
                }
                return;
            }
            auto handler = it->second;
            handler(sender, reader);
            return;
        }
        default:
            return;
    }
}

void NetworkSession::fail(ErrorCode code, const std::string& message) {
    error.code = code;
    error.nativeCode = 0;
    error.message = message;
    log(LogLevel::Error, std::string("[Network] ") + ToString(code) + ": " + message);
    if (onError) onError(error);
}

void NetworkSession::log(LogLevel level, const std::string& message) const {
    if (onLog) onLog(level, message);
}

std::string NetworkSession::describeConfig() const {
    std::string out = "backend=";
    out += backendName();
    out += " appIdSet=";
    out += config.appId.empty() ? "no" : "yes";
    out += " appVersion=" + config.appVersion;
    out += " region=" + (config.region.empty() ? std::string("auto") : config.region);
    out += " offline=";
    out += offline ? "yes" : "no";
    return out;
}

}  // namespace Net
