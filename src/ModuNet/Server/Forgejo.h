#pragma once

// Forgejo identity and permission checks for ModuNetServer.
//
// Every call blocks (it is a plain HTTP/1.1 request), so the server runs them on worker
// threads. Forgejo is expected on the same machine or private network: the server talks
// to it over plain http (e.g. http://127.0.0.1:3000). Users authenticate with a Forgejo
// access token (Settings > Applications) that has read:user and read:repository scope;
// the server only ever forwards it to Forgejo and never stores it on disk.

#include <string>

namespace ModuNetServer {

struct ForgejoConfig {
    std::string host = "127.0.0.1";
    int port = 3000;
    std::string basePath;  // e.g. "/git" when Forgejo is served under a sub-path; no trailing slash
    std::string publicUrl; // shown to users so they know where to make a token
};

// Parses "http://host[:port][/path]". https is rejected: talk to Forgejo locally.
bool ParseForgejoUrl(const std::string& url, ForgejoConfig& out, std::string& error);

struct ForgejoUser {
    bool ok = false;
    bool unreachable = false;  // network/HTTP failure, as opposed to a rejected token
    long long id = 0;
    std::string login;
    std::string fullName;
    std::string error;
};

ForgejoUser FetchUser(const ForgejoConfig& config, const std::string& token);

enum class RepoAccess { Write, ReadOnly, NotFound, Unreachable };

// The token holder's access to owner/name. Write = push permission (or admin).
RepoAccess CheckRepoAccess(const ForgejoConfig& config, const std::string& token, const std::string& repo,
                           std::string* canonicalName = nullptr);

}  // namespace ModuNetServer
