#pragma once

// ModuHttp - HTTP(S) requests, JSON, and cross-script shared values for scripts.
//
//     add ModuCPP;
//     add ModuHttp;
//
//     void Begin() {
//         Http.Get("https://example.com/status.json", [this](const HttpResponse& r) {
//             if (!r.Ok()) { Console.Log("failed: " + r.Error); return; }
//             Json status = r.ParseJson();
//             Console.Log("players online: " + status["Players"].AsString());
//         });
//     }
//
// Requests never block: the callback runs on the main thread on a later frame, with
// the script's context restored, so it can touch the scene like any update method.
// When play mode stops, pending callbacks are dropped (never called) so they cannot
// reach a destroyed script instance.
//
// Engine side: ScriptContext::HttpSend (src/Network/HttpClient.cpp). libcurl on
// Linux (loaded on demand), WinHTTP on Windows.

#include "ModuCPPScriptApi.h"
#include "ModuJson.h"

#include <cctype>
#include <cmath>
#include <exception>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <initializer_list>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace ModuCPP {

// ---------------------------------------------------------------------------
// Http
// ---------------------------------------------------------------------------
struct HttpResponse {
    int Status = 0;          // HTTP status; 0 when no response arrived
    std::string Body;
    std::string Error;       // transport error (DNS, TLS, timeout, offline); empty otherwise

    bool Ok() const { return Error.empty() && Status >= 200 && Status < 300; }
    Json ParseJson(bool* ok = nullptr) const { return Json::Parse(Body, ok); }
};

using HttpCallback = std::function<void(const HttpResponse&)>;
using HttpHeaders = std::vector<std::pair<std::string, std::string>>;

namespace detail {
struct HttpCallbackBox {
    HttpCallback callback;
};

inline void HttpComplete(void* user, ScriptContext& ctx, int status, const char* body, size_t bodyLength,
                         const char* error) {
    auto* box = static_cast<HttpCallbackBox*>(user);
    if (!box || !box->callback) return;
    Scope scope(ctx);
    HttpResponse response;
    response.Status = status;
    if (body && bodyLength) response.Body.assign(body, bodyLength);
    response.Error = error ? error : "";
    try {
        box->callback(response);
    } catch (const std::exception& e) {
        ctx.AddConsoleMessage(std::string("[Http] callback threw: ") + e.what(), ConsoleMessageType::Error);
    } catch (...) {
        ctx.AddConsoleMessage("[Http] callback threw an unknown exception", ConsoleMessageType::Error);
    }
}

inline void HttpRelease(void* user) {
    delete static_cast<HttpCallbackBox*>(user);
}
} // namespace detail

struct HttpFacade {
    // Generic request. Returns a request id (0 when there is no script context).
    unsigned int Send(const std::string& method, const std::string& url, const std::string& body,
                      HttpCallback callback, const HttpHeaders& headers = HttpHeaders(),
                      int timeoutSeconds = 30) const {
        ScriptContext* c = ctxPtr();
        if (!c) return 0;
        std::string headerLines;
        for (const auto& h : headers) {
            headerLines += h.first;
            headerLines += ": ";
            headerLines += h.second;
            headerLines += '\n';
        }
        auto* box = callback ? new detail::HttpCallbackBox{std::move(callback)} : nullptr;
        return c->HttpSend(method, url, headerLines, body, timeoutSeconds,
                           box ? &detail::HttpComplete : nullptr,
                           box ? &detail::HttpRelease : nullptr, box);
    }

    unsigned int Get(const std::string& url, HttpCallback callback,
                     const HttpHeaders& headers = HttpHeaders(), int timeoutSeconds = 30) const {
        return Send("GET", url, std::string(), std::move(callback), headers, timeoutSeconds);
    }

    unsigned int Post(const std::string& url, const std::string& body, HttpCallback callback,
                      const HttpHeaders& headers = HttpHeaders(), int timeoutSeconds = 30) const {
        return Send("POST", url, body, std::move(callback), headers, timeoutSeconds);
    }

    // POST with Content-Type: application/json.
    unsigned int PostJson(const std::string& url, const Json& body, HttpCallback callback,
                          HttpHeaders headers = HttpHeaders(), int timeoutSeconds = 30) const {
        headers.emplace_back("Content-Type", "application/json");
        return Send("POST", url, body.Dump(), std::move(callback), headers, timeoutSeconds);
    }

    bool Available() const {
        ScriptContext* c = ctxPtr();
        std::string reason;
        return c && c->IsHttpAvailable(reason);
    }

    std::string UnavailableReason() const {
        ScriptContext* c = ctxPtr();
        if (!c) return "No script context";
        std::string reason;
        return c->IsHttpAvailable(reason) ? std::string() : reason;
    }

    // Anonymous stable machine id, like Unity's SystemInfo.deviceUniqueIdentifier.
    std::string DeviceId() const {
        ScriptContext* c = ctxPtr();
        return c ? c->GetDeviceUniqueId() : std::string();
    }
};

inline const HttpFacade Http{};

// ---------------------------------------------------------------------------
// SharedValues - strings visible to every script (each script is its own module,
// so a plain static is per-script). Cleared when play mode starts and stops.
// ---------------------------------------------------------------------------
struct SharedValuesFacade {
    void Set(const std::string& key, const std::string& value) const {
        if (ScriptContext* c = ctxPtr()) c->SetSharedValue(key, value);
    }
    std::string Get(const std::string& key, const std::string& fallback = std::string()) const {
        ScriptContext* c = ctxPtr();
        return c ? c->GetSharedValue(key, fallback) : fallback;
    }
    bool Has(const std::string& key) const {
        ScriptContext* c = ctxPtr();
        return c && c->HasSharedValue(key);
    }
    void Erase(const std::string& key) const {
        if (ScriptContext* c = ctxPtr()) c->EraseSharedValue(key);
    }
    // Increments on every Set of the key; poll it to notice changes made elsewhere.
    unsigned int Revision(const std::string& key) const {
        ScriptContext* c = ctxPtr();
        return c ? c->GetSharedValueRevision(key) : 0u;
    }
};

inline const SharedValuesFacade SharedValues{};

}  // namespace ModuCPP
