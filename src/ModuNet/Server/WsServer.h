#pragma once

// Minimal single-threaded WebSocket server (RFC 6455) for ModuNetServer. POSIX only.
//
// It listens on plain ws:// - TLS is terminated in front of it by cloudflared - and runs
// a poll() loop: no threads, no allocation per frame beyond the message buffers. Plain
// HTTP requests that are not WebSocket upgrades get a short answer from httpHandler, so
// `curl https://net.moduengine.xyz/info` works as a health check.

#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

namespace ModuNetServer {

using ConnId = uint32_t;

class WsServer {
public:
    struct Options {
        std::string bindAddress = "127.0.0.1";
        int port = 7420;
        size_t maxMessageBytes = 64u << 20;
        size_t maxConnections = 512;
        size_t maxOutboundBytes = 256u << 20;  // per connection; a client this far behind is dropped
        int pingIntervalSeconds = 30;
    };

    std::function<void(ConnId, const std::string& remoteAddress)> onOpen;
    std::function<void(ConnId, std::vector<uint8_t>&& message)> onMessage;
    std::function<void(ConnId, const std::string& reason)> onClose;
    // Plain HTTP GET (not an upgrade): return {status, contentType, body}.
    struct HttpReply {
        int status = 404;
        std::string contentType = "text/plain";
        std::string body = "Not found\n";
    };
    std::function<HttpReply(const std::string& path)> httpHandler;

    ~WsServer();

    bool start(const Options& options, std::string& error);

    // Runs one poll round, waiting at most timeoutMs. `extraFd` (>= 0) is polled for
    // readability too; returns true when it became readable.
    bool pollOnce(int timeoutMs, int extraFd = -1);

    void send(ConnId id, const std::vector<uint8_t>& message);
    // Closes after flushing what is already queued. onClose still fires.
    void close(ConnId id);

    size_t connectionCount() const { return conns.size(); }

private:
    struct Conn {
        int fd = -1;
        ConnId id = 0;
        bool upgraded = false;
        bool closing = false;  // flush outbound, then drop
        bool opened = false;   // onOpen fired
        std::string remote;
        std::vector<uint8_t> in;
        std::vector<uint8_t> out;
        size_t outOffset = 0;
        std::vector<uint8_t> message;  // fragments of the message being assembled
        uint8_t messageOpcode = 0;
        double lastPing = 0.0;
        std::string closeReason;  // first reason this connection was closed, for the log
    };

    void acceptAll();
    void readFrom(Conn& c);
    void writeTo(Conn& c);
    bool handleHandshake(Conn& c);
    bool handleFrames(Conn& c);
    void queueFrame(Conn& c, uint8_t opcode, const uint8_t* data, size_t size);
    void drop(ConnId id);
    void fail(Conn& c, const char* reason);  // records why, then schedules the drop

    Options opts;
    int listenFd = -1;
    ConnId nextId = 1;
    std::unordered_map<ConnId, Conn> conns;
    std::vector<ConnId> pendingDrops;
};

// Exposed for the handshake and for tests.
std::string Base64Encode(const uint8_t* data, size_t size);
void Sha1(const uint8_t* data, size_t size, uint8_t out[20]);

}  // namespace ModuNetServer
