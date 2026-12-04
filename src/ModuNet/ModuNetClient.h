#pragma once

// ModuNet session client (editor only): sign-in, sessions, members, presence, chat.
//
// Owns the WebSocket and speaks ModuNetProtocol.h. Engine drives it once per frame
// through update() and reads its state for the ModuNet panel and the scene viewport
// overlay; nothing here touches the scene, so it is safe to tick at any point.
//
// Scene and file synchronisation (later phases) ride on the generic relay channel:
// sendRelay() out, onRelay in. The client itself never interprets relay payloads.

#include "ModuNetProtocol.h"
#include "ModuNetSocket.h"

#include <functional>
#include <string>
#include <vector>

namespace ModuNet {

class Client {
public:
    enum class Status {
        Offline,
        Connecting,      // WebSocket handshake in progress
        Authenticating,  // Hello sent, waiting for Forgejo to vouch for the token
        Online,          // signed in
        Reconnecting,    // the connection dropped; retrying with backoff, then rejoining
    };

    struct RemoteMember {
        Member info;
        Presence presence;
        bool hasPresence = false;
        double presenceTime = 0.0;  // local clock when the last update arrived
        // Smoothed camera pose for drawing; eased toward `presence` every update().
        float drawPosition[3] = {0.0f, 0.0f, 0.0f};
        float drawYaw = -90.0f;
        float drawPitch = 0.0f;
        bool drawInitialized = false;
    };

    struct ChatLine {
        ClientId from = kInvalidClientId;  // kInvalidClientId = system notice
        std::string username;
        std::string text;
        uint64_t unixSeconds = 0;
        uint8_t color = 0;
    };

    Client() = default;
    Client(const Client&) = delete;
    Client& operator=(const Client&) = delete;

    void connect(const std::string& serverUrl, const std::string& forgejoToken);
    // User-initiated: stops any reconnect and forgets the session to rejoin.
    void disconnect();

    // Pump the socket and ease remote cameras; `now` in seconds, `dt` frame time.
    void update(double now, float dt);

    void requestSessions();
    void hostSession(const std::string& repo, const std::string& projectName);
    void joinSession(const std::string& repo);
    void leaveSession();

    // Rate-limited internally: changes go out at most ~15 Hz, unchanged state once a second.
    void sendPresence(const Presence& presence, double now);
    void sendChat(const std::string& text);
    void sendRelay(RelayTarget target, ClientId targetClient, uint8_t channel, const std::vector<uint8_t>& payload);

    // --- State ---------------------------------------------------------------------
    Status status() const { return currentStatus; }
    bool online() const { return currentStatus == Status::Online; }
    bool inSession() const { return !sessionRepo.empty(); }
    bool isHost() const { return inSession() && hostId == selfId; }
    ClientId localId() const { return selfId; }
    ClientId sessionHostId() const { return hostId; }
    const std::string& username() const { return selfUsername; }
    const std::string& displayName() const { return selfDisplayName; }
    const std::string& session() const { return sessionRepo; }
    const std::string& sessionProject() const { return sessionProjectName; }
    uint8_t localColor() const { return selfColor; }
    size_t queuedSendBytes() const { return socket.queuedBytes(); }
    // The host's connection dropped and the server is holding the session for it.
    bool hostAway() const { return hostAwayFlag; }
    // Between a dropped connection and rejoining: the session we will rejoin ("" if none).
    const std::string& rejoinTarget() const { return rejoinRepo; }
    bool reconnecting() const {
        return currentStatus == Status::Reconnecting || (everSignedIn && currentStatus != Status::Online &&
                                                          currentStatus != Status::Offline);
    }
    double secondsUntilReconnect(double now) const { return nextReconnectAt > now ? nextReconnectAt - now : 0.0; }
    // Bumped on every SessionJoined, so callers notice a rejoin of the same session.
    uint32_t sessionGeneration() const { return sessionGenerationCounter; }
    // The last SessionJoined resumed our held place: nothing was missed, no reload needed.
    bool lastJoinResumed() const { return lastJoinWasResume; }

    const std::vector<RemoteMember>& members() const { return remoteMembers; }
    const RemoteMember* findMember(ClientId id) const;
    const std::vector<SessionSummary>& sessions() const { return sessionList; }
    bool sessionsLoaded() const { return sessionListLoaded; }
    const std::vector<ChatLine>& chat() const { return chatLines; }
    // Bumped whenever a chat line arrives, so the panel can auto-scroll / badge.
    uint32_t chatRevision() const { return chatCounter; }

    // Last connection or request error; cleared on the next successful step.
    const std::string& lastError() const { return errorText; }
    void clearError() { errorText.clear(); }

    // Phase 2/3 hook: a relay payload from another member of the session.
    std::function<void(ClientId from, uint8_t channel, const std::vector<uint8_t>& payload)> onRelay;
    // Fired when the local client leaves or loses its session (left, kicked, host gone).
    std::function<void(const std::string& reason)> onSessionEnded;
    // The connection dropped and a reconnect is under way; `reason` is the transport's error.
    std::function<void(const std::string& reason)> onConnectionLost;

private:
    void handleMessage(const std::vector<uint8_t>& data);
    void handleClosed(const std::string& error);
    void scheduleReconnect(double now);
    void forgetRejoin();
    void resetSession();
    void addSystemLine(const std::string& text);
    void addChatLine(ChatLine line);
    void sendMessage(const Net::Writer& w);
    RemoteMember* findMemberMutable(ClientId id);

    WebSocketClient socket;
    Status currentStatus = Status::Offline;
    std::string token;
    std::string errorText;

    ClientId selfId = kInvalidClientId;
    std::string selfUsername;
    std::string selfDisplayName;
    uint8_t selfColor = 0;

    std::string sessionRepo;
    std::string sessionProjectName;
    ClientId hostId = kInvalidClientId;
    std::vector<RemoteMember> remoteMembers;

    std::vector<SessionSummary> sessionList;
    bool sessionListLoaded = false;

    std::vector<ChatLine> chatLines;
    uint32_t chatCounter = 0;

    double lastPresenceSent = -1.0;

    std::string serverAddress;
    ErrorCode lastErrorCode = ErrorCode::None;
    bool hostAwayFlag = false;
    uint32_t sessionGenerationCounter = 0;
    // Reconnect / rejoin.
    double nextReconnectAt = 0.0;
    int reconnectAttempts = 0;
    std::string rejoinRepo;
    std::string rejoinProject;
    bool rejoinAsHost = false;
    double rejoinDeadline = 0.0;  // keep retrying a join that finds no session until then
    double nextRejoinAt = 0.0;
    bool everSignedIn = false;    // a drop after this reconnects instead of going offline
    bool resumePending = false;   // SessionResumed seen; applies to the next SessionJoined
    bool lastJoinWasResume = false;
    Presence lastPresence;
    bool presencePending = false;
    double clock = 0.0;
};

}  // namespace ModuNet
