#include "ModuNetSocket.h"

#if !MODULARITY_RUNTIME_ONLY

#include "ModuNetProtocol.h"

#include <chrono>
#include <condition_variable>
#include <cstring>

#if defined(_WIN32)
    #ifndef WIN32_LEAN_AND_MEAN
        #define WIN32_LEAN_AND_MEAN
    #endif
    #ifndef NOMINMAX
        #define NOMINMAX
    #endif
    #include <windows.h>
    #include <winhttp.h>
    #define MODUNET_WS_WINHTTP 1
#elif defined(__has_include)
    #if __has_include(<curl/curl.h>) && __has_include(<dlfcn.h>) && __has_include(<poll.h>)
        #include <curl/curl.h>
        #if defined(CURLWS_BINARY)
            #include <dlfcn.h>
            #include <fcntl.h>
            #include <poll.h>
            #include <unistd.h>
            #define MODUNET_WS_CURL 1
        #endif
    #endif
#endif

namespace ModuNet {

struct WebSocketClient::Shared {
    std::mutex mutex;
    std::deque<std::vector<uint8_t>> outgoing;
    std::deque<Event> events;
    std::atomic<bool> stop{false};
    std::atomic<bool> open{false};
    std::atomic<size_t> queued{0};  // bytes in `outgoing` plus the message being sent
    std::string url;
    // Keep-alive, guarded by `mutex`. lastSend is the worker's steady-clock seconds.
    std::vector<uint8_t> keepAlive;
    double keepAliveInterval = 0.0;
    double lastSend = 0.0;
#if defined(MODUNET_WS_CURL)
    int wakeRead = -1;
    int wakeWrite = -1;
#else
    std::condition_variable wakeCv;
#endif

    static double Now() {
        using namespace std::chrono;
        return duration<double>(steady_clock::now().time_since_epoch()).count();
    }

    // Worker side, with `mutex` held: queue the keep-alive if the line has been quiet.
    void queueKeepAliveLocked() {
        if (keepAlive.empty() || keepAliveInterval <= 0.0 || !outgoing.empty()) return;
        if (Now() - lastSend >= keepAliveInterval) {
            outgoing.push_back(keepAlive);
            queued += keepAlive.size();
        }
    }

    ~Shared() {
#if defined(MODUNET_WS_CURL)
        if (wakeRead >= 0) ::close(wakeRead);
        if (wakeWrite >= 0) ::close(wakeWrite);
#endif
    }

    void pushEvent(Event event) {
        std::lock_guard<std::mutex> lock(mutex);
        events.push_back(std::move(event));
    }

    void pushClosed(const std::string& error) {
        Event e;
        e.kind = Event::Kind::Closed;
        e.error = error;
        pushEvent(std::move(e));
    }

    void wake() {
#if defined(MODUNET_WS_CURL)
        if (wakeWrite >= 0) {
            const char byte = 1;
            ssize_t ignored = ::write(wakeWrite, &byte, 1);
            (void)ignored;
        }
#else
        wakeCv.notify_all();
#endif
    }
};

namespace {

// ---------------------------------------------------------------------------
// libcurl backend
// ---------------------------------------------------------------------------
#if defined(MODUNET_WS_CURL)

struct CurlWsApi {
    void* library = nullptr;
    bool ok = false;
    std::string error;

    CURLcode (*global_init)(long) = nullptr;
    CURL* (*easy_init)() = nullptr;
    CURLcode (*easy_setopt)(CURL*, CURLoption, ...) = nullptr;
    CURLcode (*easy_perform)(CURL*) = nullptr;
    CURLcode (*easy_getinfo)(CURL*, CURLINFO, ...) = nullptr;
    void (*easy_cleanup)(CURL*) = nullptr;
    const char* (*easy_strerror)(CURLcode) = nullptr;
    CURLcode (*ws_recv)(CURL*, void*, size_t, size_t*, const struct curl_ws_frame**) = nullptr;
    CURLcode (*ws_send)(CURL*, const void*, size_t, size_t*, curl_off_t, unsigned int) = nullptr;

    CurlWsApi() {
        static const char* const kNames[] = {"libcurl.so.4", "libcurl.so", "libcurl-gnutls.so.4", "libcurl.4.dylib"};
        for (const char* name : kNames) {
            library = dlopen(name, RTLD_NOW | RTLD_LOCAL);
            if (library) break;
        }
        if (!library) {
            error = "libcurl was not found on this system (install curl to use ModuNet).";
            return;
        }
#define MODUNET_CURL_SYM(field, symbol)                                         \
        field = reinterpret_cast<decltype(field)>(dlsym(library, symbol));    \
        if (!field) {                                                          \
            error = std::string("libcurl is too old for ModuNet (missing ") + symbol + "); update curl."; \
            return;                                                            \
        }
        MODUNET_CURL_SYM(global_init, "curl_global_init")
        MODUNET_CURL_SYM(easy_init, "curl_easy_init")
        MODUNET_CURL_SYM(easy_setopt, "curl_easy_setopt")
        MODUNET_CURL_SYM(easy_perform, "curl_easy_perform")
        MODUNET_CURL_SYM(easy_getinfo, "curl_easy_getinfo")
        MODUNET_CURL_SYM(easy_cleanup, "curl_easy_cleanup")
        MODUNET_CURL_SYM(easy_strerror, "curl_easy_strerror")
        MODUNET_CURL_SYM(ws_recv, "curl_ws_recv")
        MODUNET_CURL_SYM(ws_send, "curl_ws_send")
#undef MODUNET_CURL_SYM
        // Reference counted inside libcurl, so this is harmless next to Net::Http's own init.
        global_init(CURL_GLOBAL_DEFAULT);
        ok = true;
    }

    static CurlWsApi& get() {
        static CurlWsApi api;  // thread-safe one-time load
        return api;
    }
};

void RunCurl(std::shared_ptr<WebSocketClient::Shared> s) {
    using Event = WebSocketClient::Event;
    CurlWsApi& api = CurlWsApi::get();
    if (!api.ok) {
        s->pushClosed(api.error);
        return;
    }

    CURL* h = api.easy_init();
    if (!h) {
        s->pushClosed("libcurl could not create a handle.");
        return;
    }
    api.easy_setopt(h, CURLOPT_URL, s->url.c_str());
    api.easy_setopt(h, CURLOPT_CONNECT_ONLY, 2L);  // 2 = WebSocket upgrade, then hand over
    api.easy_setopt(h, CURLOPT_CONNECTTIMEOUT, 15L);
    api.easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
    api.easy_setopt(h, CURLOPT_USERAGENT, "Modularity-ModuNet/1.0");

    CURLcode rc = api.easy_perform(h);
    if (rc != CURLE_OK) {
        std::string error = api.easy_strerror(rc);
        if (rc == CURLE_UNSUPPORTED_PROTOCOL) {
            error += " (this libcurl was built without WebSocket support; curl 8.11+ has it by default)";
        }
        api.easy_cleanup(h);
        s->pushClosed("Could not connect: " + error);
        return;
    }

    curl_socket_t sock = CURL_SOCKET_BAD;
    api.easy_getinfo(h, CURLINFO_ACTIVESOCKET, &sock);
    if (sock == CURL_SOCKET_BAD) {
        api.easy_cleanup(h);
        s->pushClosed("Could not connect: no socket after the WebSocket upgrade.");
        return;
    }

    s->open = true;
    {
        Event e;
        e.kind = Event::Kind::Opened;
        s->pushEvent(std::move(e));
    }

    std::vector<uint8_t> incoming;
    std::vector<uint8_t> current;
    size_t currentOffset = 0;
    bool haveCurrent = false;
    std::vector<char> buffer(64 * 1024);
    std::string closeError;
    bool alive = true;
    // Liveness: a connection can die past Cloudflare (tunnel to the server) while the link to
    // the edge stays up, so sends keep "working" into nothing. Anything received proves the
    // path; when quiet we ping (the server's WebSocket layer answers every ping), and silence
    // past kDeadAfter means it is gone.
    constexpr double kQuietPingAfter = 10.0;
    constexpr double kDeadAfter = 25.0;
    double lastReceived = WebSocketClient::Shared::Now();
    double lastProbe = 0.0;

    while (alive && !s->stop) {
        // Drain everything libcurl can hand over without blocking.
        for (;;) {
            size_t got = 0;
            const struct curl_ws_frame* meta = nullptr;
            rc = api.ws_recv(h, buffer.data(), buffer.size(), &got, &meta);
            if (rc == CURLE_AGAIN) break;
            if (rc != CURLE_OK) {
                // CURLE_GOT_NOTHING is the peer closing the TCP connection.
                closeError = rc == CURLE_GOT_NOTHING ? "The server closed the connection."
                                                     : std::string("Connection lost: ") + api.easy_strerror(rc);
                alive = false;
                break;
            }
            lastReceived = WebSocketClient::Shared::Now();
            if (!meta) continue;
            if (meta->flags & CURLWS_CLOSE) {
                closeError.clear();
                alive = false;
                break;
            }
            if (meta->flags & (CURLWS_PING | CURLWS_PONG)) continue;  // libcurl answers pings itself
            if (incoming.size() + got > kMaxMessageBytes) {
                closeError = "The server sent a message larger than ModuNet allows.";
                alive = false;
                break;
            }
            incoming.insert(incoming.end(), buffer.data(), buffer.data() + got);
            if (meta->bytesleft == 0 && !(meta->flags & CURLWS_CONT)) {
                Event e;
                e.kind = Event::Kind::Message;
                e.data.swap(incoming);
                s->pushEvent(std::move(e));
                incoming.clear();
            }
        }
        if (!alive) break;

        // Push queued messages until the socket would block.
        bool wantWrite = false;
        for (;;) {
            if (!haveCurrent) {
                std::lock_guard<std::mutex> lock(s->mutex);
                s->queueKeepAliveLocked();
                if (s->outgoing.empty()) break;
                current = std::move(s->outgoing.front());
                s->outgoing.pop_front();
                currentOffset = 0;
                haveCurrent = true;
            }
            size_t sent = 0;
            rc = api.ws_send(h, current.data() + currentOffset, current.size() - currentOffset, &sent, 0,
                             CURLWS_BINARY);
            currentOffset += sent;
            if (rc == CURLE_AGAIN) {
                wantWrite = true;
                break;
            }
            if (rc != CURLE_OK) {
                closeError = std::string("Connection lost while sending: ") + api.easy_strerror(rc);
                alive = false;
                break;
            }
            if (currentOffset >= current.size()) {
                haveCurrent = false;
                const size_t done = current.size();
                current.clear();
                s->queued -= std::min(done, s->queued.load());
                std::lock_guard<std::mutex> lock(s->mutex);
                s->lastSend = WebSocketClient::Shared::Now();
            }
        }
        if (!alive) break;

        const double nowSec = WebSocketClient::Shared::Now();
        if (nowSec - lastReceived > kDeadAfter) {
            closeError = "No reply from the server for " + std::to_string(static_cast<int>(kDeadAfter)) +
                         " s (the connection died on the way to it).";
            break;
        }
        if (nowSec - lastReceived > kQuietPingAfter && nowSec - lastProbe > kQuietPingAfter && !haveCurrent) {
            size_t sent = 0;
            api.ws_send(h, "", 0, &sent, 0, CURLWS_PING);
            lastProbe = nowSec;
        }

        pollfd fds[2];
        fds[0].fd = sock;
        fds[0].events = static_cast<short>(POLLIN | (wantWrite ? POLLOUT : 0));
        fds[0].revents = 0;
        fds[1].fd = s->wakeRead;
        fds[1].events = POLLIN;
        fds[1].revents = 0;
        ::poll(fds, 2, 1000);
        if (fds[1].revents & POLLIN) {
            char drain[64];
            while (::read(s->wakeRead, drain, sizeof(drain)) > 0) {
            }
        }
    }

    if (s->stop && alive) {
        size_t sent = 0;
        api.ws_send(h, "", 0, &sent, 0, CURLWS_CLOSE);
    }
    s->open = false;
    api.easy_cleanup(h);
    s->pushClosed(closeError);
}

#endif  // MODUNET_WS_CURL

// ---------------------------------------------------------------------------
// WinHTTP backend
// ---------------------------------------------------------------------------
#if defined(MODUNET_WS_WINHTTP)

std::wstring Widen(const std::string& s) {
    if (s.empty()) return std::wstring();
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), &out[0], n);
    return out;
}

std::string LastErrorText(const char* what) {
    return std::string(what) + " failed (WinHTTP error " + std::to_string(GetLastError()) + ")";
}

void RunWinHttp(std::shared_ptr<WebSocketClient::Shared> s) {
    using Event = WebSocketClient::Event;

    // WinHttpCrackUrl only knows http(s); the WebSocket upgrade is requested separately.
    std::string url = s->url;
    bool secure = false;
    if (url.compare(0, 6, "wss://") == 0) {
        url = "https://" + url.substr(6);
        secure = true;
    } else if (url.compare(0, 5, "ws://") == 0) {
        url = "http://" + url.substr(5);
    } else if (url.compare(0, 8, "https://") == 0) {
        secure = true;
    }
    const std::wstring wurl = Widen(url);

    URL_COMPONENTS uc;
    std::memset(&uc, 0, sizeof(uc));
    uc.dwStructSize = sizeof(uc);
    uc.dwHostNameLength = static_cast<DWORD>(-1);
    uc.dwUrlPathLength = static_cast<DWORD>(-1);
    uc.dwExtraInfoLength = static_cast<DWORD>(-1);
    if (!WinHttpCrackUrl(wurl.c_str(), 0, 0, &uc)) {
        s->pushClosed("Invalid server URL: " + s->url);
        return;
    }
    const std::wstring host(uc.lpszHostName, uc.dwHostNameLength);
    std::wstring path(uc.lpszUrlPath ? std::wstring(uc.lpszUrlPath, uc.dwUrlPathLength) : std::wstring());
    if (uc.lpszExtraInfo) path += std::wstring(uc.lpszExtraInfo, uc.dwExtraInfoLength);
    if (path.empty()) path = L"/";

    HINTERNET session = WinHttpOpen(L"Modularity-ModuNet/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                    WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) {
        s->pushClosed(LastErrorText("WinHttpOpen"));
        return;
    }
    // The server pings every 30 s; 45 s without anything received means the link is dead
    // (it can die past Cloudflare while the edge connection stays up).
    WinHttpSetTimeouts(session, 15000, 15000, 30000, 45000);
    HINTERNET connection = WinHttpConnect(session, host.c_str(), uc.nPort, 0);
    HINTERNET request = connection
        ? WinHttpOpenRequest(connection, L"GET", path.c_str(), nullptr, WINHTTP_NO_REFERER,
                             WINHTTP_DEFAULT_ACCEPT_TYPES, secure ? WINHTTP_FLAG_SECURE : 0)
        : nullptr;
    auto closeAll = [&]() {
        if (request) WinHttpCloseHandle(request);
        if (connection) WinHttpCloseHandle(connection);
        WinHttpCloseHandle(session);
    };
    if (!request) {
        s->pushClosed(LastErrorText("WinHttpConnect"));
        closeAll();
        return;
    }
    if (!WinHttpSetOption(request, WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, nullptr, 0) ||
        !WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(request, nullptr)) {
        s->pushClosed("Could not connect: " + LastErrorText("WebSocket handshake"));
        closeAll();
        return;
    }
    DWORD status = 0;
    DWORD statusSize = sizeof(status);
    WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                        &status, &statusSize, WINHTTP_NO_HEADER_INDEX);
    if (status != 101) {
        s->pushClosed("Could not connect: the server answered HTTP " + std::to_string(status) +
                      " instead of upgrading to WebSocket.");
        closeAll();
        return;
    }
    HINTERNET ws = WinHttpWebSocketCompleteUpgrade(request, 0);
    WinHttpCloseHandle(request);
    request = nullptr;
    if (!ws) {
        s->pushClosed(LastErrorText("WinHttpWebSocketCompleteUpgrade"));
        closeAll();
        return;
    }

    s->open = true;
    {
        Event e;
        e.kind = Event::Kind::Opened;
        s->pushEvent(std::move(e));
    }

    // WinHTTP allows one send and one receive in flight at once, so sending gets its own thread.
    std::atomic<bool> sendFailed{false};
    std::thread sender([&]() {
        for (;;) {
            std::vector<uint8_t> message;
            {
                std::unique_lock<std::mutex> lock(s->mutex);
                // Wake at least once a second so the keep-alive goes out on a quiet line.
                s->wakeCv.wait_for(lock, std::chrono::seconds(1),
                                   [&]() { return s->stop.load() || !s->outgoing.empty(); });
                if (s->stop) break;
                s->queueKeepAliveLocked();
                if (s->outgoing.empty()) continue;
                message = std::move(s->outgoing.front());
                s->outgoing.pop_front();
            }
            if (WinHttpWebSocketSend(ws, WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE,
                                     message.empty() ? nullptr : message.data(),
                                     static_cast<DWORD>(message.size())) != NO_ERROR) {
                sendFailed = true;
                break;
            }
            s->queued -= std::min(message.size(), s->queued.load());
            {
                std::lock_guard<std::mutex> lock(s->mutex);
                s->lastSend = WebSocketClient::Shared::Now();
            }
        }
        // Sends the close frame without waiting; the receive loop ends when the server echoes it.
        WinHttpWebSocketShutdown(ws, WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS, nullptr, 0);
    });

    std::vector<uint8_t> incoming;
    std::vector<uint8_t> buffer(64 * 1024);
    std::string closeError;
    for (;;) {
        DWORD read = 0;
        WINHTTP_WEB_SOCKET_BUFFER_TYPE type = WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE;
        const DWORD rc = WinHttpWebSocketReceive(ws, buffer.data(), static_cast<DWORD>(buffer.size()), &read, &type);
        if (rc != NO_ERROR) {
            if (!s->stop) closeError = "Connection lost (WinHTTP error " + std::to_string(rc) + ")";
            break;
        }
        if (type == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE) break;
        if (incoming.size() + read > kMaxMessageBytes) {
            closeError = "The server sent a message larger than ModuNet allows.";
            break;
        }
        incoming.insert(incoming.end(), buffer.data(), buffer.data() + read);
        if (type == WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE || type == WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE) {
            Event e;
            e.kind = Event::Kind::Message;
            e.data.swap(incoming);
            s->pushEvent(std::move(e));
            incoming.clear();
        }
    }
    if (sendFailed && closeError.empty()) closeError = "Connection lost while sending.";

    s->stop = true;
    s->wakeCv.notify_all();
    sender.join();
    s->open = false;
    WinHttpCloseHandle(ws);
    closeAll();
    s->pushClosed(closeError);
}

#endif  // MODUNET_WS_WINHTTP

}  // namespace

// ---------------------------------------------------------------------------

WebSocketClient::~WebSocketClient() { stopWorker(); }

void WebSocketClient::stopWorker() {
    if (shared) {
        shared->stop = true;
        shared->wake();
    }
    // Detached rather than joined: a worker can sit in a connect timeout for several
    // seconds, and quitting the editor must not wait on it. The worker co-owns `shared`,
    // so it never touches freed memory.
    if (worker.joinable()) worker.detach();
    shared.reset();
}

void WebSocketClient::connect(const std::string& url) {
    stopWorker();
    shared = std::make_shared<Shared>();
    shared->url = url;

#if defined(MODUNET_WS_CURL)
    int fds[2] = {-1, -1};
    if (::pipe(fds) == 0) {
        ::fcntl(fds[0], F_SETFL, ::fcntl(fds[0], F_GETFL) | O_NONBLOCK);
        ::fcntl(fds[1], F_SETFL, ::fcntl(fds[1], F_GETFL) | O_NONBLOCK);
        shared->wakeRead = fds[0];
        shared->wakeWrite = fds[1];
    }
    worker = std::thread(RunCurl, shared);
#elif defined(MODUNET_WS_WINHTTP)
    worker = std::thread(RunWinHttp, shared);
#else
    shared->pushClosed("ModuNet is not available on this platform.");
#endif
}

void WebSocketClient::send(std::vector<uint8_t> message) {
    if (!shared || !shared->open) return;
    shared->queued += message.size();
    {
        std::lock_guard<std::mutex> lock(shared->mutex);
        shared->outgoing.push_back(std::move(message));
    }
    shared->wake();
}

size_t WebSocketClient::queuedBytes() const { return shared ? shared->queued.load() : 0; }

void WebSocketClient::close() {
    if (!shared) return;
    // Keep the shared state so the worker's final Closed event still reaches poll().
    shared->stop = true;
    shared->wake();
    if (worker.joinable()) worker.detach();
}

void WebSocketClient::setKeepAlive(std::vector<uint8_t> message, double intervalSeconds) {
    if (!shared) return;
    {
        std::lock_guard<std::mutex> lock(shared->mutex);
        shared->keepAlive = std::move(message);
        shared->keepAliveInterval = intervalSeconds;
        shared->lastSend = Shared::Now();
    }
    shared->wake();
}

bool WebSocketClient::poll(Event& out) {
    if (!shared) return false;
    std::lock_guard<std::mutex> lock(shared->mutex);
    if (shared->events.empty()) return false;
    out = std::move(shared->events.front());
    shared->events.pop_front();
    return true;
}

bool WebSocketClient::isOpen() const { return shared && shared->open; }

bool WebSocketClient::IsAvailable(std::string* reason) {
#if defined(MODUNET_WS_CURL)
    CurlWsApi& api = CurlWsApi::get();
    if (!api.ok && reason) *reason = api.error;
    return api.ok;
#elif defined(MODUNET_WS_WINHTTP)
    (void)reason;
    return true;
#else
    if (reason) *reason = "ModuNet is not available on this platform.";
    return false;
#endif
}

}  // namespace ModuNet

#endif  // !MODULARITY_RUNTIME_ONLY
