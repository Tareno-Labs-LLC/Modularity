// ModuNet file sync: project files (textures, models, scripts, audio, terrain sidecars...)
// changed during a live session.
//
// What counts as "changed" comes from Version Control, not a watcher of our own: a file is
// worth syncing exactly when git reports it as differing from the last check-in, and git
// already knows what the project ignores. Scene files are left out (scenes sync live,
// object by object, in ModuNetSceneSync.cpp).
//
// Joining
//   Both clones are expected to be on the same commit. The joiner sends its commit and its
//   own changed paths; the host answers with its version of every file either side has
//   changed (or a delete where the host has none), and only then the scene snapshot, so
//   the files a scene refers to are on disk before it loads. A joiner file about to be
//   overwritten or deleted that it had changed itself is copied to .modunet/backups/ first.
//   Different commits get a warning: pull in Version Control so the clones match.
//
// Live
//   Every couple of seconds Version Control refreshes; any change whose size or time moved
//   since we last sent or received it is streamed to everyone in chunks, throttled by the
//   socket's send queue so a large file never sits in memory faster than the upload drains.
//   Received files are written to a temporary name and renamed into place when complete,
//   and remembered, so their appearance in git status is not echoed back.
//
// Wire (RelayChannel::kFiles), paths repository-relative with '/':
//   kChunk       string path, u64 totalSize, u64 offset, u32 n, n bytes
//   kDelete      string path
//   kSyncRequest string headHash, u32 count, string path * count      joiner -> host
//   kSyncInfo    string hostHead, u8 sameHead, u32 fileCount            host -> joiner

#include "Engine.h"

#if !MODULARITY_RUNTIME_ONLY

#include "ModuNet/ModuNetProtocol.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fstream>
#include <unordered_map>
#include <unordered_set>

namespace {

namespace FileOp {
constexpr uint8_t kChunk = 1;
constexpr uint8_t kDelete = 2;
constexpr uint8_t kSyncRequest = 3;
constexpr uint8_t kSyncInfo = 4;
}  // namespace FileOp

constexpr size_t kChunkBytes = 2u << 20;           // per relay message
constexpr size_t kMaxQueuedSendBytes = 8u << 20;   // hold new chunks while the socket has this much
constexpr uint64_t kMaxFileBytes = 2ull << 30;     // larger files are left to Version Control
constexpr double kRefreshInterval = 2.0;
constexpr double kCompareInterval = 0.5;
constexpr long long kTimeToleranceSeconds = 2;     // git status times are second-granular

// Git speaks UTF-8 with '/' separators (same rule as VersionControl.cpp).
fs::path FromUtf8(const std::string& text) {
#ifdef _WIN32
    return fs::u8path(text);
#else
    return fs::path(text);
#endif
}

double NowSeconds() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

struct Stamp {
    uint64_t size = 0;
    long long modified = 0;  // seconds; 0 = file gone
    bool same(const Stamp& o) const {
        if ((modified == 0) != (o.modified == 0)) return false;
        if (modified == 0) return true;
        const long long dt = modified > o.modified ? modified - o.modified : o.modified - modified;
        return size == o.size && dt <= kTimeToleranceSeconds;
    }
};

struct Outgoing {
    std::string path;
    ModuNet::RelayTarget target = ModuNet::RelayTarget::Others;
    ModuNet::ClientId to = ModuNet::kInvalidClientId;
    bool remove = false;
    // Streaming state, set when the first chunk goes out.
    bool started = false;
    uint64_t total = 0;
    uint64_t offset = 0;
    std::ifstream in;
};

struct Incoming {
    fs::path temp;
    std::ofstream out;
    uint64_t total = 0;
    uint64_t received = 0;
};

struct FileSyncState {
    std::string session;
    bool ready = false;
    uint32_t generation = 0;
    std::unordered_map<std::string, Stamp> known;  // last version sent or received, per path
    std::unordered_set<std::string> lastChanged;   // git's changed paths at the last compare
    std::unordered_set<std::string> ownChanges;    // joiner's own edits when it joined
    std::deque<Outgoing> queue;
    std::unordered_map<std::string, Incoming> incoming;
    double lastRefresh = 0.0;
    double lastCompare = 0.0;
    bool requestSent = false;
    uint32_t expectedFiles = 0;
    uint32_t receivedFiles = 0;
    uint32_t sentFiles = 0;
    std::string warning;
    bool wasPlaying = false;
    double rebaselineAt = 0.0;
};

FileSyncState& State() {
    static FileSyncState state;
    return state;
}

std::string Lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool EndsWith(const std::string& s, const char* suffix) {
    const size_t n = std::strlen(suffix);
    return s.size() >= n && s.compare(s.size() - n, n, suffix) == 0;
}

// A received file may only be written or deleted at a real location inside the clone: no
// folder on the way may be a symlink (or a junction, which canonical resolves), so a link
// committed or synced earlier cannot carry a write out of the project.
bool InsideCloneWithoutLinks(const fs::path& root, const fs::path& relative) {
    std::error_code ec;
    fs::path current = root;
    const fs::path parent = relative.parent_path();
    for (const fs::path& part : parent) {
        current /= part;
        const fs::file_status status = fs::symlink_status(current, ec);
        if (ec || !fs::exists(status)) break;  // nothing below this exists yet
        if (fs::is_symlink(status)) return false;
    }
    const fs::path file = root / relative;
    if (fs::is_symlink(fs::symlink_status(file, ec))) return false;

    ec.clear();
    const fs::path canonicalRoot = fs::weakly_canonical(root, ec);
    if (ec) return false;
    const fs::path canonicalFile = fs::weakly_canonical(file, ec);
    if (ec) return false;
    auto rootIt = canonicalRoot.begin();
    auto fileIt = canonicalFile.begin();
    for (; rootIt != canonicalRoot.end(); ++rootIt, ++fileIt) {
        if (rootIt->empty()) continue;
        if (fileIt == canonicalFile.end() || *rootIt != *fileIt) return false;
    }
    return fileIt != canonicalFile.end();
}

// Windows device names, which open the device rather than a file in any folder and with
// any extension ("nul.png").
bool IsWindowsDeviceName(const std::string& lowerSegment) {
    std::string stem = lowerSegment.substr(0, lowerSegment.find('.'));
    while (!stem.empty() && stem.back() == ' ') stem.pop_back();
    static const char* kNames[] = {"con", "prn", "aux", "nul", "conin$", "conout$",
                                   "com1", "com2", "com3", "com4", "com5", "com6", "com7", "com8", "com9",
                                   "lpt1", "lpt2", "lpt3", "lpt4", "lpt5", "lpt6", "lpt7", "lpt8", "lpt9"};
    for (const char* name : kNames) {
        if (stem == name) return true;
    }
    return false;
}

// Also the guard on every path that arrives from the network: relative, no traversal,
// nothing outside the clone's own files.
bool Syncable(const std::string& path) {
    if (path.empty() || path.size() > 1024 || path[0] == '/' || path.find('\\') != std::string::npos ||
        path.find(':') != std::string::npos || path.find('\0') != std::string::npos) {
        return false;
    }
    for (const char ch : path) {
        if (static_cast<unsigned char>(ch) < 0x20 || ch == 0x7f) return false;
    }
    size_t start = 0;
    while (start <= path.size()) {
        size_t end = path.find('/', start);
        if (end == std::string::npos) end = path.size();
        const std::string segment = path.substr(start, end - start);
        if (segment.empty() || segment == "." || segment == "..") return false;
        // Windows drops trailing dots and spaces (".git." and ".git " are ".git") and
        // answers to 8.3 short names ("GIT~1" can be ".git"), so neither may reach the disk.
        if (segment.back() == '.' || segment.back() == ' ') return false;
        const std::string lowerSegment = Lower(segment);
        if (lowerSegment == ".git" || lowerSegment.compare(0, 4, "git~") == 0) return false;
        if (IsWindowsDeviceName(lowerSegment)) return false;
        start = end + 1;
    }
    const std::string lower = Lower(path);
    if (lower.compare(0, 5, ".git/") == 0 || lower.find("/.git/") != std::string::npos) return false;
    if (lower.find(".modunet/") != std::string::npos || lower.find(".modusplit/") != std::string::npos) return false;
    if (EndsWith(lower, ".scene") || EndsWith(lower, ".bak") || EndsWith(lower, ".modunet-part")) return false;
    return true;
}

long long ToSeconds(const fs::file_time_type& t) {
    using namespace std::chrono;
    const auto sys = time_point_cast<system_clock::duration>(t - fs::file_time_type::clock::now() + system_clock::now());
    return static_cast<long long>(system_clock::to_time_t(sys));
}

Stamp StatFile(const fs::path& file) {
    Stamp stamp;
    std::error_code ec;
    const fs::directory_entry entry(file, ec);
    if (ec || !entry.is_regular_file(ec)) return stamp;
    stamp.size = entry.file_size(ec);
    const auto t = entry.last_write_time(ec);
    if (!ec) stamp.modified = ToSeconds(t);
    return stamp;
}

}  // namespace

struct ModuNetFileSyncAccess {
    static fs::path RepoRoot(const Engine& e) {
        const VcSnapshot& snap = e.versionControl.snapshot();
        return snap.isRepo ? snap.repoRoot : fs::path();
    }

    static void Send(Engine& e, const Net::Writer& w, ModuNet::RelayTarget target, ModuNet::ClientId to) {
        e.moduNet.sendRelay(target, to, ModuNet::RelayChannel::kFiles, w.data());
    }

    static void Enqueue(const std::string& path, bool remove, ModuNet::RelayTarget target, ModuNet::ClientId to) {
        FileSyncState& s = State();
        // A newer version of a file still waiting to go out replaces the queued one.
        for (Outgoing& o : s.queue) {
            if (o.path == path && o.target == target && o.to == to && !o.started) {
                o.remove = remove;
                return;
            }
        }
        Outgoing o;
        o.path = path;
        o.remove = remove;
        o.target = target;
        o.to = to;
        s.queue.push_back(std::move(o));
    }

    // --- Outgoing ---------------------------------------------------------------------

    static void Pump(Engine& e) {
        FileSyncState& s = State();
        const fs::path root = RepoRoot(e);
        if (root.empty()) return;
        std::vector<char> buffer;
        while (!s.queue.empty() && e.moduNet.queuedSendBytes() < kMaxQueuedSendBytes) {
            Outgoing& o = s.queue.front();
            if (o.remove) {
                Net::Writer w;
                w.writeUInt8(FileOp::kDelete);
                w.writeString(o.path);
                Send(e, w, o.target, o.to);
                s.queue.pop_front();
                continue;
            }
            if (!o.started) {
                const fs::path file = root / FromUtf8(o.path);
                std::error_code ec;
                const uint64_t size = fs::file_size(file, ec);
                if (ec || size > kMaxFileBytes) {
                    if (!ec) {
                        e.addConsoleMessage("ModuNet: " + o.path + " is too large to sync live; check it in instead.",
                                            ConsoleMessageType::Warning);
                    }
                    s.queue.pop_front();
                    continue;
                }
                o.in.open(file, std::ios::binary);
                if (!o.in) {
                    s.queue.pop_front();
                    continue;
                }
                o.started = true;
                o.total = size;
                o.offset = 0;
            }
            const size_t n = static_cast<size_t>(std::min<uint64_t>(kChunkBytes, o.total - o.offset));
            buffer.resize(n);
            if (n > 0 && !o.in.read(buffer.data(), static_cast<std::streamsize>(n))) {
                s.queue.pop_front();  // file changed under us; the next compare sends it again
                continue;
            }
            Net::Writer w;
            w.reserve(n + o.path.size() + 32);
            w.writeUInt8(FileOp::kChunk);
            w.writeString(o.path);
            w.writeUInt64(o.total);
            w.writeUInt64(o.offset);
            w.writeUInt32(static_cast<uint32_t>(n));
            if (n > 0) w.writeBytes(buffer.data(), n);
            Send(e, w, o.target, o.to);
            o.offset += n;
            if (o.offset >= o.total) {
                ++s.sentFiles;
                s.queue.pop_front();
            }
        }
    }

    // --- Change detection -------------------------------------------------------------

    static void Compare(Engine& e, bool send) {
        FileSyncState& s = State();
        const VcSnapshot& snap = e.versionControl.snapshot();
        if (!snap.isRepo) return;
        std::unordered_set<std::string> current;
        current.reserve(snap.changes.size());
        for (const VcChange& change : snap.changes) {
            if (!Syncable(change.path) || change.kind == VcChangeKind::Conflicted) continue;
            current.insert(change.path);
            Stamp stamp;
            stamp.size = change.size;
            stamp.modified = static_cast<long long>(change.modified);
            if (change.kind == VcChangeKind::Deleted) stamp.modified = 0;
            auto it = s.known.find(change.path);
            if (it != s.known.end() && it->second.same(stamp)) continue;
            s.known[change.path] = stamp;
            if (send) Enqueue(change.path, stamp.modified == 0, ModuNet::RelayTarget::Others, ModuNet::kInvalidClientId);
        }
        // A path git stopped reporting went back to its checked-in content (or was checked in).
        for (const std::string& path : s.lastChanged) {
            if (current.count(path)) continue;
            const Stamp stamp = StatFile(snap.repoRoot / FromUtf8(path));
            auto it = s.known.find(path);
            if (it != s.known.end() && it->second.same(stamp)) continue;
            s.known[path] = stamp;
            if (send) Enqueue(path, stamp.modified == 0, ModuNet::RelayTarget::Others, ModuNet::kInvalidClientId);
        }
        s.lastChanged.swap(current);
    }

    // --- Incoming ---------------------------------------------------------------------

    static void BackupIfOwn(Engine& e, const std::string& path, const fs::path& file) {
        FileSyncState& s = State();
        if (!s.ownChanges.count(path)) return;
        s.ownChanges.erase(path);
        std::error_code ec;
        if (!fs::exists(file, ec)) return;
        const fs::path backup = e.projectManager.currentProject.projectPath / ".modunet" / "backups" / "files" /
                                FromUtf8(path);
        fs::create_directories(backup.parent_path(), ec);
        fs::copy_file(file, backup, fs::copy_options::overwrite_existing, ec);
        if (!ec) {
            e.addConsoleMessage("ModuNet: your local " + path + " was replaced by the host's; yours is in " +
                                    backup.string(), ConsoleMessageType::Warning);
        }
    }

    static void AfterFileArrived(Engine& e, const std::string& path, const fs::path& file) {
        // Let the editor pick the new content up where it can.
        const std::string ext = Lower(file.extension().string());
        std::error_code ec;
        const fs::path rel = fs::relative(file, e.projectManager.currentProject.projectPath, ec);
        e.renderer.invalidateTexture(file.string());
        e.renderer.invalidateTexture(path);
        if (!ec) {
            e.renderer.invalidateTexture(rel.generic_string());
            e.renderer.invalidateTexture(rel.string());
        }
        if (ext == ".moducpp" || ext == ".cpp" || ext == ".c" || ext == ".cc") {
            // Code from another machine is never built on its own: hold it back from
            // auto-compile until this user compiles it.
            fs::path abs = fs::absolute(file, ec);
            if (ec) abs = file;
            e.autoCompileHeldScripts.insert(abs.lexically_normal().string());
            e.addConsoleMessage("ModuNet: " + path +
                                    " was changed by a collaborator. It won't compile on its own; look it over and "
                                    "press Compile when you're happy with it.",
                                ConsoleMessageType::Warning);
        } else if (ext == ".fbx" || ext == ".obj" || ext == ".gltf" || ext == ".glb" || ext == ".dae" || ext == ".blend") {
            e.addConsoleMessage("ModuNet: " + path + " was updated by a collaborator; reopen the scene to see the new model.",
                                ConsoleMessageType::Info);
        }
    }

    static void ApplyChunk(Engine& e, Net::Reader& r) {
        FileSyncState& s = State();
        const std::string path = r.readString();
        const uint64_t total = r.readUInt64();
        const uint64_t offset = r.readUInt64();
        const uint32_t n = r.readUInt32();
        if (r.failed() || !Syncable(path) || total > kMaxFileBytes || n > r.bytesRemaining() || offset + n > total) return;
        const fs::path root = RepoRoot(e);
        if (root.empty()) return;
        const fs::path file = root / FromUtf8(path);

        if (offset == 0) {
            if (!InsideCloneWithoutLinks(root, FromUtf8(path))) {
                e.addConsoleMessage("ModuNet: ignored " + path + " from a collaborator; it would be written through a link "
                                    "or outside the project.", ConsoleMessageType::Warning);
                return;
            }
            Incoming in;
            in.temp = file;
            in.temp += ".modunet-part";
            std::error_code ec;
            fs::create_directories(file.parent_path(), ec);
            // Never write through whatever already sits at the temporary name (a symlink would
            // be followed by the open below).
            fs::remove(in.temp, ec);
            in.out.open(in.temp, std::ios::binary | std::ios::trunc);
            if (!in.out) {
                e.addConsoleMessage("ModuNet: could not write " + path, ConsoleMessageType::Error);
                return;
            }
            in.total = total;
            s.incoming[path] = std::move(in);
        }
        auto it = s.incoming.find(path);
        if (it == s.incoming.end() || it->second.received != offset || it->second.total != total) return;
        Incoming& in = it->second;
        if (n > 0) {
            std::vector<char> bytes(n);
            if (!r.readBytes(bytes.data(), n)) return;
            in.out.write(bytes.data(), n);
        }
        in.received += n;
        if (in.received < in.total) return;

        in.out.close();
        const fs::path temp = in.temp;
        const bool ok = static_cast<bool>(in.out);
        s.incoming.erase(it);
        std::error_code ec;
        if (!ok) {
            fs::remove(temp, ec);
            return;
        }
        if (!InsideCloneWithoutLinks(root, FromUtf8(path))) {
            // A folder on the way was swapped for a link while the file was arriving.
            fs::remove(temp, ec);
            return;
        }
        BackupIfOwn(e, path, file);
        fs::rename(temp, file, ec);
        if (ec) {
            fs::remove(file, ec);
            fs::rename(temp, file, ec);
        }
        if (ec) {
            e.addConsoleMessage("ModuNet: could not replace " + path + ": " + ec.message(), ConsoleMessageType::Error);
            fs::remove(temp, ec);
            return;
        }
        s.known[path] = StatFile(file);
        ++s.receivedFiles;
        AfterFileArrived(e, path, file);
    }

    static void ApplyDelete(Engine& e, Net::Reader& r) {
        FileSyncState& s = State();
        const std::string path = r.readString();
        if (r.failed() || !Syncable(path)) return;
        const fs::path root = RepoRoot(e);
        if (root.empty()) return;
        const fs::path file = root / FromUtf8(path);
        if (!InsideCloneWithoutLinks(root, FromUtf8(path))) return;
        BackupIfOwn(e, path, file);
        std::error_code ec;
        fs::remove(file, ec);
        s.known[path] = Stamp{};
        ++s.receivedFiles;
    }

    // Host: the joiner's request. Send everything either side changed since the commit.
    static void AnswerSyncRequest(Engine& e, ModuNet::ClientId from, Net::Reader& r) {
        const std::string joinerHead = r.readString();
        const uint32_t count = r.readUInt32();
        if (r.failed() || count > 200000) return;
        std::unordered_set<std::string> paths;
        for (uint32_t i = 0; i < count && !r.failed(); ++i) {
            std::string p = r.readString();
            if (Syncable(p)) paths.insert(std::move(p));
        }
        const VcSnapshot& snap = e.versionControl.snapshot();
        if (!snap.isRepo) return;
        for (const VcChange& change : snap.changes) {
            if (Syncable(change.path) && change.kind != VcChangeKind::Conflicted) paths.insert(change.path);
        }
        std::vector<std::string> ordered(paths.begin(), paths.end());
        std::sort(ordered.begin(), ordered.end());

        Net::Writer info;
        info.writeUInt8(FileOp::kSyncInfo);
        info.writeString(snap.headHash);
        info.writeUInt8(joinerHead == snap.headHash ? 1 : 0);
        info.writeUInt32(static_cast<uint32_t>(ordered.size()));
        Send(e, info, ModuNet::RelayTarget::Client, from);

        for (const std::string& path : ordered) {
            std::error_code ec;
            const bool exists = fs::is_regular_file(snap.repoRoot / FromUtf8(path), ec);
            Enqueue(path, !exists, ModuNet::RelayTarget::Client, from);
        }
    }

    static void SendSyncRequest(Engine& e) {
        FileSyncState& s = State();
        const VcSnapshot& snap = e.versionControl.snapshot();
        Net::Writer w;
        w.writeUInt8(FileOp::kSyncRequest);
        w.writeString(snap.isRepo ? snap.headHash : std::string());
        std::vector<std::string> own;
        if (snap.isRepo) {
            for (const VcChange& change : snap.changes) {
                if (Syncable(change.path)) own.push_back(change.path);
            }
        }
        w.writeUInt32(static_cast<uint32_t>(own.size()));
        for (const std::string& p : own) w.writeString(p);
        s.ownChanges.clear();
        s.ownChanges.insert(own.begin(), own.end());
        Send(e, w, ModuNet::RelayTarget::Host, ModuNet::kInvalidClientId);
        s.requestSent = true;
        s.receivedFiles = 0;
        s.expectedFiles = 0;
    }

    // --- Lifecycle --------------------------------------------------------------------

    static void Reset() {
        FileSyncState& s = State();
        for (auto& kv : s.incoming) {
            kv.second.out.close();
            std::error_code ec;
            fs::remove(kv.second.temp, ec);
        }
        s = FileSyncState();
    }

    // .modunet/ holds backups that must never be checked in.
    static void EnsureIgnored(Engine& e) {
        const VcSnapshot& snap = e.versionControl.snapshot();
        if (!snap.isRepo) return;
        const fs::path gitignore = e.projectManager.currentProject.projectPath / ".gitignore";
        std::ifstream in(gitignore);
        std::string line;
        while (std::getline(in, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line == ".modunet/" || line == ".modunet" || line == "/.modunet/") return;
        }
        e.versionControl.ignore(".modunet/");
    }

    static void Update(Engine& e) {
        FileSyncState& s = State();
        if (!e.moduNet.inSession()) {
            if (!s.session.empty() && e.moduNet.rejoinTarget() != s.session) Reset();
            return;
        }
        const double now = NowSeconds();
        const bool joiner = !e.moduNet.isHost();

        if (s.session != e.moduNet.session()) {
            Reset();
            s.session = e.moduNet.session();
            s.generation = e.moduNet.sessionGeneration();
            EnsureIgnored(e);
            // What is already changed here is the starting point, not news.
            Compare(e, false);
            s.ready = true;
            if (joiner) SendSyncRequest(e);
        } else if (s.generation != e.moduNet.sessionGeneration()) {
            // Rejoined after a drop: send what changed here meanwhile, then catch up on the rest.
            s.generation = e.moduNet.sessionGeneration();
            Compare(e, true);
            // A resumed place means nothing was missed; otherwise catch up from the host.
            if (joiner && !e.moduNet.lastJoinResumed()) SendSyncRequest(e);
        }

        // Play mode writes whatever the game writes (saves, caches). None of it is an edit:
        // send nothing meanwhile, and take the result as the new starting point afterwards.
        if (e.isPlaying) {
            s.wasPlaying = true;
            Pump(e);  // what was queued before play (and a joiner's catch-up) still goes out
            return;
        }
        if (s.wasPlaying) {
            s.wasPlaying = false;
            e.versionControl.refresh(false);
            s.lastRefresh = now;
            s.rebaselineAt = now + 2.5;
        }
        if (s.rebaselineAt > 0.0) {
            if (now < s.rebaselineAt) return;
            s.rebaselineAt = 0.0;
            Compare(e, false);
        }

        if (now - s.lastRefresh >= kRefreshInterval && !e.versionControl.isBusy()) {
            s.lastRefresh = now;
            e.versionControl.refresh(false);
        }
        const bool paused = joiner && e.moduNet.hostAway();
        if (!paused && now - s.lastCompare >= kCompareInterval) {
            s.lastCompare = now;
            Compare(e, true);
        }
        if (!paused) Pump(e);
    }

    static void Handle(Engine& e, ModuNet::ClientId from, const std::vector<uint8_t>& payload) {
        FileSyncState& s = State();
        if (payload.empty() || s.session.empty()) return;
        if (const ModuNet::Client::RemoteMember* m = e.moduNet.findMember(from)) {
            if (m->hasPresence && m->presence.action == ModuNet::Action::Playing) return;
        }
        Net::Reader r(payload.data() + 1, payload.size() - 1);
        switch (payload[0]) {
            case FileOp::kChunk: ApplyChunk(e, r); break;
            case FileOp::kDelete: ApplyDelete(e, r); break;
            case FileOp::kSyncRequest:
                if (e.moduNet.isHost()) AnswerSyncRequest(e, from, r);
                break;
            case FileOp::kSyncInfo: {
                if (e.moduNet.isHost() || from != e.moduNet.sessionHostId()) break;
                const std::string hostHead = r.readString();
                const bool sameHead = r.readUInt8() != 0;
                s.expectedFiles = r.readUInt32();
                if (r.failed()) break;
                if (sameHead) {
                    s.warning.clear();
                } else {
                    s.warning = "Your clone is on a different check-in than the host's (" +
                                hostHead.substr(0, 8) +
                                "). Pull in Version Control so you have the same files, then rejoin.";
                    e.addConsoleMessage("ModuNet: " + s.warning, ConsoleMessageType::Warning);
                }
                break;
            }
            default:
                break;
        }
    }

    static bool PendingFor(ModuNet::ClientId client) {
        for (const Outgoing& o : State().queue) {
            if (o.target == ModuNet::RelayTarget::Client && o.to == client) return true;
        }
        return false;
    }

    static std::string Status() {
        const FileSyncState& s = State();
        if (!s.warning.empty()) return s.warning;
        if (s.requestSent && s.expectedFiles > 0 && s.receivedFiles < s.expectedFiles) {
            return "Receiving files from the host: " + std::to_string(s.receivedFiles) + " / " +
                   std::to_string(s.expectedFiles);
        }
        if (!s.queue.empty()) return "Sending " + std::to_string(s.queue.size()) + " file(s)...";
        return std::string();
    }
};

void Engine::updateModuNetFileSync() { ModuNetFileSyncAccess::Update(*this); }

void Engine::handleModuNetFileOps(ModuNet::ClientId from, const std::vector<uint8_t>& payload) {
    ModuNetFileSyncAccess::Handle(*this, from, payload);
}

void Engine::resetModuNetFileSync() { ModuNetFileSyncAccess::Reset(); }

bool Engine::moduNetFilesPendingFor(ModuNet::ClientId client) const { return ModuNetFileSyncAccess::PendingFor(client); }

std::string Engine::moduNetFileSyncStatus() const { return ModuNetFileSyncAccess::Status(); }

#endif  // !MODULARITY_RUNTIME_ONLY
