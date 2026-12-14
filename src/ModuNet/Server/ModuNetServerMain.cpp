// ModuNetServer: live-collaboration relay for the Modularity editor.
//
//   ModuNetServer --forgejo http://127.0.0.1:3000 --forgejo-public https://git.example.com
//
// Listens for WebSocket clients on 127.0.0.1:7420 by default, meant to sit behind a
// Cloudflare Tunnel (net.moduengine.xyz -> http://localhost:7420). Users sign in with a
// Forgejo access token; a session is keyed by a Forgejo repository and requires push
// access to it. The hosting editor is the source of truth: the server keeps no project
// data, only who is where, and relays presence, chat and editor traffic between members.
//
// Forgejo calls block, so they run on short-lived worker threads; their results come
// back through a pipe that wakes the single-threaded poll loop.

#include "Forgejo.h"
#include "WsServer.h"

#include "../ModuNetProtocol.h"

#include <fcntl.h>
#include <signal.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdarg>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

using namespace ModuNet;
using ModuNetServer::ConnId;
using ModuNetServer::RepoAccess;

namespace {

std::atomic<bool> g_stop{false};

double Now() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

void Log(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void Log(const char* fmt, ...) {
    char stamp[32];
    const std::time_t t = std::time(nullptr);
    std::strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S", std::localtime(&t));
    std::fprintf(stdout, "[%s] ", stamp);
    va_list args;
    va_start(args, fmt);
    std::vfprintf(stdout, fmt, args);
    va_end(args);
    std::fputc('\n', stdout);
    std::fflush(stdout);
}

std::string Lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string JsonEscape(const std::string& s) {
    std::string out;
    for (char c : s) {
        if (c == '"' || c == '\\') {
            out.push_back('\\');
            out.push_back(c);
        } else if (static_cast<unsigned char>(c) >= 0x20) {
            out.push_back(c);
        }
    }
    return out;
}

// --- Worker jobs ----------------------------------------------------------------------

struct JobResult {
    enum class Kind { Auth, Host, Join, List };
    Kind kind = Kind::Auth;
    ConnId conn = 0;
    ModuNetServer::ForgejoUser user;
    RepoAccess access = RepoAccess::Unreachable;
    std::string repo;
    std::string canonicalRepo;
    std::string projectName;
    std::vector<std::pair<std::string, bool>> listAccess;  // session key -> writable
};

class JobQueue {
public:
    bool init() {
        int fds[2];
        if (::pipe(fds) != 0) return false;
        fcntl(fds[0], F_SETFL, fcntl(fds[0], F_GETFL) | O_NONBLOCK);
        fcntl(fds[1], F_SETFL, fcntl(fds[1], F_GETFL) | O_NONBLOCK);
        readFd = fds[0];
        writeFd = fds[1];
        return true;
    }

    template <typename Fn>
    void run(Fn fn) {
        std::thread([this, fn]() {
            JobResult r = fn();
            {
                std::lock_guard<std::mutex> lock(mutex);
                done.push_back(std::move(r));
            }
            const char b = 1;
            ssize_t ignored = ::write(writeFd, &b, 1);
            (void)ignored;
        }).detach();
    }

    std::deque<JobResult> drain() {
        char buf[256];
        while (::read(readFd, buf, sizeof(buf)) > 0) {
        }
        std::lock_guard<std::mutex> lock(mutex);
        std::deque<JobResult> out;
        out.swap(done);
        return out;
    }

    int fd() const { return readFd; }

private:
    int readFd = -1;
    int writeFd = -1;
    std::mutex mutex;
    std::deque<JobResult> done;
};

// --- Server state ---------------------------------------------------------------------

struct ClientState {
    ConnId id = 0;
    std::string remote;
    bool authed = false;
    bool authPending = false;
    int jobsPending = 0;
    std::string token;  // memory only: forwarded to Forgejo for permission checks
    std::string login;
    std::string fullName;
    std::string sessionKey;
    uint8_t color = 0;
    Presence presence;
    bool hasPresence = false;
    double connectedAt = 0.0;
    double lastSeen = 0.0;
};

struct Session {
    std::string key;   // lowercase owner/name
    std::string repo;  // as Forgejo spells it
    std::string projectName;
    ConnId host = 0;
    std::vector<ConnId> members;  // includes the host
    std::string hostLogin;        // who may resume hosting after a drop
    bool hostAway = false;        // host connection dropped; waiting kHostGraceSeconds
    double hostAwaySince = 0.0;

    // Members whose connection dropped: their place is held for kMemberGraceSeconds and
    // everything addressed to them is kept, so a quick reconnect resumes without a reload.
    struct AwayMember {
        ConnId oldId = 0;
        std::string login;
        uint8_t color = 0;
        double since = 0.0;
        std::vector<std::vector<uint8_t>> held;
        size_t heldBytes = 0;
        bool overflowed = false;
    };
    std::vector<AwayMember> away;
};

struct AccessCacheEntry {
    bool writable = false;
    double checkedAt = 0.0;
};

class Server {
public:
    ModuNetServer::ForgejoConfig forgejo;
    ModuNetServer::WsServer ws;
    JobQueue jobs;

    std::unordered_map<ConnId, ClientState> clients;
    std::map<std::string, Session> sessions;
    std::map<std::pair<ConnId, std::string>, AccessCacheEntry> accessCache;

    static constexpr double kAccessCacheSeconds = 60.0;
    static constexpr double kAuthDeadlineSeconds = 30.0;
    static constexpr int kMaxJobsPerClient = 4;

    void wire() {
        ws.onOpen = [this](ConnId id, const std::string& remote) {
            ClientState c;
            c.id = id;
            c.remote = remote;
            c.connectedAt = c.lastSeen = Now();
            clients[id] = std::move(c);
        };
        ws.onClose = [this](ConnId id, const std::string& reason) { onDisconnect(id, reason); };
        ws.onMessage = [this](ConnId id, std::vector<uint8_t>&& msg) { onMessage(id, msg); };
        ws.httpHandler = [this](const std::string& path) {
            ModuNetServer::WsServer::HttpReply r;
            const std::string p = path.substr(0, path.find('?'));
            if (p == "/info") {
                r.status = 200;
                r.contentType = "application/json";
                r.body = "{\"service\":\"ModuNet\",\"protocol\":" + std::to_string(kProtocolVersion) +
                         ",\"forgejo\":\"" + JsonEscape(forgejo.publicUrl) + "\"}\n";
            } else if (p == "/" || p.empty()) {
                r.status = 200;
                r.body = "ModuNet collaboration server.\nConnect from the Modularity editor: Window > ModuNet.\n";
            }
            return r;
        };
    }

    // --- Messaging helpers ---

    void send(ConnId id, const Net::Writer& w) { ws.send(id, w.data()); }

    void sendError(ConnId id, ErrorCode code, const std::string& message = std::string()) {
        Net::Writer w = BeginMessage(Msg::Error);
        w.writeUInt16(static_cast<uint16_t>(code));
        w.writeString(message.empty() ? ToString(code) : message);
        send(id, w);
    }

    Member memberOf(const ClientState& c, const Session& s) const {
        Member m;
        m.id = c.id;
        m.username = c.login;
        m.displayName = c.fullName;
        m.color = c.color;
        m.host = s.host == c.id;
        return m;
    }

    void broadcast(Session& s, const Net::Writer& w, ConnId except = 0) {
        for (ConnId id : s.members) {
            if (id != except) ws.send(id, w.data());
        }
        holdForAway(s, w.data());
    }

    static void hold(Session::AwayMember& a, const std::vector<uint8_t>& data) {
        if (a.overflowed) return;
        if (a.heldBytes + data.size() > kMemberGraceBufferBytes) {
            a.overflowed = true;  // too much missed: it will reload the scene instead
            a.held.clear();
            a.heldBytes = 0;
            return;
        }
        a.held.push_back(data);
        a.heldBytes += data.size();
    }

    void holdForAway(Session& s, const std::vector<uint8_t>& data) {
        // Presence is stale by the time anyone reconnects; skip it.
        if (data.empty() || data[0] == static_cast<uint8_t>(Msg::PresenceUpdate)) return;
        for (Session::AwayMember& a : s.away) hold(a, data);
    }

    ClientState* client(ConnId id) {
        auto it = clients.find(id);
        return it == clients.end() ? nullptr : &it->second;
    }

    // --- Lifecycle ---

    void onDisconnect(ConnId id, const std::string& reason) {
        ClientState* c = client(id);
        if (!c) return;
        if (c->authed) Log("%s disconnected (%s): %s", c->login.c_str(), c->remote.c_str(), reason.c_str());
        leaveSession(*c, "Host disconnected", /*dropped=*/true);
        for (auto it = accessCache.begin(); it != accessCache.end();) {
            it = it->first.first == id ? accessCache.erase(it) : std::next(it);
        }
        clients.erase(id);
    }

    void leaveSession(ClientState& c, const char* hostReason, bool dropped = false) {
        if (c.sessionKey.empty()) return;
        auto it = sessions.find(c.sessionKey);
        c.sessionKey.clear();
        c.hasPresence = false;
        if (it == sessions.end()) return;
        Session& s = it->second;
        s.members.erase(std::remove(s.members.begin(), s.members.end(), c.id), s.members.end());
        if (s.host != c.id && dropped) {
            Session::AwayMember a;
            a.oldId = c.id;
            a.login = c.login;
            a.color = c.color;
            a.since = Now();
            s.away.push_back(std::move(a));
            Log("%s dropped from %s; holding their place for %.0f s", c.login.c_str(), s.repo.c_str(),
                kMemberGraceSeconds);
            return;
        }
        if (s.host == c.id && dropped && (!s.members.empty() || !s.away.empty())) {
            // A dropped connection (Wi-Fi blip, sleep) rather than leaving: hold the session
            // so the host can come back. Members keep their scene and pause until then.
            s.host = 0;
            s.hostAway = true;
            s.hostAwaySince = Now();
            Net::Writer left = BeginMessage(Msg::MemberLeft);
            left.writeUInt32(c.id);
            broadcast(s, left);
            broadcast(s, BeginMessage(Msg::HostAway));
            Log("host of %s dropped; holding the session for %.0f s", s.repo.c_str(), kHostGraceSeconds);
            return;
        }
        if (s.host == c.id) {
            // Host-authoritative: without the host there is no project to collaborate on.
            Net::Writer w = BeginMessage(Msg::SessionEnded);
            w.writeString(hostReason);
            for (ConnId member : s.members) {
                ws.send(member, w.data());
                if (ClientState* m = client(member)) {
                    m->sessionKey.clear();
                    m->hasPresence = false;
                }
            }
            Log("session %s ended (%s)", s.repo.c_str(), hostReason);
            sessions.erase(it);
            return;
        }
        Net::Writer w = BeginMessage(Msg::MemberLeft);
        w.writeUInt32(c.id);
        broadcast(s, w);
        Log("%s left %s", c.login.c_str(), s.repo.c_str());
    }

    uint8_t freeColor(const Session& s) {
        uint32_t used = 0;
        for (ConnId id : s.members) {
            if (ClientState* m = client(id)) used |= 1u << (m->color % kPaletteSize);
        }
        for (const Session::AwayMember& a : s.away) used |= 1u << (a.color % kPaletteSize);
        for (uint8_t i = 0; i < kPaletteSize; ++i) {
            if (!(used & (1u << i))) return i;
        }
        return static_cast<uint8_t>(s.members.size() % kPaletteSize);
    }

    void enterSession(ClientState& c, Session& s, int presetColor = -1) {
        c.color = presetColor >= 0 ? static_cast<uint8_t>(presetColor) : freeColor(s);
        c.sessionKey = s.key;
        c.hasPresence = false;
        s.members.push_back(c.id);

        Net::Writer joined = BeginMessage(Msg::SessionJoined);
        joined.writeString(s.repo);
        joined.writeString(s.projectName);
        joined.writeUInt32(s.host);
        joined.writeUInt32(static_cast<uint32_t>(s.members.size()));
        for (ConnId id : s.members) {
            if (ClientState* m = client(id)) WriteMember(joined, memberOf(*m, s));
        }
        send(c.id, joined);

        Net::Writer announce = BeginMessage(Msg::MemberJoined);
        WriteMember(announce, memberOf(c, s));
        broadcast(s, announce, c.id);

        // The newcomer sees everyone's camera immediately instead of after their next move.
        for (ConnId id : s.members) {
            ClientState* m = client(id);
            if (!m || id == c.id || !m->hasPresence) continue;
            Net::Writer p = BeginMessage(Msg::PresenceUpdate);
            p.writeUInt32(id);
            WritePresence(p, m->presence);
            send(c.id, p);
        }
    }

    // --- Requests ---

    void onMessage(ConnId id, const std::vector<uint8_t>& data) {
        ClientState* c = client(id);
        if (!c || data.empty()) return;
        c->lastSeen = Now();
        Net::Reader r(data.data() + 1, data.size() - 1);
        const Msg type = static_cast<Msg>(data[0]);

        if (!c->authed) {
            if (type != Msg::Hello || c->authPending) {
                sendError(id, ErrorCode::NotAuthenticated);
                ws.close(id);
                return;
            }
            const uint16_t version = r.readUInt16();
            std::string token = r.readString();
            if (r.failed() || version != kProtocolVersion) {
                sendError(id, ErrorCode::BadProtocol,
                          "ModuNet protocol mismatch (server " + std::to_string(kProtocolVersion) + ", editor " +
                              std::to_string(version) + "). Update the editor or the server.");
                ws.close(id);
                return;
            }
            c->authPending = true;
            c->token = token;
            const ModuNetServer::ForgejoConfig cfg = forgejo;
            jobs.run([cfg, token, id]() {
                JobResult res;
                res.kind = JobResult::Kind::Auth;
                res.conn = id;
                res.user = ModuNetServer::FetchUser(cfg, token);
                return res;
            });
            return;
        }

        switch (type) {
            case Msg::Ping:
                break;
            case Msg::ListSessions:
                requestList(*c);
                break;
            case Msg::HostSession:
            case Msg::JoinSession: {
                std::string repo = r.readString();
                std::string project = type == Msg::HostSession ? r.readString() : std::string();
                if (r.failed() || !IsValidRepoName(repo)) {
                    sendError(id, ErrorCode::BadProtocol, "Repository must look like owner/name.");
                    break;
                }
                if (!c->sessionKey.empty()) {
                    sendError(id, ErrorCode::AlreadyInSession);
                    break;
                }
                if (type == Msg::JoinSession && sessions.find(Lower(repo)) == sessions.end()) {
                    sendError(id, ErrorCode::SessionNotFound, "Nobody is hosting " + repo + " right now.");
                    break;
                }
                if (c->jobsPending >= kMaxJobsPerClient) break;
                ++c->jobsPending;
                const ModuNetServer::ForgejoConfig cfg = forgejo;
                const std::string token = c->token;
                const JobResult::Kind kind = type == Msg::HostSession ? JobResult::Kind::Host : JobResult::Kind::Join;
                project = ClampString(project, kMaxNameBytes);
                jobs.run([cfg, token, id, repo, project, kind]() {
                    JobResult res;
                    res.kind = kind;
                    res.conn = id;
                    res.repo = repo;
                    res.projectName = project;
                    res.access = ModuNetServer::CheckRepoAccess(cfg, token, repo, &res.canonicalRepo);
                    return res;
                });
                break;
            }
            case Msg::LeaveSession:
                leaveSession(*c, "The host ended the session");
                break;
            case Msg::Presence: {
                Presence p = ReadPresence(r);
                if (r.failed() || c->sessionKey.empty()) break;
                auto it = sessions.find(c->sessionKey);
                if (it == sessions.end()) break;
                c->presence = p;
                c->hasPresence = true;
                Net::Writer w = BeginMessage(Msg::PresenceUpdate);
                w.writeUInt32(id);
                WritePresence(w, p);
                broadcast(it->second, w, id);
                break;
            }
            case Msg::Chat: {
                std::string text = ClampString(r.readString(), kMaxChatBytes);
                if (r.failed() || text.empty()) break;
                auto it = sessions.find(c->sessionKey);
                if (it == sessions.end()) {
                    sendError(id, ErrorCode::NotInSession);
                    break;
                }
                Net::Writer w = BeginMessage(Msg::ChatMessage);
                w.writeUInt32(id);
                w.writeString(c->login);
                w.writeString(text);
                w.writeUInt64(static_cast<uint64_t>(std::time(nullptr)));
                broadcast(it->second, w);
                break;
            }
            case Msg::Relay: {
                const RelayTarget target = static_cast<RelayTarget>(r.readUInt8());
                const ClientId targetClient = r.readUInt32();
                const uint8_t channel = r.readUInt8();
                const uint32_t size = r.readUInt32();
                if (r.failed() || size != r.bytesRemaining()) break;
                auto it = sessions.find(c->sessionKey);
                if (it == sessions.end()) break;
                Session& s = it->second;
                Net::Writer w = BeginMessage(Msg::RelayMessage);
                w.writeUInt32(id);
                w.writeUInt8(channel);
                w.writeUInt32(size);
                if (size) w.writeBytes(data.data() + (data.size() - size), size);
                if (target == RelayTarget::Others) {
                    broadcast(s, w, id);
                } else if (target == RelayTarget::Host) {
                    if (s.host != id) send(s.host, w);
                } else if (target == RelayTarget::Client) {
                    if (std::find(s.members.begin(), s.members.end(), targetClient) != s.members.end()) {
                        send(targetClient, w);
                    } else {
                        for (Session::AwayMember& a : s.away) {
                            if (a.oldId == targetClient) hold(a, w.data());
                        }
                    }
                }
                break;
            }
            default:
                break;
        }
    }

    void requestList(ClientState& c) {
        const double now = Now();
        std::vector<std::string> unknown;
        for (const auto& kv : sessions) {
            auto cached = accessCache.find({c.id, kv.first});
            if (cached == accessCache.end() || now - cached->second.checkedAt > kAccessCacheSeconds) {
                unknown.push_back(kv.second.repo);
            }
        }
        if (unknown.empty()) {
            sendList(c);
            return;
        }
        if (c.jobsPending >= kMaxJobsPerClient) return;
        ++c.jobsPending;
        const ModuNetServer::ForgejoConfig cfg = forgejo;
        const std::string token = c.token;
        const ConnId id = c.id;
        jobs.run([cfg, token, id, unknown]() {
            JobResult res;
            res.kind = JobResult::Kind::List;
            res.conn = id;
            for (const std::string& repo : unknown) {
                const RepoAccess a = ModuNetServer::CheckRepoAccess(cfg, token, repo);
                if (a != RepoAccess::Unreachable) res.listAccess.emplace_back(Lower(repo), a == RepoAccess::Write);
            }
            return res;
        });
    }

    // Only sessions for repositories this user can push to: a session's existence alone
    // would otherwise leak private repository names to every signed-in user.
    void sendList(ClientState& c) {
        std::vector<SessionSummary> list;
        for (const auto& kv : sessions) {
            auto cached = accessCache.find({c.id, kv.first});
            if (cached == accessCache.end() || !cached->second.writable) continue;
            const Session& s = kv.second;
            SessionSummary sum;
            sum.repo = s.repo;
            sum.projectName = s.projectName;
            if (ClientState* h = client(s.host)) sum.hostName = h->login;
            else sum.hostName = s.hostLogin + " (reconnecting)";
            sum.memberCount = static_cast<uint16_t>(s.members.size());
            list.push_back(std::move(sum));
            if (list.size() >= kMaxSessionsListed) break;
        }
        Net::Writer w = BeginMessage(Msg::SessionList);
        w.writeUInt32(static_cast<uint32_t>(list.size()));
        for (const SessionSummary& s : list) WriteSessionSummary(w, s);
        send(c.id, w);
    }

    void handleJob(JobResult& res) {
        ClientState* c = client(res.conn);
        if (!c) return;  // disconnected while Forgejo was answering
        if (res.kind != JobResult::Kind::Auth && c->jobsPending > 0) --c->jobsPending;

        switch (res.kind) {
            case JobResult::Kind::Auth: {
                c->authPending = false;
                if (!res.user.ok) {
                    const ErrorCode code = res.user.unreachable ? ErrorCode::AuthUnavailable : ErrorCode::AuthFailed;
                    Log("sign-in failed from %s: %s", c->remote.c_str(), res.user.error.c_str());
                    sendError(c->id, code, res.user.error);
                    ws.close(c->id);
                    return;
                }
                c->authed = true;
                c->login = res.user.login;
                c->fullName = res.user.fullName;
                Log("%s signed in (%s)", c->login.c_str(), c->remote.c_str());
                Net::Writer w = BeginMessage(Msg::Welcome);
                w.writeUInt32(c->id);
                w.writeString(c->login);
                w.writeString(c->fullName);
                send(c->id, w);
                break;
            }
            case JobResult::Kind::List: {
                const double now = Now();
                for (const auto& kv : res.listAccess) accessCache[{c->id, kv.first}] = {kv.second, now};
                sendList(*c);
                break;
            }
            case JobResult::Kind::Host:
            case JobResult::Kind::Join: {
                if (res.access == RepoAccess::Unreachable) {
                    sendError(c->id, ErrorCode::AuthUnavailable);
                    return;
                }
                if (res.access == RepoAccess::NotFound) {
                    sendError(c->id, ErrorCode::RepoNotFound,
                              res.repo + " was not found on Forgejo (or the token lacks read:repository).");
                    return;
                }
                if (res.access == RepoAccess::ReadOnly) {
                    sendError(c->id, ErrorCode::NoAccess, "You need write access to " + res.repo + " to collaborate on it.");
                    return;
                }
                if (!c->sessionKey.empty()) {
                    sendError(c->id, ErrorCode::AlreadyInSession);
                    return;
                }
                const std::string repo = res.canonicalRepo.empty() ? res.repo : res.canonicalRepo;
                const std::string key = Lower(repo);
                accessCache[{c->id, key}] = {true, Now()};
                auto it = sessions.find(key);
                if (res.kind == JobResult::Kind::Host) {
                    if (it != sessions.end() && it->second.hostAway && it->second.hostLogin == c->login) {
                        // The host is back: same Forgejo user, same repository.
                        Session& s = it->second;
                        s.hostAway = false;
                        s.host = c->id;
                        Log("%s resumed hosting %s", c->login.c_str(), s.repo.c_str());
                        enterSession(*c, s);
                        Net::Writer back = BeginMessage(Msg::HostBack);
                        back.writeUInt32(c->id);
                        broadcast(s, back, c->id);
                        return;
                    }
                    if (it != sessions.end()) {
                        sendError(c->id, ErrorCode::SessionExists,
                                  repo + " is already being hosted; join it instead.");
                        return;
                    }
                    Session s;
                    s.key = key;
                    s.repo = repo;
                    s.projectName = res.projectName.empty() ? repo : res.projectName;
                    s.host = c->id;
                    s.hostLogin = c->login;
                    Session& stored = sessions[key] = std::move(s);
                    Log("%s is hosting %s", c->login.c_str(), repo.c_str());
                    enterSession(*c, stored);
                } else {
                    if (it == sessions.end()) {
                        sendError(c->id, ErrorCode::SessionNotFound, "Nobody is hosting " + repo + " right now.");
                        return;
                    }
                    Session& s = it->second;
                    auto back = std::find_if(s.away.begin(), s.away.end(),
                                             [&](const Session::AwayMember& a) { return a.login == c->login; });
                    if (back != s.away.end()) {
                        // Back within the grace window: same colour, and everything it missed.
                        Session::AwayMember a = std::move(*back);
                        s.away.erase(back);
                        Net::Writer left = BeginMessage(Msg::MemberLeft);
                        left.writeUInt32(a.oldId);
                        broadcast(s, left);
                        if (!a.overflowed) send(c->id, BeginMessage(Msg::SessionResumed));
                        enterSession(*c, s, a.color);
                        if (!a.overflowed) {
                            for (const std::vector<uint8_t>& m : a.held) ws.send(c->id, m);
                        }
                        Log("%s resumed in %s (%zu held message(s))", c->login.c_str(), repo.c_str(), a.held.size());
                        return;
                    }
                    Log("%s joined %s", c->login.c_str(), repo.c_str());
                    enterSession(*c, s);
                }
                break;
            }
        }
    }

    void sweepIdle() {
        const double now = Now();
        for (auto& kv : sessions) {
            Session& s = kv.second;
            for (size_t i = 0; i < s.away.size();) {
                if (now - s.away[i].since < kMemberGraceSeconds) {
                    ++i;
                    continue;
                }
                const ConnId oldId = s.away[i].oldId;
                Log("%s did not come back to %s", s.away[i].login.c_str(), s.repo.c_str());
                s.away.erase(s.away.begin() + static_cast<std::ptrdiff_t>(i));
                Net::Writer left = BeginMessage(Msg::MemberLeft);
                left.writeUInt32(oldId);
                broadcast(s, left);
            }
        }
        for (auto it = sessions.begin(); it != sessions.end();) {
            Session& s = it->second;
            if (!s.hostAway || now - s.hostAwaySince < kHostGraceSeconds) {
                ++it;
                continue;
            }
            Net::Writer w = BeginMessage(Msg::SessionEnded);
            w.writeString("The host did not come back");
            for (ConnId member : s.members) {
                ws.send(member, w.data());
                if (ClientState* m = client(member)) {
                    m->sessionKey.clear();
                    m->hasPresence = false;
                }
            }
            Log("session %s ended (host did not come back)", s.repo.c_str());
            it = sessions.erase(it);
        }
        // Each connection is closed once, with the reason that applies.
        std::vector<std::pair<ConnId, bool>> stale;  // (id, missed the auth deadline)
        for (const auto& kv : clients) {
            const ClientState& c = kv.second;
            if (!c.authed && !c.authPending && now - c.connectedAt > kAuthDeadlineSeconds) {
                stale.emplace_back(c.id, true);
            } else if (now - c.lastSeen > kClientTimeoutSeconds) {
                stale.emplace_back(c.id, false);
            }
        }
        for (const auto& entry : stale) {
            if (entry.second) {
                Log("closing an unauthenticated connection (%u): no login within %.0f s", entry.first,
                    static_cast<double>(kAuthDeadlineSeconds));
            } else {
                Log("closing a silent connection (%u): no message for %.0f s", entry.first,
                    static_cast<double>(kClientTimeoutSeconds));
            }
            ws.close(entry.first);
        }
    }
};

void OnSignal(int) { g_stop = true; }

const char* Env(const char* name) {
    const char* v = std::getenv(name);
    return v && *v ? v : nullptr;
}

void PrintUsage() {
    std::printf(
        "ModuNetServer - live collaboration server for the Modularity editor\n\n"
        "Usage: ModuNetServer [options]\n"
        "  --forgejo URL          Local Forgejo base URL, plain http (default http://127.0.0.1:3000)\n"
        "  --forgejo-public URL   Public Forgejo URL shown to users for creating tokens\n"
        "  --bind ADDRESS         IPv4 address to listen on (default 127.0.0.1)\n"
        "  --port PORT            Port to listen on (default 7420)\n"
        "  --max-message-mb N     Largest accepted message in MiB (default 64)\n\n"
        "Every option can also come from the environment: MODUNET_FORGEJO, MODUNET_FORGEJO_PUBLIC,\n"
        "MODUNET_BIND, MODUNET_PORT, MODUNET_MAX_MESSAGE_MB. Flags win over the environment.\n");
}

}  // namespace

int main(int argc, char** argv) {
    std::string forgejoUrl = Env("MODUNET_FORGEJO") ? Env("MODUNET_FORGEJO") : "http://127.0.0.1:3000";
    std::string forgejoPublic = Env("MODUNET_FORGEJO_PUBLIC") ? Env("MODUNET_FORGEJO_PUBLIC") : "";
    ModuNetServer::WsServer::Options opts;
    if (Env("MODUNET_BIND")) opts.bindAddress = Env("MODUNET_BIND");
    if (Env("MODUNET_PORT")) opts.port = std::atoi(Env("MODUNET_PORT"));
    if (Env("MODUNET_MAX_MESSAGE_MB")) opts.maxMessageBytes = size_t(std::atoi(Env("MODUNET_MAX_MESSAGE_MB"))) << 20;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        auto next = [&](const char* name) -> std::string {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "%s needs a value\n", name);
                std::exit(2);
            }
            return argv[++i];
        };
        if (arg == "--help" || arg == "-h") {
            PrintUsage();
            return 0;
        } else if (arg == "--forgejo") {
            forgejoUrl = next("--forgejo");
        } else if (arg == "--forgejo-public") {
            forgejoPublic = next("--forgejo-public");
        } else if (arg == "--bind") {
            opts.bindAddress = next("--bind");
        } else if (arg == "--port") {
            opts.port = std::atoi(next("--port").c_str());
        } else if (arg == "--max-message-mb") {
            opts.maxMessageBytes = size_t(std::atoi(next("--max-message-mb").c_str())) << 20;
        } else {
            std::fprintf(stderr, "Unknown option: %s\n\n", arg.c_str());
            PrintUsage();
            return 2;
        }
    }
    if (opts.maxMessageBytes == 0 || opts.maxMessageBytes > kMaxMessageBytes) opts.maxMessageBytes = kMaxMessageBytes;

    Server server;
    std::string error;
    if (!ModuNetServer::ParseForgejoUrl(forgejoUrl, server.forgejo, error)) {
        std::fprintf(stderr, "%s\n", error.c_str());
        return 2;
    }
    server.forgejo.publicUrl = forgejoPublic;
    if (!server.jobs.init()) {
        std::fprintf(stderr, "could not create the job pipe\n");
        return 1;
    }
    server.wire();
    if (!server.ws.start(opts, error)) {
        std::fprintf(stderr, "%s\n", error.c_str());
        return 1;
    }

    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, OnSignal);
    signal(SIGTERM, OnSignal);

    Log("ModuNet server (protocol %u) listening on ws://%s:%d, Forgejo at %s", kProtocolVersion,
        opts.bindAddress.c_str(), opts.port, forgejoUrl.c_str());

    // Probe Forgejo once so a wrong --forgejo shows up in the log right away, not on first sign-in.
    {
        const ModuNetServer::ForgejoUser probe = ModuNetServer::FetchUser(server.forgejo, "modunet-startup-probe");
        if (probe.unreachable) Log("warning: Forgejo not reachable yet: %s", probe.error.c_str());
    }

    double lastSweep = Now();
    while (!g_stop) {
        if (server.ws.pollOnce(1000, server.jobs.fd())) {
            std::deque<JobResult> done = server.jobs.drain();
            for (JobResult& r : done) server.handleJob(r);
        }
        if (Now() - lastSweep > 1.0) {
            server.sweepIdle();
            lastSweep = Now();
        }
    }
    Log("shutting down");
    return 0;
}
