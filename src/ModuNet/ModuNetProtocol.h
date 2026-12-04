#pragma once

// ModuNet wire protocol: live editor collaboration.
//
// Shared by the editor client (ModuNetClient) and the standalone ModuNetServer, so both
// sides always agree on the layout. Every message is one binary WebSocket message:
//
//     u8 Msg type, then the fields below in order (Net::Writer / Net::Reader encoding)
//
// The transport is WebSocket because ModuNet is served through a Cloudflare Tunnel
// (wss://net.moduengine.xyz), which forwards HTTP and WebSocket traffic only.
//
// Sessions are host-authoritative: the editor that hosts a session is the source of
// truth for the project, the server only authenticates (against Forgejo) and relays.
// The project itself lives in a Forgejo repository; a session is keyed by that
// repository ("owner/name"), and joining requires write access to it.
//
// Bump kProtocolVersion whenever a message layout changes. The server rejects a
// mismatched Hello with ErrorCode::BadProtocol before anything else is exchanged.

#include "../Network/NetworkSerializer.h"

#include <cstdint>
#include <string>
#include <vector>

namespace ModuNet {

constexpr uint16_t kProtocolVersion = 1;

constexpr const char* kDefaultServerUrl = "wss://net.moduengine.xyz";
// Forgejo behind the default server (also the Package Manager's host). Other servers
// announce theirs through GET /info.
constexpr const char* kDefaultForgejoUrl = "https://pak.moduengine.xyz";

// Hard ceiling for one message in either direction. Sized for phase-3 asset transfers;
// the server drops a connection that announces anything larger before buffering it.
constexpr size_t kMaxMessageBytes = 64u << 20;
constexpr size_t kMaxChatBytes = 2000;
constexpr size_t kMaxNameBytes = 200;
constexpr uint32_t kMaxSelection = 256;
constexpr uint32_t kMaxSessionsListed = 200;

// Clients send Msg::Ping this often so the Cloudflare edge (100 s idle limit) never
// closes a quiet connection; the server drops clients silent for kClientTimeoutSeconds.
constexpr double kPingIntervalSeconds = 20.0;
constexpr double kClientTimeoutSeconds = 75.0;

using ClientId = uint32_t;
constexpr ClientId kInvalidClientId = 0;

enum class Msg : uint8_t {
    // client -> server
    Hello = 1,         // u16 protocolVersion, string forgejoToken, string clientVersion
    Ping = 2,          // (empty)
    ListSessions = 3,  // (empty)
    HostSession = 4,   // string repo, string projectName
    JoinSession = 5,   // string repo
    LeaveSession = 6,  // (empty)
    Presence = 7,      // Presence
    Chat = 8,          // string text
    Relay = 9,         // u8 RelayTarget, u32 targetClient, u8 channel, bytes payload

    // server -> client
    Welcome = 64,         // u32 yourId, string username, string displayName
    Error = 65,           // u16 ErrorCode, string message
    SessionList = 66,     // u32 count, SessionSummary * count
    SessionJoined = 67,   // string repo, string projectName, u32 hostId, u32 count, Member * count
    MemberJoined = 68,    // Member
    MemberLeft = 69,      // u32 id
    SessionEnded = 70,    // string reason
    PresenceUpdate = 71,  // u32 from, Presence
    ChatMessage = 72,     // u32 from, string username, string text, u64 unixSeconds
    RelayMessage = 73,    // u32 from, u8 channel, bytes payload
    HostAway = 74,        // (empty) the host dropped; the session waits kHostGraceSeconds for it
    HostBack = 75,        // u32 newHostId: the host reconnected (under a new client id)
    SessionResumed = 76,  // (empty) sent just before SessionJoined when a dropped member came back
                          // within kMemberGraceSeconds; what it missed follows SessionJoined
};

// A member whose connection drops keeps its place this long; messages for it are held and
// delivered when it reconnects, so a blip costs no scene reload.
constexpr double kMemberGraceSeconds = 10.0;
constexpr size_t kMemberGraceBufferBytes = 64u << 20;

// How long a session survives its host's connection dropping. Members keep the scene and
// pause sending until the host is back; past this the session ends.
constexpr double kHostGraceSeconds = 45.0;

enum class ErrorCode : uint16_t {
    None = 0,
    BadProtocol,      // version mismatch or malformed message
    AuthFailed,       // Forgejo rejected the token
    AuthUnavailable,  // the server could not reach Forgejo
    NotAuthenticated, // anything but Hello before Welcome
    NoAccess,         // no write access to the repository
    RepoNotFound,
    SessionExists,
    SessionNotFound,
    NotInSession,
    AlreadyInSession,
    TooLarge,
    ServerFull,
};

inline const char* ToString(ErrorCode code) {
    switch (code) {
        case ErrorCode::None: return "none";
        case ErrorCode::BadProtocol: return "protocol mismatch";
        case ErrorCode::AuthFailed: return "Forgejo rejected the token";
        case ErrorCode::AuthUnavailable: return "server could not reach Forgejo";
        case ErrorCode::NotAuthenticated: return "not signed in";
        case ErrorCode::NoAccess: return "no write access to that repository";
        case ErrorCode::RepoNotFound: return "repository not found";
        case ErrorCode::SessionExists: return "a session for that repository is already running";
        case ErrorCode::SessionNotFound: return "no session for that repository";
        case ErrorCode::NotInSession: return "not in a session";
        case ErrorCode::AlreadyInSession: return "already in a session";
        case ErrorCode::TooLarge: return "message too large";
        case ErrorCode::ServerFull: return "server full";
    }
    return "unknown error";
}

// What a collaborator is doing, shown as a thought bubble above their name tag. The
// tool values mirror the scene viewport toolbar so the bubble can reuse its icons.
enum class Action : uint8_t {
    Idle = 0,
    Translate,
    Rotate,
    Scale,
    Bounds,
    Universal,
    MeshEdit,
    Freeform,
    Assemblage,
    Chatting,
    Scripting,
    Playing,  // in play mode: their scene is runtime state, nothing they change is applied
    Count
};

// Payload kinds carried by Msg::Relay. The server never looks inside a relay; these
// are reserved so later phases (scene edits, file sync) do not collide.
namespace RelayChannel {
constexpr uint8_t kSceneOps = 1;
constexpr uint8_t kFiles = 2;
constexpr uint8_t kCursor = 3;  // string window, f32 x, f32 y (0..1 in that window), u8 adjusting,
                                // u32 activeWidgetId, string widgetLabel
constexpr uint8_t kWidgetEdit = 4;  // string window, u32 widgetId, string label: a control they changed
constexpr uint8_t kUserBase = 128;
}  // namespace RelayChannel

enum class RelayTarget : uint8_t {
    Others = 0,  // everyone in the session but the sender
    Host = 1,
    Client = 2,  // the client named by targetClient
};

struct Member {
    ClientId id = kInvalidClientId;
    std::string username;     // Forgejo login
    std::string displayName;  // Forgejo full name, may be empty
    uint8_t color = 0;        // index into the shared palette
    bool host = false;
};

struct Presence {
    float position[3] = {0.0f, 0.0f, 0.0f};
    float yaw = -90.0f;  // degrees, Camera convention
    float pitch = 0.0f;
    Action action = Action::Idle;
    bool busy = false;  // actively dragging a gizmo / editing right now
    std::vector<int32_t> selection;
};

struct SessionSummary {
    std::string repo;
    std::string projectName;
    std::string hostName;
    uint16_t memberCount = 0;
};

// Eight colours that read on both light and dark scenes; members get them in join order.
constexpr int kPaletteSize = 8;
inline void PaletteColor(uint8_t index, float out[3]) {
    static const float kPalette[kPaletteSize][3] = {
        {0.26f, 0.62f, 1.00f}, {1.00f, 0.45f, 0.35f}, {0.36f, 0.85f, 0.45f}, {0.98f, 0.78f, 0.22f},
        {0.78f, 0.46f, 1.00f}, {0.20f, 0.85f, 0.85f}, {1.00f, 0.50f, 0.78f}, {0.95f, 0.62f, 0.25f},
    };
    const float* c = kPalette[index % kPaletteSize];
    out[0] = c[0];
    out[1] = c[1];
    out[2] = c[2];
}

// --- Field encoding --------------------------------------------------------------------

inline std::string ClampString(std::string s, size_t maxBytes) {
    if (s.size() > maxBytes) s.resize(maxBytes);
    return s;
}

inline void WriteMember(Net::Writer& w, const Member& m) {
    w.writeUInt32(m.id);
    w.writeString(m.username);
    w.writeString(m.displayName);
    w.writeUInt8(m.color);
    w.writeBool(m.host);
}

inline Member ReadMember(Net::Reader& r) {
    Member m;
    m.id = r.readUInt32();
    m.username = r.readString();
    m.displayName = r.readString();
    m.color = r.readUInt8();
    m.host = r.readBool();
    return m;
}

inline void WritePresence(Net::Writer& w, const Presence& p) {
    w.writeVec3(p.position);
    w.writeFloat(p.yaw);
    w.writeFloat(p.pitch);
    w.writeUInt8(static_cast<uint8_t>(p.action));
    w.writeBool(p.busy);
    const uint32_t count = static_cast<uint32_t>(
        p.selection.size() < kMaxSelection ? p.selection.size() : kMaxSelection);
    w.writeUInt32(count);
    for (uint32_t i = 0; i < count; ++i) w.writeInt32(p.selection[i]);
}

inline Presence ReadPresence(Net::Reader& r) {
    Presence p;
    r.readVec3(p.position);
    p.yaw = r.readFloat();
    p.pitch = r.readFloat();
    const uint8_t action = r.readUInt8();
    p.action = action < static_cast<uint8_t>(Action::Count) ? static_cast<Action>(action) : Action::Idle;
    p.busy = r.readBool();
    const uint32_t count = r.readUInt32();
    if (count > kMaxSelection || r.failed()) return p;
    p.selection.reserve(count);
    for (uint32_t i = 0; i < count && !r.failed(); ++i) p.selection.push_back(r.readInt32());
    return p;
}

inline void WriteSessionSummary(Net::Writer& w, const SessionSummary& s) {
    w.writeString(s.repo);
    w.writeString(s.projectName);
    w.writeString(s.hostName);
    w.writeUInt16(s.memberCount);
}

inline SessionSummary ReadSessionSummary(Net::Reader& r) {
    SessionSummary s;
    s.repo = r.readString();
    s.projectName = r.readString();
    s.hostName = r.readString();
    s.memberCount = r.readUInt16();
    return s;
}

inline Net::Writer BeginMessage(Msg type) {
    Net::Writer w;
    w.writeUInt8(static_cast<uint8_t>(type));
    return w;
}

// Repository names cross into Forgejo API paths, so only the characters Forgejo itself
// allows in owner and repo names get through: no slashes beyond the one separator,
// no "..", nothing that could reshape the URL.
inline bool IsValidRepoName(const std::string& repo) {
    if (repo.empty() || repo.size() > 200) return false;
    const size_t slash = repo.find('/');
    if (slash == std::string::npos || slash == 0 || slash + 1 >= repo.size()) return false;
    if (repo.find('/', slash + 1) != std::string::npos) return false;
    for (char c : repo) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                        c == '-' || c == '_' || c == '.' || c == '/';
        if (!ok) return false;
    }
    return repo.find("..") == std::string::npos && repo[0] != '.' && repo[slash + 1] != '.';
}

// "owner/name" from a git remote URL: https://host/owner/name(.git), ssh://git@host:22/owner/name.git
// or git@host:owner/name.git. Empty when the URL does not look like a hosted repository.
inline std::string RepoFromRemoteUrl(std::string url) {
    while (!url.empty() && (url.back() == '/' || url.back() == '\n' || url.back() == '\r' || url.back() == ' ')) {
        url.pop_back();
    }
    if (url.size() > 4 && url.compare(url.size() - 4, 4, ".git") == 0) url.resize(url.size() - 4);
    std::string path;
    const size_t scheme = url.find("://");
    if (scheme != std::string::npos) {
        const size_t pathStart = url.find('/', scheme + 3);
        if (pathStart == std::string::npos) return {};
        path = url.substr(pathStart + 1);
    } else {
        const size_t colon = url.find(':');
        if (colon == std::string::npos) return {};
        path = url.substr(colon + 1);
    }
    // Keep the last two segments; Forgejo repositories are always owner/name.
    const size_t last = path.rfind('/');
    if (last == std::string::npos || last == 0) return {};
    const size_t prev = path.rfind('/', last - 1);
    const std::string repo = prev == std::string::npos ? path : path.substr(prev + 1);
    return IsValidRepoName(repo) ? repo : std::string();
}

}  // namespace ModuNet
