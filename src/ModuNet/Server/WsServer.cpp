#include "WsServer.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstring>

namespace ModuNetServer {

namespace {

constexpr size_t kMaxHandshakeBytes = 16 * 1024;
constexpr const char* kWsGuid = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";

double NowSeconds() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

bool SetNonBlocking(int fd) {
    const int flags = fcntl(fd, F_GETFL, 0);
    return flags >= 0 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

std::string Lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string Trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r')) --b;
    return s.substr(a, b - a);
}

const char* StatusText(int status) {
    switch (status) {
        case 200: return "OK";
        case 400: return "Bad Request";
        case 404: return "Not Found";
        case 426: return "Upgrade Required";
        default: return "Error";
    }
}

}  // namespace

// --- SHA-1 / Base64 (only for Sec-WebSocket-Accept) -----------------------------------

void Sha1(const uint8_t* data, size_t size, uint8_t out[20]) {
    uint32_t h[5] = {0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u, 0xC3D2E1F0u};
    std::vector<uint8_t> msg(data, data + size);
    const uint64_t bitLen = static_cast<uint64_t>(size) * 8u;
    msg.push_back(0x80);
    while (msg.size() % 64 != 56) msg.push_back(0);
    for (int i = 7; i >= 0; --i) msg.push_back(static_cast<uint8_t>(bitLen >> (i * 8)));
    auto rol = [](uint32_t v, int n) { return (v << n) | (v >> (32 - n)); };
    for (size_t chunk = 0; chunk < msg.size(); chunk += 64) {
        uint32_t w[80];
        for (int i = 0; i < 16; ++i) {
            w[i] = (uint32_t(msg[chunk + i * 4]) << 24) | (uint32_t(msg[chunk + i * 4 + 1]) << 16) |
                   (uint32_t(msg[chunk + i * 4 + 2]) << 8) | uint32_t(msg[chunk + i * 4 + 3]);
        }
        for (int i = 16; i < 80; ++i) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; ++i) {
            uint32_t f, k;
            if (i < 20) { f = (b & c) | (~b & d); k = 0x5A827999u; }
            else if (i < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1u; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDCu; }
            else { f = b ^ c ^ d; k = 0xCA62C1D6u; }
            const uint32_t t = rol(a, 5) + f + e + k + w[i];
            e = d; d = c; c = rol(b, 30); b = a; a = t;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
    }
    for (int i = 0; i < 5; ++i) {
        out[i * 4] = static_cast<uint8_t>(h[i] >> 24);
        out[i * 4 + 1] = static_cast<uint8_t>(h[i] >> 16);
        out[i * 4 + 2] = static_cast<uint8_t>(h[i] >> 8);
        out[i * 4 + 3] = static_cast<uint8_t>(h[i]);
    }
}

std::string Base64Encode(const uint8_t* data, size_t size) {
    static const char* kTable = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((size + 2) / 3 * 4);
    for (size_t i = 0; i < size; i += 3) {
        const uint32_t n = (uint32_t(data[i]) << 16) | (i + 1 < size ? uint32_t(data[i + 1]) << 8 : 0) |
                           (i + 2 < size ? uint32_t(data[i + 2]) : 0);
        out.push_back(kTable[(n >> 18) & 63]);
        out.push_back(kTable[(n >> 12) & 63]);
        out.push_back(i + 1 < size ? kTable[(n >> 6) & 63] : '=');
        out.push_back(i + 2 < size ? kTable[n & 63] : '=');
    }
    return out;
}

// --- Server --------------------------------------------------------------------------

WsServer::~WsServer() {
    for (auto& kv : conns) ::close(kv.second.fd);
    if (listenFd >= 0) ::close(listenFd);
}

bool WsServer::start(const Options& options, std::string& error) {
    opts = options;
    listenFd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listenFd < 0) {
        error = std::string("socket: ") + std::strerror(errno);
        return false;
    }
    const int one = 1;
    setsockopt(listenFd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in addr;
    std::memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(opts.port));
    if (inet_pton(AF_INET, opts.bindAddress.c_str(), &addr.sin_addr) != 1) {
        error = "invalid bind address: " + opts.bindAddress + " (use an IPv4 address)";
        return false;
    }
    if (::bind(listenFd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        error = "bind " + opts.bindAddress + ":" + std::to_string(opts.port) + ": " + std::strerror(errno);
        return false;
    }
    if (::listen(listenFd, 64) != 0 || !SetNonBlocking(listenFd)) {
        error = std::string("listen: ") + std::strerror(errno);
        return false;
    }
    return true;
}

bool WsServer::pollOnce(int timeoutMs, int extraFd) {
    std::vector<pollfd> fds;
    std::vector<ConnId> ids;
    fds.reserve(conns.size() + 2);
    ids.reserve(conns.size());
    fds.push_back({listenFd, POLLIN, 0});
    if (extraFd >= 0) fds.push_back({extraFd, POLLIN, 0});
    const size_t firstConn = fds.size();
    for (auto& kv : conns) {
        Conn& c = kv.second;
        short events = POLLIN;
        if (c.out.size() > c.outOffset) events |= POLLOUT;
        fds.push_back({c.fd, events, 0});
        ids.push_back(kv.first);
    }

    ::poll(fds.data(), fds.size(), timeoutMs);

    bool extraReady = false;
    if (fds[0].revents & POLLIN) acceptAll();
    if (extraFd >= 0 && (fds[1].revents & POLLIN)) extraReady = true;

    for (size_t i = firstConn; i < fds.size(); ++i) {
        auto it = conns.find(ids[i - firstConn]);
        if (it == conns.end()) continue;
        Conn& c = it->second;
        const short re = fds[i].revents;
        if (re & (POLLERR | POLLNVAL)) {
            fail(c, "socket error");
            continue;
        }
        if (re & (POLLIN | POLLHUP)) readFrom(c);
        if (re & POLLOUT) writeTo(c);
    }

    // Keep idle WebSockets warm through the Cloudflare edge, which drops silent ones.
    const double now = NowSeconds();
    for (auto& kv : conns) {
        Conn& c = kv.second;
        if (c.upgraded && !c.closing && now - c.lastPing >= opts.pingIntervalSeconds) {
            queueFrame(c, 0x9, nullptr, 0);
            c.lastPing = now;
            writeTo(c);
        }
        if (c.closing && c.out.size() <= c.outOffset) pendingDrops.push_back(c.id);
    }

    std::vector<ConnId> drops;
    drops.swap(pendingDrops);
    for (ConnId id : drops) drop(id);
    return extraReady;
}

void WsServer::acceptAll() {
    for (;;) {
        sockaddr_in addr;
        socklen_t len = sizeof(addr);
        const int fd = ::accept(listenFd, reinterpret_cast<sockaddr*>(&addr), &len);
        if (fd < 0) return;
        if (conns.size() >= opts.maxConnections || !SetNonBlocking(fd)) {
            ::close(fd);
            continue;
        }
        const int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        char ip[INET_ADDRSTRLEN] = {0};
        inet_ntop(AF_INET, &addr.sin_addr, ip, sizeof(ip));
        Conn c;
        c.fd = fd;
        c.id = nextId++;
        if (nextId == 0) nextId = 1;
        c.remote = ip;
        c.lastPing = NowSeconds();
        conns.emplace(c.id, std::move(c));
    }
}

void WsServer::readFrom(Conn& c) {
    uint8_t buf[64 * 1024];
    for (;;) {
        const ssize_t n = ::recv(c.fd, buf, sizeof(buf), 0);
        if (n > 0) {
            c.in.insert(c.in.end(), buf, buf + n);
            if (!c.upgraded && c.in.size() > kMaxHandshakeBytes) {
                fail(c, "handshake too large");
                return;
            }
            continue;
        }
        if (n == 0) {
            fail(c, c.closing ? "closed" : "peer closed the connection (no close frame)");
            break;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) break;
        if (errno == EINTR) continue;
        fail(c, std::strerror(errno));
        return;
    }
    if (c.closing) {
        c.in.clear();
        return;
    }
    if (!c.upgraded && !handleHandshake(c)) return;
    if (c.upgraded && !handleFrames(c)) {
        c.closing = true;
        c.in.clear();
    }
}

void WsServer::writeTo(Conn& c) {
    while (c.out.size() > c.outOffset) {
        const ssize_t n = ::send(c.fd, c.out.data() + c.outOffset, c.out.size() - c.outOffset, MSG_NOSIGNAL);
        if (n > 0) {
            c.outOffset += static_cast<size_t>(n);
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        if (n < 0 && errno == EINTR) continue;
        fail(c, n < 0 ? std::strerror(errno) : "send failed");
        return;
    }
    if (c.outOffset >= c.out.size()) {
        c.out.clear();
        c.outOffset = 0;
    } else if (c.outOffset > (1u << 20)) {
        c.out.erase(c.out.begin(), c.out.begin() + static_cast<std::ptrdiff_t>(c.outOffset));
        c.outOffset = 0;
    }
}

bool WsServer::handleHandshake(Conn& c) {
    static const char kEnd[] = "\r\n\r\n";
    auto end = std::search(c.in.begin(), c.in.end(), kEnd, kEnd + 4);
    if (end == c.in.end()) return false;  // need more bytes
    const std::string head(c.in.begin(), end);
    c.in.erase(c.in.begin(), end + 4);

    std::string method, path;
    std::unordered_map<std::string, std::string> headers;
    size_t lineStart = 0;
    bool first = true;
    while (lineStart <= head.size()) {
        size_t lineEnd = head.find("\r\n", lineStart);
        if (lineEnd == std::string::npos) lineEnd = head.size();
        const std::string line = head.substr(lineStart, lineEnd - lineStart);
        if (first) {
            const size_t a = line.find(' ');
            const size_t b = a == std::string::npos ? a : line.find(' ', a + 1);
            if (a == std::string::npos || b == std::string::npos) {
                pendingDrops.push_back(c.id);
                return false;
            }
            method = line.substr(0, a);
            path = line.substr(a + 1, b - a - 1);
            first = false;
        } else {
            const size_t colon = line.find(':');
            if (colon != std::string::npos) headers[Lower(Trim(line.substr(0, colon)))] = Trim(line.substr(colon + 1));
        }
        if (lineEnd >= head.size()) break;
        lineStart = lineEnd + 2;
    }

    auto reply = [&](int status, const std::string& type, const std::string& body) {
        std::string resp = "HTTP/1.1 " + std::to_string(status) + " " + StatusText(status) + "\r\n" +
                           "Content-Type: " + type + "\r\nContent-Length: " + std::to_string(body.size()) +
                           "\r\nConnection: close\r\nCache-Control: no-store\r\n\r\n" + body;
        c.out.insert(c.out.end(), resp.begin(), resp.end());
        c.closing = true;
        writeTo(c);
    };

    const std::string upgrade = Lower(headers["upgrade"]);
    const std::string key = headers["sec-websocket-key"];
    if (upgrade != "websocket" || key.empty()) {
        if (method != "GET" && method != "HEAD") {
            reply(400, "text/plain", "Bad request\n");
            return false;
        }
        HttpReply r;
        if (httpHandler) r = httpHandler(path);
        reply(r.status, r.contentType, method == "HEAD" ? std::string() : r.body);
        return false;
    }

    const std::string acceptSrc = key + kWsGuid;
    uint8_t digest[20];
    Sha1(reinterpret_cast<const uint8_t*>(acceptSrc.data()), acceptSrc.size(), digest);
    const std::string resp = "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                             "Sec-WebSocket-Accept: " + Base64Encode(digest, 20) + "\r\n\r\n";
    c.out.insert(c.out.end(), resp.begin(), resp.end());
    c.upgraded = true;
    writeTo(c);

    // cloudflared forwards the real client address; prefer it over 127.0.0.1.
    const std::string forwarded = headers["cf-connecting-ip"].empty() ? headers["x-forwarded-for"]
                                                                       : headers["cf-connecting-ip"];
    if (!forwarded.empty()) c.remote = forwarded.substr(0, forwarded.find(','));
    c.opened = true;
    if (onOpen) onOpen(c.id, c.remote);
    return true;
}

bool WsServer::handleFrames(Conn& c) {
    size_t pos = 0;
    bool ok = true;
    while (ok) {
        const size_t avail = c.in.size() - pos;
        if (avail < 2) break;
        const uint8_t* p = c.in.data() + pos;
        const bool fin = (p[0] & 0x80) != 0;
        const uint8_t opcode = p[0] & 0x0F;
        const bool masked = (p[1] & 0x80) != 0;
        uint64_t len = p[1] & 0x7F;
        size_t header = 2;
        if (len == 126) {
            if (avail < 4) break;
            len = (uint64_t(p[2]) << 8) | p[3];
            header = 4;
        } else if (len == 127) {
            if (avail < 10) break;
            len = 0;
            for (int i = 0; i < 8; ++i) len = (len << 8) | p[2 + i];
            header = 10;
        }
        if (!masked) {  // RFC 6455 5.1: client frames must be masked
            if (c.closeReason.empty()) c.closeReason = "protocol error: unmasked frame";
            ok = false;
            break;
        }
        if ((opcode & 0x8) != 0 && (!fin || len > 125)) {  // RFC 6455 5.5: control frames
            if (c.closeReason.empty()) c.closeReason = "protocol error: bad control frame";
            ok = false;
            break;
        }
        if (len > opts.maxMessageBytes || c.message.size() + len > opts.maxMessageBytes) {
            const uint8_t tooBig[2] = {0x03, 0xF1};  // 1009 Message Too Big
            if (c.closeReason.empty()) c.closeReason = "message too large";
            queueFrame(c, 0x8, tooBig, 2);
            ok = false;
            break;
        }
        if (avail < header + 4 + len) break;  // wait for the whole frame
        const uint8_t* mask = p + header;
        const uint8_t* payload = mask + 4;
        std::vector<uint8_t> data(static_cast<size_t>(len));
        for (size_t i = 0; i < data.size(); ++i) data[i] = payload[i] ^ mask[i & 3];
        pos += header + 4 + static_cast<size_t>(len);

        switch (opcode) {
            case 0x0:  // continuation
                if (c.messageOpcode == 0) { if (c.closeReason.empty()) c.closeReason = "protocol error: stray continuation"; ok = false; break; }
                c.message.insert(c.message.end(), data.begin(), data.end());
                if (fin) {
                    std::vector<uint8_t> msg;
                    msg.swap(c.message);
                    c.messageOpcode = 0;
                    if (onMessage) onMessage(c.id, std::move(msg));
                }
                break;
            case 0x1:
            case 0x2:
                if (c.messageOpcode != 0) { if (c.closeReason.empty()) c.closeReason = "protocol error: interleaved message"; ok = false; break; }
                if (fin) {
                    if (onMessage) onMessage(c.id, std::move(data));
                } else {
                    c.messageOpcode = opcode;
                    c.message = std::move(data);
                }
                break;
            case 0x8:  // close: echo and finish
                if (c.closeReason.empty()) {
                    const int code = data.size() >= 2 ? (data[0] << 8) | data[1] : 0;
                    c.closeReason = "client closed (code " + std::to_string(code) + ")";
                }
                queueFrame(c, 0x8, data.data(), std::min<size_t>(data.size(), 2));
                ok = false;
                break;
            case 0x9:  // ping
                queueFrame(c, 0xA, data.data(), data.size());
                break;
            case 0xA:  // pong
                break;
            default:
                if (c.closeReason.empty()) c.closeReason = "protocol error: bad opcode " + std::to_string(opcode);
                ok = false;
                break;
        }
        // onMessage may have closed this connection.
        if (c.closing) {
            ok = false;
            break;
        }
    }
    if (pos > 0 && pos <= c.in.size()) c.in.erase(c.in.begin(), c.in.begin() + static_cast<std::ptrdiff_t>(pos));
    writeTo(c);
    return ok;
}

void WsServer::queueFrame(Conn& c, uint8_t opcode, const uint8_t* data, size_t size) {
    if (c.out.size() - c.outOffset + size > opts.maxOutboundBytes) {
        fail(c, "too far behind (outbound buffer full)");  // too far behind to ever catch up
        return;
    }
    uint8_t header[10];
    size_t headerLen = 2;
    header[0] = static_cast<uint8_t>(0x80 | opcode);
    if (size < 126) {
        header[1] = static_cast<uint8_t>(size);
    } else if (size <= 0xFFFF) {
        header[1] = 126;
        header[2] = static_cast<uint8_t>(size >> 8);
        header[3] = static_cast<uint8_t>(size);
        headerLen = 4;
    } else {
        header[1] = 127;
        for (int i = 0; i < 8; ++i) header[2 + i] = static_cast<uint8_t>(uint64_t(size) >> ((7 - i) * 8));
        headerLen = 10;
    }
    c.out.insert(c.out.end(), header, header + headerLen);
    if (size) c.out.insert(c.out.end(), data, data + size);
}

void WsServer::send(ConnId id, const std::vector<uint8_t>& message) {
    auto it = conns.find(id);
    if (it == conns.end() || !it->second.upgraded || it->second.closing) return;
    queueFrame(it->second, 0x2, message.data(), message.size());
    writeTo(it->second);
}

void WsServer::close(ConnId id) {
    auto it = conns.find(id);
    if (it == conns.end()) return;
    Conn& c = it->second;
    if (c.closeReason.empty()) c.closeReason = "closed by server";
    if (c.upgraded && !c.closing) {
        const uint8_t normal[2] = {0x03, 0xE8};  // 1000
        queueFrame(c, 0x8, normal, 2);
        writeTo(c);
    }
    c.closing = true;
}

void WsServer::fail(Conn& c, const char* reason) {
    if (c.closeReason.empty()) c.closeReason = reason;
    pendingDrops.push_back(c.id);
}

void WsServer::drop(ConnId id) {
    auto it = conns.find(id);
    if (it == conns.end()) return;
    const bool opened = it->second.opened;
    const std::string reason = it->second.closeReason.empty() ? std::string("closed") : it->second.closeReason;
    ::close(it->second.fd);
    conns.erase(it);
    if (opened && onClose) onClose(id, reason);
}

}  // namespace ModuNetServer
