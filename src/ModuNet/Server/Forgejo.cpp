#include "Forgejo.h"

#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <cctype>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <utility>
#include <vector>

namespace ModuNetServer {

namespace {

// --- Tiny JSON reader: enough for Forgejo's /user and /repos responses ----------------

struct Json {
    enum class Type { Null, Bool, Number, String, Array, Object };
    Type type = Type::Null;
    bool boolean = false;
    double number = 0.0;
    std::string string;
    std::vector<Json> array;
    std::vector<std::pair<std::string, Json>> object;

    const Json* get(const char* key) const {
        if (type != Type::Object) return nullptr;
        for (const auto& kv : object) {
            if (kv.first == key) return &kv.second;
        }
        return nullptr;
    }
    std::string str(const char* key) const {
        const Json* v = get(key);
        return v && v->type == Type::String ? v->string : std::string();
    }
    bool flag(const char* key) const {
        const Json* v = get(key);
        return v && v->type == Type::Bool && v->boolean;
    }
};

class JsonParser {
public:
    JsonParser(const std::string& text) : s(text) {}

    bool parse(Json& out) {
        if (!value(out, 0)) return false;
        ws();
        return pos == s.size();
    }

private:
    void ws() {
        while (pos < s.size() && (s[pos] == ' ' || s[pos] == '\t' || s[pos] == '\n' || s[pos] == '\r')) ++pos;
    }

    bool literal(const char* word) {
        const size_t n = std::strlen(word);
        if (s.compare(pos, n, word) != 0) return false;
        pos += n;
        return true;
    }

    static void appendUtf8(std::string& out, uint32_t cp) {
        if (cp < 0x80) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }

    bool hex4(uint32_t& out) {
        if (pos + 4 > s.size()) return false;
        out = 0;
        for (int i = 0; i < 4; ++i) {
            const char c = s[pos++];
            out <<= 4;
            if (c >= '0' && c <= '9') out |= static_cast<uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f') out |= static_cast<uint32_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') out |= static_cast<uint32_t>(c - 'A' + 10);
            else return false;
        }
        return true;
    }

    bool stringValue(std::string& out) {
        if (pos >= s.size() || s[pos] != '"') return false;
        ++pos;
        while (pos < s.size()) {
            const char c = s[pos++];
            if (c == '"') return true;
            if (c != '\\') {
                out.push_back(c);
                continue;
            }
            if (pos >= s.size()) return false;
            const char e = s[pos++];
            switch (e) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u': {
                    uint32_t cp = 0;
                    if (!hex4(cp)) return false;
                    if (cp >= 0xD800 && cp <= 0xDBFF && pos + 6 <= s.size() && s[pos] == '\\' && s[pos + 1] == 'u') {
                        pos += 2;
                        uint32_t low = 0;
                        if (!hex4(low)) return false;
                        // A high surrogate must be followed by a low one;
                        // anything else would build an invalid code point.
                        if (low < 0xDC00 || low > 0xDFFF) return false;
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
                    }
                    appendUtf8(out, cp);
                    break;
                }
                default: return false;
            }
        }
        return false;
    }

    bool value(Json& out, int depth) {
        if (depth > 64) return false;
        ws();
        if (pos >= s.size()) return false;
        const char c = s[pos];
        if (c == '{') {
            out.type = Json::Type::Object;
            ++pos;
            ws();
            if (pos < s.size() && s[pos] == '}') { ++pos; return true; }
            for (;;) {
                ws();
                std::string key;
                if (!stringValue(key)) return false;
                ws();
                if (pos >= s.size() || s[pos] != ':') return false;
                ++pos;
                Json child;
                if (!value(child, depth + 1)) return false;
                out.object.emplace_back(std::move(key), std::move(child));
                ws();
                if (pos < s.size() && s[pos] == ',') { ++pos; continue; }
                if (pos < s.size() && s[pos] == '}') { ++pos; return true; }
                return false;
            }
        }
        if (c == '[') {
            out.type = Json::Type::Array;
            ++pos;
            ws();
            if (pos < s.size() && s[pos] == ']') { ++pos; return true; }
            for (;;) {
                Json child;
                if (!value(child, depth + 1)) return false;
                out.array.push_back(std::move(child));
                ws();
                if (pos < s.size() && s[pos] == ',') { ++pos; continue; }
                if (pos < s.size() && s[pos] == ']') { ++pos; return true; }
                return false;
            }
        }
        if (c == '"') {
            out.type = Json::Type::String;
            return stringValue(out.string);
        }
        if (literal("true")) { out.type = Json::Type::Bool; out.boolean = true; return true; }
        if (literal("false")) { out.type = Json::Type::Bool; out.boolean = false; return true; }
        if (literal("null")) { out.type = Json::Type::Null; return true; }
        const char* begin = s.c_str() + pos;
        char* end = nullptr;
        out.number = std::strtod(begin, &end);
        if (end == begin) return false;
        out.type = Json::Type::Number;
        pos += static_cast<size_t>(end - begin);
        return true;
    }

    const std::string& s;
    size_t pos = 0;
};

// --- HTTP/1.1 GET -------------------------------------------------------------------

struct HttpResult {
    int status = 0;  // 0 = transport failure
    std::string body;
    std::string error;
};

std::string DecodeChunked(const std::string& raw) {
    std::string out;
    size_t pos = 0;
    while (pos < raw.size()) {
        const size_t lineEnd = raw.find("\r\n", pos);
        if (lineEnd == std::string::npos) break;
        const unsigned long size = std::strtoul(raw.substr(pos, lineEnd - pos).c_str(), nullptr, 16);
        pos = lineEnd + 2;
        if (size == 0 || pos + size > raw.size()) break;
        out.append(raw, pos, size);
        pos += size + 2;
    }
    return out;
}

HttpResult HttpGet(const ForgejoConfig& cfg, const std::string& path, const std::string& token) {
    HttpResult result;
    addrinfo hints;
    std::memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    // A static binary has no NSS modules on a foreign system (NixOS especially), so keep
    // the usual local setups off the resolver entirely: numeric addresses and localhost.
    std::string host = cfg.host == "localhost" ? std::string("127.0.0.1") : cfg.host;
    if (!host.empty() && host.front() == '[' && host.back() == ']') host = host.substr(1, host.size() - 2);
    in6_addr probe;
    if (inet_pton(AF_INET, host.c_str(), &probe) == 1 || inet_pton(AF_INET6, host.c_str(), &probe) == 1) {
        hints.ai_flags = AI_NUMERICHOST;
    }
    addrinfo* addrs = nullptr;
    const std::string port = std::to_string(cfg.port);
    if (getaddrinfo(host.c_str(), port.c_str(), &hints, &addrs) != 0 || !addrs) {
        result.error = "cannot resolve Forgejo host " + cfg.host;
        return result;
    }
    int fd = -1;
    for (addrinfo* a = addrs; a; a = a->ai_next) {
        fd = ::socket(a->ai_family, a->ai_socktype, a->ai_protocol);
        if (fd < 0) continue;
        timeval tv;
        tv.tv_sec = 10;
        tv.tv_usec = 0;
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        if (::connect(fd, a->ai_addr, a->ai_addrlen) == 0) break;
        ::close(fd);
        fd = -1;
    }
    freeaddrinfo(addrs);
    if (fd < 0) {
        result.error = "cannot connect to Forgejo at " + cfg.host + ":" + port;
        return result;
    }

    std::string req = "GET " + cfg.basePath + path + " HTTP/1.1\r\nHost: " + cfg.host + ":" + port +
                      "\r\nAccept: application/json\r\nUser-Agent: ModuNetServer/1.0\r\nConnection: close\r\n";
    if (!token.empty()) req += "Authorization: token " + token + "\r\n";
    req += "\r\n";
    size_t sent = 0;
    while (sent < req.size()) {
        const ssize_t n = ::send(fd, req.data() + sent, req.size() - sent, MSG_NOSIGNAL);
        if (n <= 0) {
            ::close(fd);
            result.error = "failed to send request to Forgejo";
            return result;
        }
        sent += static_cast<size_t>(n);
    }

    std::string raw;
    char buf[16 * 1024];
    for (;;) {
        const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) break;
        raw.append(buf, static_cast<size_t>(n));
        if (raw.size() > (8u << 20)) break;  // Forgejo never needs this much for these calls
    }
    ::close(fd);

    const size_t headEnd = raw.find("\r\n\r\n");
    if (raw.compare(0, 5, "HTTP/") != 0 || headEnd == std::string::npos) {
        result.error = "unexpected response from Forgejo";
        return result;
    }
    const size_t sp = raw.find(' ');
    result.status = std::atoi(raw.c_str() + sp + 1);
    std::string head = raw.substr(0, headEnd);
    for (char& c : head) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    result.body = raw.substr(headEnd + 4);
    if (head.find("transfer-encoding: chunked") != std::string::npos) result.body = DecodeChunked(result.body);
    return result;
}

}  // namespace

bool ParseForgejoUrl(const std::string& url, ForgejoConfig& out, std::string& error) {
    if (url.compare(0, 7, "http://") != 0) {
        error = "--forgejo must be a plain http:// URL to the local Forgejo (e.g. http://127.0.0.1:3000)";
        return false;
    }
    std::string rest = url.substr(7);
    const size_t slash = rest.find('/');
    std::string hostPort = rest.substr(0, slash);
    out.basePath = slash == std::string::npos ? std::string() : rest.substr(slash);
    while (!out.basePath.empty() && out.basePath.back() == '/') out.basePath.pop_back();
    const size_t colon = hostPort.rfind(':');
    if (colon != std::string::npos && hostPort.find(']') == std::string::npos) {
        out.host = hostPort.substr(0, colon);
        out.port = std::atoi(hostPort.c_str() + colon + 1);
    } else {
        out.host = hostPort;
        out.port = 80;
    }
    if (out.host.empty() || out.port <= 0 || out.port > 65535) {
        error = "invalid --forgejo URL: " + url;
        return false;
    }
    return true;
}

ForgejoUser FetchUser(const ForgejoConfig& config, const std::string& token) {
    ForgejoUser user;
    if (token.empty() || token.size() > 512 || token.find_first_of("\r\n ") != std::string::npos) {
        user.error = "invalid token";
        return user;
    }
    const HttpResult r = HttpGet(config, "/api/v1/user", token);
    if (r.status == 0) {
        user.unreachable = true;
        user.error = r.error;
        return user;
    }
    if (r.status == 401 || r.status == 403) {
        user.error = "Forgejo rejected the token (check it has the read:user scope)";
        return user;
    }
    Json json;
    if (r.status != 200 || !JsonParser(r.body).parse(json)) {
        user.unreachable = true;
        user.error = "Forgejo answered HTTP " + std::to_string(r.status);
        return user;
    }
    user.login = json.str("login");
    user.fullName = json.str("full_name");
    if (const Json* id = json.get("id")) user.id = static_cast<long long>(id->number);
    user.ok = !user.login.empty();
    if (!user.ok) user.error = "Forgejo returned no login for this token";
    return user;
}

RepoAccess CheckRepoAccess(const ForgejoConfig& config, const std::string& token, const std::string& repo,
                           std::string* canonicalName) {
    const HttpResult r = HttpGet(config, "/api/v1/repos/" + repo, token);
    if (r.status == 0) return RepoAccess::Unreachable;
    if (r.status == 404 || r.status == 401 || r.status == 403) return RepoAccess::NotFound;
    Json json;
    if (r.status != 200 || !JsonParser(r.body).parse(json)) return RepoAccess::Unreachable;
    if (canonicalName) *canonicalName = json.str("full_name");
    const Json* perms = json.get("permissions");
    if (perms && (perms->flag("push") || perms->flag("admin"))) return RepoAccess::Write;
    return RepoAccess::ReadOnly;
}

}  // namespace ModuNetServer
