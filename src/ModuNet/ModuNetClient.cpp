#include "ModuNetClient.h"

#if !MODULARITY_RUNTIME_ONLY

#include <algorithm>
#include <cmath>
#include <ctime>

namespace ModuNet {

namespace {

constexpr size_t kMaxChatLines = 500;
constexpr double kPresenceMinInterval = 1.0 / 15.0;
constexpr double kPresenceHeartbeat = 1.0;

bool SamePresence(const Presence& a, const Presence& b) {
    for (int i = 0; i < 3; ++i) {
        if (std::fabs(a.position[i] - b.position[i]) > 0.001f) return false;
    }
    return std::fabs(a.yaw - b.yaw) < 0.05f && std::fabs(a.pitch - b.pitch) < 0.05f && a.action == b.action &&
           a.busy == b.busy && a.selection == b.selection;
}

float WrapDegrees(float d) {
    // Values come from the network; a loop never ends for inf or huge
    // values, so guard non-finite input and wrap in one step.
    if (!std::isfinite(d)) return 0.0f;
    d = std::fmod(d, 360.0f);
    if (d > 180.0f) d -= 360.0f;
    else if (d < -180.0f) d += 360.0f;
    return d;
}

}  // namespace

void Client::connect(const std::string& serverUrl, const std::string& forgejoToken) {
    disconnect();
    errorText.clear();
    std::string reason;
    if (!WebSocketClient::IsAvailable(&reason)) {
        errorText = reason;
        return;
    }
    if (forgejoToken.empty()) {
        errorText = "Enter a Forgejo access token first.";
        return;
    }
    token = forgejoToken;
    serverAddress = serverUrl.empty() ? std::string(kDefaultServerUrl) : serverUrl;
    lastErrorCode = ErrorCode::None;
    reconnectAttempts = 0;
    currentStatus = Status::Connecting;
    socket.connect(serverAddress);
}

void Client::disconnect() {
    forgetRejoin();
    everSignedIn = false;
    if (currentStatus == Status::Offline) return;
    if (inSession()) resetSession();
    socket.close();
    currentStatus = Status::Offline;
    selfId = kInvalidClientId;
    sessionList.clear();
    sessionListLoaded = false;
}

void Client::sendMessage(const Net::Writer& w) { socket.send(w.data()); }

void Client::forgetRejoin() {
    rejoinRepo.clear();
    rejoinProject.clear();
    rejoinAsHost = false;
    rejoinDeadline = 0.0;
    nextRejoinAt = 0.0;
}

void Client::scheduleReconnect(double now) {
    // Straight away (most drops are blips the server is holding our place through), then
    // 1, 2, 4, 8, and every 15 seconds until it works or the user signs out.
    const double delay = reconnectAttempts == 0 ? 0.0
                                               : std::min(15.0, static_cast<double>(1 << std::min(reconnectAttempts - 1, 4)));
    ++reconnectAttempts;
    nextReconnectAt = now + delay;
    currentStatus = Status::Reconnecting;
}

void Client::update(double now, float dt) {
    clock = now;
    if (currentStatus == Status::Reconnecting && now >= nextReconnectAt) {
        lastErrorCode = ErrorCode::None;
        currentStatus = Status::Connecting;
        socket.connect(serverAddress);
    }
    if (currentStatus == Status::Online && !rejoinRepo.empty() && nextRejoinAt > 0.0 && now >= nextRejoinAt) {
        nextRejoinAt = 0.0;
        if (rejoinAsHost) hostSession(rejoinRepo, rejoinProject);
        else joinSession(rejoinRepo);
    }
    WebSocketClient::Event event;
    while (socket.poll(event)) {
        switch (event.kind) {
            case WebSocketClient::Event::Kind::Opened: {
                currentStatus = Status::Authenticating;
                Net::Writer w = BeginMessage(Msg::Hello);
                w.writeUInt16(kProtocolVersion);
                w.writeString(token);
                w.writeString("Modularity Editor");
                sendMessage(w);
                break;
            }
            case WebSocketClient::Event::Kind::Message:
                handleMessage(event.data);
                break;
            case WebSocketClient::Event::Kind::Closed:
                handleClosed(event.error);
                break;
        }
    }

    // A presence change that arrived inside the rate limit goes out once the window opens.
    if (presencePending && inSession() && now - lastPresenceSent >= kPresenceMinInterval) {
        Net::Writer w = BeginMessage(Msg::Presence);
        WritePresence(w, lastPresence);
        sendMessage(w);
        lastPresenceSent = now;
        presencePending = false;
    }

    // Ease the drawn cameras toward the latest pose: presence arrives at ~15 Hz, the
    // viewport draws at frame rate, and snapping between samples reads as jitter.
    const float blend = 1.0f - std::exp(-std::max(0.0f, dt) * 14.0f);
    for (RemoteMember& m : remoteMembers) {
        if (!m.hasPresence) continue;
        if (!m.drawInitialized) {
            for (int i = 0; i < 3; ++i) m.drawPosition[i] = m.presence.position[i];
            m.drawYaw = m.presence.yaw;
            m.drawPitch = m.presence.pitch;
            m.drawInitialized = true;
            continue;
        }
        for (int i = 0; i < 3; ++i) m.drawPosition[i] += (m.presence.position[i] - m.drawPosition[i]) * blend;
        m.drawYaw += WrapDegrees(m.presence.yaw - m.drawYaw) * blend;
        m.drawPitch += (m.presence.pitch - m.drawPitch) * blend;
    }
}

void Client::handleClosed(const std::string& error) {
    if (currentStatus == Status::Offline) return;  // already handled by disconnect()
    const bool wasInSession = inSession();
    if (wasInSession) {
        rejoinRepo = sessionRepo;
        rejoinProject = sessionProjectName;
        rejoinAsHost = isHost();
        rejoinDeadline = 0.0;
        resetSession();
    }
    // A drop after signing in reconnects and rejoins; a refused sign-in does not.
    const bool fatal = lastErrorCode == ErrorCode::AuthFailed || lastErrorCode == ErrorCode::BadProtocol ||
                       lastErrorCode == ErrorCode::NotAuthenticated;
    if (everSignedIn && !fatal) {
        errorText = error.empty() ? std::string("Connection lost.") : error;
        selfId = kInvalidClientId;
        sessionList.clear();
        sessionListLoaded = false;
        resumePending = false;
        if (onConnectionLost) onConnectionLost(errorText);
        scheduleReconnect(clock);
        return;
    }
    const bool hadSession = wasInSession || !rejoinRepo.empty();
    forgetRejoin();
    everSignedIn = false;
    if (!error.empty()) {
        errorText = error;
    } else if (currentStatus != Status::Online) {
        if (errorText.empty()) errorText = "The server closed the connection.";
    }
    currentStatus = Status::Offline;
    selfId = kInvalidClientId;
    sessionList.clear();
    sessionListLoaded = false;
    if (hadSession && onSessionEnded) onSessionEnded(errorText.empty() ? "Disconnected" : errorText);
}

void Client::handleMessage(const std::vector<uint8_t>& data) {
    if (data.empty()) return;
    Net::Reader r(data.data() + 1, data.size() - 1);
    const Msg type = static_cast<Msg>(data[0]);
    switch (type) {
        case Msg::Welcome: {
            selfId = r.readUInt32();
            selfUsername = r.readString();
            selfDisplayName = r.readString();
            if (r.failed()) break;
            currentStatus = Status::Online;
            errorText.clear();
            everSignedIn = true;
            reconnectAttempts = 0;
            lastErrorCode = ErrorCode::None;
            // Only after Welcome: before it the server accepts nothing but Hello.
            socket.setKeepAlive(BeginMessage(Msg::Ping).data(), kPingIntervalSeconds);
            requestSessions();
            if (!rejoinRepo.empty()) {
                // Back after a drop: rejoin (or resume hosting) the session we were in. The server
                // may not have noticed the old connection die yet, so retry for a while.
                rejoinDeadline = clock + kClientTimeoutSeconds + kHostGraceSeconds;
                if (rejoinAsHost) hostSession(rejoinRepo, rejoinProject);
                else joinSession(rejoinRepo);
            }
            break;
        }
        case Msg::Error: {
            const ErrorCode code = static_cast<ErrorCode>(r.readUInt16());
            const std::string message = r.readString();
            errorText = message.empty() ? ToString(code) : message;
            lastErrorCode = code;
            if (!rejoinRepo.empty() && currentStatus == Status::Online) {
                const bool retryable = code == ErrorCode::SessionNotFound || code == ErrorCode::SessionExists ||
                                       code == ErrorCode::AuthUnavailable;
                if (retryable && clock < rejoinDeadline) {
                    nextRejoinAt = clock + 3.0;
                } else {
                    addSystemLine("Could not rejoin " + rejoinRepo + ": " + errorText);
                    forgetRejoin();
                    if (onSessionEnded) onSessionEnded("Could not rejoin: " + errorText);
                }
            }
            // Before Welcome every error is fatal; the server closes right after sending it.
            break;
        }
        case Msg::SessionList: {
            const uint32_t count = r.readUInt32();
            if (r.failed() || count > kMaxSessionsListed) break;
            std::vector<SessionSummary> list;
            list.reserve(count);
            for (uint32_t i = 0; i < count && !r.failed(); ++i) list.push_back(ReadSessionSummary(r));
            if (r.failed()) break;
            sessionList.swap(list);
            sessionListLoaded = true;
            break;
        }
        case Msg::SessionJoined: {
            std::string repo = r.readString();
            std::string project = r.readString();
            const ClientId host = r.readUInt32();
            const uint32_t count = r.readUInt32();
            if (r.failed() || count > 1024) break;
            std::vector<RemoteMember> list;
            for (uint32_t i = 0; i < count && !r.failed(); ++i) {
                RemoteMember m;
                m.info = ReadMember(r);
                if (m.info.id == selfId) {
                    selfColor = m.info.color;
                    continue;
                }
                list.push_back(std::move(m));
            }
            if (r.failed()) break;
            const bool rejoined = !rejoinRepo.empty();
            lastJoinWasResume = resumePending;
            resumePending = false;
            forgetRejoin();
            ++sessionGenerationCounter;
            sessionRepo = std::move(repo);
            sessionProjectName = std::move(project);
            hostId = host;
            hostAwayFlag = false;
            remoteMembers.swap(list);
            presencePending = true;  // let everyone see us straight away
            errorText.clear();
            if (rejoined && !lastJoinWasResume) addSystemLine("Reconnected to " + sessionRepo + ".");
            else addSystemLine(isHost() ? "You are hosting " + sessionRepo + "." : "Joined " + sessionRepo + ".");
            break;
        }
        case Msg::MemberJoined: {
            RemoteMember m;
            m.info = ReadMember(r);
            if (r.failed() || m.info.id == selfId || findMember(m.info.id)) break;
            addSystemLine(m.info.username + " joined.");
            remoteMembers.push_back(std::move(m));
            presencePending = true;  // the newcomer needs our pose
            break;
        }
        case Msg::MemberLeft: {
            const ClientId id = r.readUInt32();
            auto it = std::find_if(remoteMembers.begin(), remoteMembers.end(),
                                   [id](const RemoteMember& m) { return m.info.id == id; });
            if (it == remoteMembers.end()) break;
            addSystemLine(it->info.username + " left.");
            remoteMembers.erase(it);
            break;
        }
        case Msg::SessionEnded: {
            const std::string reason = r.readString();
            if (!inSession()) break;
            addSystemLine("Session ended: " + reason);
            resetSession();
            if (onSessionEnded) onSessionEnded(reason);
            requestSessions();
            break;
        }
        case Msg::PresenceUpdate: {
            const ClientId from = r.readUInt32();
            Presence p = ReadPresence(r);
            if (r.failed()) break;
            if (RemoteMember* m = findMemberMutable(from)) {
                m->presence = std::move(p);
                m->hasPresence = true;
                m->presenceTime = clock;
            }
            break;
        }
        case Msg::ChatMessage: {
            ChatLine line;
            line.from = r.readUInt32();
            line.username = r.readString();
            line.text = r.readString();
            line.unixSeconds = r.readUInt64();
            if (r.failed()) break;
            if (line.from == selfId) {
                line.color = selfColor;
            } else if (const RemoteMember* m = findMember(line.from)) {
                line.color = m->info.color;
            }
            addChatLine(std::move(line));
            break;
        }
        case Msg::SessionResumed:
            resumePending = true;
            break;
        case Msg::HostAway: {
            if (!inSession()) break;
            hostAwayFlag = true;
            addSystemLine("The host lost connection - waiting for them to come back...");
            break;
        }
        case Msg::HostBack: {
            const ClientId newHost = r.readUInt32();
            if (r.failed() || !inSession()) break;
            hostId = newHost;
            hostAwayFlag = false;
            addSystemLine("The host is back.");
            break;
        }
        case Msg::RelayMessage: {
            const ClientId from = r.readUInt32();
            const uint8_t channel = r.readUInt8();
            const uint32_t size = r.readUInt32();
            if (r.failed() || size != r.bytesRemaining()) break;
            std::vector<uint8_t> payload(size);
            if (size && !r.readBytes(payload.data(), size)) break;
            if (onRelay) onRelay(from, channel, payload);
            break;
        }
        default:
            break;
    }
}

void Client::resetSession() {
    hostAwayFlag = false;
    sessionRepo.clear();
    sessionProjectName.clear();
    hostId = kInvalidClientId;
    remoteMembers.clear();
    presencePending = false;
}

void Client::requestSessions() {
    if (currentStatus != Status::Online) return;
    sendMessage(BeginMessage(Msg::ListSessions));
}

void Client::hostSession(const std::string& repo, const std::string& projectName) {
    if (currentStatus != Status::Online || inSession()) return;
    if (!IsValidRepoName(repo)) {
        errorText = "Repository must look like owner/name.";
        return;
    }
    Net::Writer w = BeginMessage(Msg::HostSession);
    w.writeString(repo);
    w.writeString(ClampString(projectName, kMaxNameBytes));
    sendMessage(w);
}

void Client::joinSession(const std::string& repo) {
    if (currentStatus != Status::Online || inSession()) return;
    if (!IsValidRepoName(repo)) {
        errorText = "Repository must look like owner/name.";
        return;
    }
    Net::Writer w = BeginMessage(Msg::JoinSession);
    w.writeString(repo);
    sendMessage(w);
}

void Client::leaveSession() {
    forgetRejoin();
    if (!inSession()) return;
    sendMessage(BeginMessage(Msg::LeaveSession));
    addSystemLine(isHost() ? "You ended the session." : "You left the session.");
    resetSession();
    if (onSessionEnded) onSessionEnded("Left the session");
    requestSessions();
}

void Client::sendPresence(const Presence& presence, double now) {
    if (!inSession()) return;
    const bool changed = !SamePresence(presence, lastPresence);
    if (!changed && now - lastPresenceSent < kPresenceHeartbeat) return;
    lastPresence = presence;
    presencePending = true;  // update() sends it as soon as the rate limit allows
}

void Client::sendChat(const std::string& text) {
    if (!inSession() || text.empty()) return;
    Net::Writer w = BeginMessage(Msg::Chat);
    w.writeString(ClampString(text, kMaxChatBytes));
    sendMessage(w);
}

void Client::sendRelay(RelayTarget target, ClientId targetClient, uint8_t channel,
                       const std::vector<uint8_t>& payload) {
    if (!inSession()) return;
    Net::Writer w = BeginMessage(Msg::Relay);
    w.writeUInt8(static_cast<uint8_t>(target));
    w.writeUInt32(targetClient);
    w.writeUInt8(channel);
    w.writeUInt32(static_cast<uint32_t>(payload.size()));
    if (!payload.empty()) w.writeBytes(payload.data(), payload.size());
    sendMessage(w);
}

const Client::RemoteMember* Client::findMember(ClientId id) const {
    for (const RemoteMember& m : remoteMembers) {
        if (m.info.id == id) return &m;
    }
    return nullptr;
}

Client::RemoteMember* Client::findMemberMutable(ClientId id) {
    for (RemoteMember& m : remoteMembers) {
        if (m.info.id == id) return &m;
    }
    return nullptr;
}

void Client::addSystemLine(const std::string& text) {
    ChatLine line;
    line.text = text;
    line.unixSeconds = static_cast<uint64_t>(std::time(nullptr));
    addChatLine(std::move(line));
}

void Client::addChatLine(ChatLine line) {
    chatLines.push_back(std::move(line));
    if (chatLines.size() > kMaxChatLines) {
        chatLines.erase(chatLines.begin(), chatLines.begin() + (chatLines.size() - kMaxChatLines));
    }
    ++chatCounter;
}

}  // namespace ModuNet

#endif  // !MODULARITY_RUNTIME_ONLY
