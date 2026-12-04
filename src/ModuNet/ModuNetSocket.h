#pragma once

// Binary WebSocket client for ModuNet (editor only).
//
// All network work happens on a worker thread; the editor only calls connect/send/close
// and drains events from poll() once per frame, so nothing here blocks the render loop.
//
// Backends, matching Net::Http:
//   - Linux / POSIX: libcurl's WebSocket API, resolved with dlopen at first use. Needs a
//     libcurl built with WebSocket support (on by default since 8.11); older builds fail
//     the connect with an explanatory error instead of crashing.
//   - Windows: WinHTTP's WebSocket API (Windows 8+).

#include <atomic>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace ModuNet {

class WebSocketClient {
public:
    struct Event {
        enum class Kind { Opened, Message, Closed };
        Kind kind = Kind::Message;
        std::vector<uint8_t> data;  // Message: one complete binary message
        std::string error;          // Closed: empty for a clean close
    };

    WebSocketClient() = default;
    ~WebSocketClient();
    WebSocketClient(const WebSocketClient&) = delete;
    WebSocketClient& operator=(const WebSocketClient&) = delete;

    // Starts connecting to a ws:// or wss:// URL. Any previous connection is closed first.
    // Outcome arrives through poll(): Opened, or Closed with an error.
    void connect(const std::string& url);

    // Queues one binary message. Dropped when not connected.
    void send(std::vector<uint8_t> message);

    // Closes the connection. A Closed event follows unless one was already delivered.
    void close();

    // The worker sends `message` whenever nothing has gone out for `intervalSeconds`,
    // so the connection stays alive while the editor's main loop is stalled (a window
    // on a hidden Wayland workspace blocks in SwapBuffers until it is shown again).
    // An empty message turns it off.
    void setKeepAlive(std::vector<uint8_t> message, double intervalSeconds);

    // Main thread: next pending event, false when there is none.
    bool poll(Event& out);

    bool isOpen() const;

    // Bytes queued but not yet handed to the network. Callers streaming large data (file
    // sync) hold off while this is high, so memory never outruns the upload.
    size_t queuedBytes() const;

    // True when a backend exists on this platform; `reason` says why not.
    static bool IsAvailable(std::string* reason = nullptr);

    struct Shared;  // state the worker owns jointly with this object

private:
    void stopWorker();

    std::shared_ptr<Shared> shared;
    std::thread worker;
};

}  // namespace ModuNet
