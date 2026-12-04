// Parlex dashboard panel (Tools > Parlex). Port of the dashboard tabs of Parlex for Unity's
// editor window (com.csvrstudios.parlex/Editor/ParlexWindow.cs): it talks to the title's
// server web API (POST <host>/t/<TitleId>/Server/<Call>, X-Parlex-Key header) with the
// title secret, so it can read analytics, look up and ban players, switch servers, read
// client errors, edit title data and pause sales.
//
// The Unity-only parts (Photon/VR repair, prefab and panel builders, scene auto-setup,
// presets) are not ported; scripts use ParlexManager / `add Parlex;` for the runtime side.
//
// Storage: the host and Title ID live in <project>/ProjectSettings/Parlex.ini. The secret
// stays on this computer only ($XDG_CONFIG_HOME/Modularity/parlex-secrets.ini, mode 0600),
// never in the project or a build.

#include "Engine.h"

#if !MODULARITY_RUNTIME_ONLY

#include "Network/HttpClient.h"
#include "ModuJson.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#include <shellapi.h>
#else
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
extern char** environ;
#endif

namespace {

using ModuCPP::Json;

const char* const kDefaultHost = "https://parlex.csvrstudios.com";

const ImVec4 kTeal(0.30f, 0.80f, 0.78f, 1.0f);
const ImVec4 kGood(0.36f, 0.82f, 0.48f, 1.0f);
const ImVec4 kBad(0.93f, 0.38f, 0.38f, 1.0f);
const ImVec4 kWarn(0.96f, 0.72f, 0.30f, 1.0f);
const ImVec4 kDim(0.62f, 0.65f, 0.70f, 1.0f);

struct ParlexResult {
    bool ok = false;
    int code = 0;
    Json data;
    std::string error;
    std::string errorName;

    static ParlexResult FromResponse(const Net::Http::Response& response) {
        ParlexResult r;
        r.code = response.status;
        bool parsed = false;
        const Json root = Json::Parse(response.body, &parsed);
        if (parsed && response.status == 200 && root["data"].IsObject()) {
            r.ok = true;
            r.data = root["data"];
            return r;
        }
        r.error = parsed && root.Has("errorMessage") ? root["errorMessage"].AsString()
                  : !response.error.empty() ? response.error
                  : "No answer from Parlex";
        r.errorName = parsed && root.Has("error") ? root["error"].AsString() : "NoConnection";
        return r;
    }
};

struct PendingConfirm {
    std::string title;
    std::string text;
    std::string okLabel;
    std::function<void()> action;
};

struct ParlexPanelState {
    enum Tab { Overview, Players, Servers, Errors, Data, Shop, Connect, News, TabCount };

    fs::path loadedProject;
    bool settingsLoaded = false;
    std::string host = kDefaultHost;
    std::string titleId;
    std::string secret;
    bool showHost = false;
    bool connected = false;
    int tab = Overview;
    int requestTab = -1;   // set to switch tabs programmatically
    std::string status;
    int statusKind = 0;    // 0 neutral, 1 ok, 2 bad
    std::string notice;

    std::map<std::string, std::shared_ptr<ParlexResult>> results;
    std::set<std::string> busy;
    double analyticsLoaded = -1.0;

    std::string playerSearch;
    std::string openPlayer;
    std::string gameMessage;
    bool gameMessageLoaded = false;
    std::string editKey;
    std::string editText;
    std::string newKey;
    std::string newValue;
    std::string addProduct = "pun";
    std::string addAppId;
    std::string addRegion;
    int ccuLimit = 20;

    PendingConfirm confirm;
    bool confirmOpenRequested = false;
};

ParlexPanelState& Panel() {
    static ParlexPanelState state;
    return state;
}

// --- Small helpers -------------------------------------------------------------------

std::string Trim(const std::string& s) {
    size_t b = 0, e = s.size();
    while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return s.substr(b, e - b);
}

std::string TrimTrailingSlash(std::string s) {
    while (!s.empty() && s.back() == '/') s.pop_back();
    return s;
}

std::string Cut(std::string text, size_t n) {
    std::replace(text.begin(), text.end(), '\n', ' ');
    return text.size() > n ? text.substr(0, n) + "..." : text;
}

bool ContainsNoCase(const std::string& haystack, const char* needle) {
    std::string h = haystack;
    std::transform(h.begin(), h.end(), h.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return h.find(needle) != std::string::npos;
}

bool InputString(const char* label, std::string& value, ImGuiInputTextFlags flags = 0) {
    char buffer[1024];
    std::snprintf(buffer, sizeof(buffer), "%s", value.c_str());
    if (ImGui::InputText(label, buffer, sizeof(buffer), flags)) {
        value = buffer;
        return true;
    }
    return false;
}

bool InputStringHint(const char* label, const char* hint, std::string& value, ImGuiInputTextFlags flags = 0) {
    char buffer[1024];
    std::snprintf(buffer, sizeof(buffer), "%s", value.c_str());
    if (ImGui::InputTextWithHint(label, hint, buffer, sizeof(buffer), flags)) {
        value = buffer;
        return true;
    }
    return false;
}

bool InputMultiline(const char* label, std::string& value, const ImVec2& size) {
    std::vector<char> buffer(std::max<size_t>(value.size() + 4096, 8192));
    std::snprintf(buffer.data(), buffer.size(), "%s", value.c_str());
    if (ImGui::InputTextMultiline(label, buffer.data(), buffer.size(), size)) {
        value = buffer.data();
        return true;
    }
    return false;
}

// "2026-11-30T09:12:33.123Z" -> "12 min ago"
std::string Ago(const std::string& iso) {
    int y = 0, mo = 0, d = 0, h = 0, mi = 0, s = 0;
    if (iso.empty() || std::sscanf(iso.c_str(), "%d-%d-%dT%d:%d:%d", &y, &mo, &d, &h, &mi, &s) < 3) return "never";
    std::tm t{};
    t.tm_year = y - 1900;
    t.tm_mon = mo - 1;
    t.tm_mday = d;
    t.tm_hour = h;
    t.tm_min = mi;
    t.tm_sec = s;
#if defined(_WIN32)
    const std::time_t when = _mkgmtime(&t);
#else
    const std::time_t when = timegm(&t);
#endif
    const double minutes = std::difftime(std::time(nullptr), when) / 60.0;
    char buf[64];
    if (minutes < 1.0) return "just now";
    if (minutes < 60.0) { std::snprintf(buf, sizeof(buf), "%d min ago", static_cast<int>(minutes)); return buf; }
    if (minutes < 60.0 * 24.0) { std::snprintf(buf, sizeof(buf), "%d h ago", static_cast<int>(minutes / 60.0)); return buf; }
    std::snprintf(buf, sizeof(buf), "%d d ago", static_cast<int>(minutes / 1440.0));
    return buf;
}

void PrettyJson(const Json& value, int depth, std::string& out) {
    const std::string pad(static_cast<size_t>(depth + 1) * 2, ' ');
    const std::string closePad(static_cast<size_t>(depth) * 2, ' ');
    if (value.IsObject()) {
        if (value.Empty()) { out += "{}"; return; }
        out += "{\n";
        const auto& keys = value.Keys();
        const auto& values = value.Values();
        for (size_t i = 0; i < keys.size(); ++i) {
            out += pad + Json(keys[i]).Dump() + ": ";
            PrettyJson(values[i], depth + 1, out);
            out += i + 1 < keys.size() ? ",\n" : "\n";
        }
        out += closePad + "}";
    } else if (value.IsArray()) {
        if (value.Empty()) { out += "[]"; return; }
        out += "[\n";
        const auto& items = value.Items();
        for (size_t i = 0; i < items.size(); ++i) {
            out += pad;
            PrettyJson(items[i], depth + 1, out);
            out += i + 1 < items.size() ? ",\n" : "\n";
        }
        out += closePad + "]";
    } else {
        out += value.Dump();
    }
}

// Pretty-print text that is JSON; leave anything else untouched.
std::string Tidy(const std::string& text) {
    const std::string trimmed = Trim(text);
    if (trimmed.empty() || (trimmed[0] != '{' && trimmed[0] != '[')) return text;
    bool ok = false;
    const Json parsed = Json::Parse(trimmed, &ok);
    if (!ok) return text;
    std::string out;
    PrettyJson(parsed, 0, out);
    return out;
}

bool ValidDataKey(const std::string& key) {
    if (key.empty() || key.size() > 64 || key[0] == '_') return false;
    for (unsigned char c : key) {
        if (!std::isalnum(c) && c != '_' && c != '.' && c != '-') return false;
    }
    return true;
}

void OpenUrl(const std::string& url) {
#if defined(_WIN32)
    ShellExecuteA(nullptr, "open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
#else
    // No shell: the URL carries user-typed text (title ID, host).
    pid_t pid = 0;
    const char* argv[] = {"xdg-open", url.c_str(), nullptr};
    if (posix_spawnp(&pid, "xdg-open", nullptr, nullptr, const_cast<char* const*>(argv), environ) == 0) {
        // xdg-open returns quickly after handing off; reap it so no zombie is left.
        int st = 0;
        waitpid(pid, &st, WNOHANG);
    }
#endif
}

// --- Settings ------------------------------------------------------------------------

fs::path SecretsFile() {
#if defined(_WIN32)
    if (const char* appData = std::getenv("APPDATA")) {
        if (*appData) return fs::path(appData) / "Modularity" / "parlex-secrets.ini";
    }
    return {};
#else
    if (const char* xdg = std::getenv("XDG_CONFIG_HOME")) {
        if (*xdg) return fs::path(xdg) / "Modularity" / "parlex-secrets.ini";
    }
    if (const char* home = std::getenv("HOME")) {
        if (*home) return fs::path(home) / ".config" / "Modularity" / "parlex-secrets.ini";
    }
    return {};
#endif
}

std::map<std::string, std::string> ReadIni(const fs::path& path) {
    std::map<std::string, std::string> values;
    std::ifstream in(path);
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const size_t eq = line.find('=');
        if (eq == std::string::npos || line[0] == '#') continue;
        values[line.substr(0, eq)] = line.substr(eq + 1);
    }
    return values;
}

bool WriteIni(const fs::path& path, const std::map<std::string, std::string>& values, bool privateFile) {
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    std::ofstream out(path, std::ios::trunc);
    if (!out) return false;
    for (const auto& kv : values) out << kv.first << '=' << kv.second << '\n';
    out.close();
#if !defined(_WIN32)
    if (privateFile) chmod(path.c_str(), S_IRUSR | S_IWUSR);
#else
    (void)privateFile;
#endif
    return true;
}

std::string SecretKeyFor(const std::string& title) { return "secret." + title; }

void LoadSettings(ParlexPanelState& p, const fs::path& projectRoot) {
    p.loadedProject = projectRoot;
    p.settingsLoaded = true;
    p.host = kDefaultHost;
    p.titleId.clear();
    p.secret.clear();
    p.results.clear();
    p.connected = false;
    p.analyticsLoaded = -1.0;
    if (!projectRoot.empty()) {
        auto values = ReadIni(projectRoot / "ProjectSettings" / "Parlex.ini");
        if (!values["host"].empty()) p.host = values["host"];
        p.titleId = values["titleId"];
    }
    const fs::path secrets = SecretsFile();
    if (!p.titleId.empty() && !secrets.empty()) p.secret = ReadIni(secrets)[SecretKeyFor(p.titleId)];
}

void SaveSettings(const ParlexPanelState& p) {
    if (!p.loadedProject.empty()) {
        WriteIni(p.loadedProject / "ProjectSettings" / "Parlex.ini",
                 {{"host", p.host}, {"titleId", p.titleId}}, false);
    }
    const fs::path secrets = SecretsFile();
    if (!secrets.empty() && !p.titleId.empty()) {
        auto values = ReadIni(secrets);
        values[SecretKeyFor(p.titleId)] = Trim(p.secret);
        WriteIni(secrets, values, true);
    }
}

// --- Requests ------------------------------------------------------------------------

bool Ready(const ParlexPanelState& p) { return !Trim(p.titleId).empty() && !Trim(p.secret).empty(); }

void Post(const std::string& path, const Json& body, std::function<void(const ParlexResult&)> done,
          std::function<void()> released = std::function<void()>()) {
    ParlexPanelState& p = Panel();
    Net::Http::Request request;
    request.method = "POST";
    request.url = TrimTrailingSlash(Trim(p.host)) + "/t/" + Trim(p.titleId) + path;
    request.headers.push_back({"Content-Type", "application/json"});
    request.headers.push_back({"X-Parlex-Key", Trim(p.secret)});
    request.body = body.IsNull() ? std::string("{}") : body.Dump();
    request.timeoutSeconds = 20;
    Net::Http::Send(std::move(request),
                    [done](const Net::Http::Response& response) {
                        if (done) done(ParlexResult::FromResponse(response));
                    },
                    std::move(released));
}

// Cached GET-style call: fetched once per key until Drop(key).
void Fetch(const std::string& key, const std::string& path, const Json& body = Json::Object()) {
    ParlexPanelState& p = Panel();
    if (!Ready(p) || p.busy.count(key) || p.results.count(key)) return;
    p.busy.insert(key);
    Post(path, body,
         [key](const ParlexResult& r) { Panel().results[key] = std::make_shared<ParlexResult>(r); },
         [key]() { Panel().busy.erase(key); });
}

const ParlexResult* Got(const std::string& key) {
    auto& results = Panel().results;
    auto it = results.find(key);
    return it == results.end() ? nullptr : it->second.get();
}

void Drop(const std::string& key) { Panel().results.erase(key); }

void Ask(const std::string& title, const std::string& text, const std::string& okLabel, std::function<void()> action) {
    ParlexPanelState& p = Panel();
    p.confirm = PendingConfirm{title, text, okLabel, std::move(action)};
    p.confirmOpenRequested = true;
}

// --- Drawing helpers -----------------------------------------------------------------

void Heading(const char* title, const char* hint = nullptr) {
    ImGui::Spacing();
    ImGui::SeparatorText(title);
    if (hint && *hint) {
        ImGui::PushStyleColor(ImGuiCol_Text, kDim);
        ImGui::TextWrapped("%s", hint);
        ImGui::PopStyleColor();
    }
}

void Dim(const std::string& text) {
    ImGui::PushStyleColor(ImGuiCol_Text, kDim);
    ImGui::TextWrapped("%s", text.c_str());
    ImGui::PopStyleColor();
}

void Dot(const ImVec4& color, float radius = 5.0f) {
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    const float h = ImGui::GetTextLineHeight();
    ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(pos.x + radius, pos.y + h * 0.5f), radius,
                                                ImGui::GetColorU32(color));
    ImGui::Dummy(ImVec2(radius * 2.0f + 4.0f, h));
    ImGui::SameLine();
}

void Pill(const std::string& text, const ImVec4& color) {
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(color.x, color.y, color.z, 0.22f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(color.x, color.y, color.z, 0.22f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(color.x, color.y, color.z, 0.22f));
    ImGui::PushStyleColor(ImGuiCol_Text, color);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 9.0f);
    ImGui::SmallButton(text.c_str());
    ImGui::PopStyleVar();
    ImGui::PopStyleColor(4);
}

bool DangerButton(const char* label) {
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.55f, 0.18f, 0.18f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.70f, 0.24f, 0.24f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.80f, 0.28f, 0.28f, 1.0f));
    const bool pressed = ImGui::Button(label);
    ImGui::PopStyleColor(3);
    return pressed;
}

bool PrimaryButton(const char* label) {
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.16f, 0.50f, 0.50f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.20f, 0.60f, 0.60f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.24f, 0.68f, 0.68f, 1.0f));
    const bool pressed = ImGui::Button(label);
    ImGui::PopStyleColor(3);
    return pressed;
}

// Returns true when the result is missing or failed (and drew a message for it).
bool Failed(const ParlexResult* r) {
    if (!r) { Dim("Loading..."); return true; }
    if (!r->ok) {
        ImGui::PushStyleColor(ImGuiCol_Text, kBad);
        ImGui::TextWrapped("%s", r->errorName == "AccessRevoked" ? "Your access to Parlex was turned off." : r->error.c_str());
        ImGui::PopStyleColor();
        return true;
    }
    return false;
}

void NotConnected(const char* what) {
    ImGui::Spacing();
    ImGui::TextUnformatted("Not connected yet");
    Dim(what);
    if (PrimaryButton("Go to Connect")) Panel().requestTab = ParlexPanelState::Connect;
}

void Stat(const char* label, int value, const ImVec4& accent) {
    ImGui::PushStyleColor(ImGuiCol_Text, accent);
    ImGui::Text("%d", value);
    ImGui::PopStyleColor();
    Dim(label);
}

std::string DashboardUrl(const std::string& suffix = std::string()) {
    const ParlexPanelState& p = Panel();
    std::string url = TrimTrailingSlash(Trim(p.host)) + "/console";
    if (!Trim(p.titleId).empty()) url += "#/" + Trim(p.titleId) + suffix;
    return url;
}

// --- Tabs ----------------------------------------------------------------------------

void DrawOverview() {
    ParlexPanelState& p = Panel();
    if (!Ready(p)) { NotConnected("Enter your Title ID and secret to see your game's numbers."); return; }
    const double now = ImGui::GetTime();
    if (p.analyticsLoaded < 0.0 || now - p.analyticsLoaded > 30.0) {
        p.analyticsLoaded = now;
        Drop("analytics");
    }
    Fetch("analytics", "/Server/GetAnalytics");
    Fetch("policy", "/Server/GetPolicy");
    Fetch("servers", "/Server/ListServers");
    const ParlexResult* a = Got("analytics");
    if (a && a->ok) p.connected = true;
    if (Failed(a)) return;
    const Json& d = a->data;

    const ParlexResult* srv = Got("servers");
    const bool listed = srv && srv->ok && !srv->data["Servers"].Empty();
    const bool signedIn = d["Players"].AsInt() > 0;
    if (!(listed && signedIn)) {
        Heading("Getting set up");
        Dot(kGood); ImGui::TextUnformatted("Connected to Parlex");
        Dot(listed ? kGood : kDim); ImGui::TextUnformatted("Your servers are listed");
        if (!listed) { ImGui::SameLine(); if (ImGui::SmallButton("Open Servers")) p.requestTab = ParlexPanelState::Servers; }
        Dot(signedIn ? kGood : kDim); ImGui::TextUnformatted("A player has signed in");
    }

    Heading("Players");
    struct Card { const char* label; const char* key; ImVec4 accent; };
    const Card cards[] = {
        {"Players", "Players", kTeal}, {"Online now", "OnlineNow", kGood},
        {"Active today", "Active24h", kTeal}, {"New today", "NewToday", kGood},
        {"Active this week", "Active7d", kTeal}, {"Signed in, last hour", "SignedInLastHour", kTeal},
        {"Banned", "ActiveBans", kBad}, {"Open flags", "OpenFlags", kWarn}};
    const int columns = ImGui::GetContentRegionAvail().x > 520.0f ? 4 : 2;
    if (ImGui::BeginTable("##parlex_stats", columns, ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_SizingStretchSame)) {
        for (const Card& c : cards) {
            ImGui::TableNextColumn();
            Stat(c.label, d[c.key].AsInt(), c.accent);
        }
        ImGui::EndTable();
    }

    Heading("Game status");
    const ParlexResult* pol = Got("policy");
    if (pol && pol->ok) {
        const bool open = pol->data["LoginEnabled"].AsBool(true);
        Dot(open ? kGood : kBad);
        ImGui::TextUnformatted(open ? "Open. Players can sign in." : "Closed for maintenance.");
        if (!open) {
            const std::string message = pol->data["MaintenanceMessage"].AsString();
            Dim("Players see: " + (message.empty() ? std::string("(no message)") : message));
        } else {
            if (!p.gameMessageLoaded) { p.gameMessage = pol->data["MaintenanceMessage"].AsString(); p.gameMessageLoaded = true; }
            ImGui::SetNextItemWidth(-1.0f);
            InputStringHint("##parlex_closed_msg", "Message players see while it is closed", p.gameMessage);
        }
        const Json policy = pol->data;
        auto setOpen = [policy, open]() {
            Json body = Json::Object();
            body.Set("AllowNewAccounts", policy["AllowNewAccounts"].AsBool(true));
            body.Set("LoginEnabled", !open);
            body.Set("MaintenanceMessage", open ? Panel().gameMessage : std::string());
            body.Set("ClientFriends", policy["ClientFriends"].AsBool(true));
            Post("/Server/SetPolicy", body, [](const ParlexResult& r) {
                ParlexPanelState& s = Panel();
                s.gameMessageLoaded = false;
                if (!r.ok) s.notice = "Could not change it: " + r.error;
                Drop("policy");
            });
        };
        if (open) {
            if (DangerButton("Close the game")) {
                Ask("Close the game?", "Players cannot sign in until you open it again. Players already in a game stay connected.",
                    "Close it", setOpen);
            }
        } else if (PrimaryButton("Open the game")) {
            setOpen();
        }
    } else if (pol && !pol->ok) {
        Failed(pol);
    }

    Heading("Sign-ins, last 7 days");
    const Json& days = d["Days"];
    int maxPlayers = 1;
    for (const Json& day : days.Items()) maxPlayers = std::max(maxPlayers, day["Players"].AsInt());
    {
        const float width = ImGui::GetContentRegionAvail().x;
        const float height = 110.0f;
        const ImVec2 origin = ImGui::GetCursorScreenPos();
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const float labelH = ImGui::GetTextLineHeight() + 2.0f;
        const float plotH = height - labelH;
        const size_t count = days.Size();
        dl->AddLine(ImVec2(origin.x, origin.y + plotH), ImVec2(origin.x + width, origin.y + plotH),
                    ImGui::GetColorU32(ImGuiCol_Separator));
        const float barW = count > 0 ? width / static_cast<float>(count) : 0.0f;
        for (size_t i = 0; i < count; ++i) {
            const Json& day = days[i];
            const int n = day["Players"].AsInt();
            const float h = std::max(3.0f, (plotH - 14.0f) * static_cast<float>(n) / static_cast<float>(maxPlayers));
            const float x0 = origin.x + barW * static_cast<float>(i) + barW * 0.2f;
            const float x1 = x0 + barW * 0.6f;
            const ImVec4 color = i + 1 == count ? kTeal : ImVec4(0.30f, 0.60f, 0.68f, 1.0f);
            dl->AddRectFilled(ImVec2(x0, origin.y + plotH - h), ImVec2(x1, origin.y + plotH), ImGui::GetColorU32(color), 3.0f);
            char value[16];
            std::snprintf(value, sizeof(value), "%d", n);
            const ImVec2 vs = ImGui::CalcTextSize(value);
            dl->AddText(ImVec2((x0 + x1 - vs.x) * 0.5f, origin.y + plotH - h - vs.y - 1.0f), ImGui::GetColorU32(kDim), value);
            std::string label = day["Day"].AsString();
            if (label.size() >= 10) label = label.substr(5);
            const ImVec2 ls = ImGui::CalcTextSize(label.c_str());
            dl->AddText(ImVec2((x0 + x1 - ls.x) * 0.5f, origin.y + plotH + 2.0f), ImGui::GetColorU32(kDim), label.c_str());
        }
        ImGui::Dummy(ImVec2(width, height));
    }

    const Json& countries = d["Countries"];
    const Json& methods = d["SignInMethods"];
    if (!countries.Empty() || !methods.Empty()) {
        Heading("Where players are", "Countries this week, and the ways players have linked their account.");
        int countryMax = 1;
        for (const Json& c : countries.Items()) countryMax = std::max(countryMax, c["Players"].AsInt());
        for (const Json& c : countries.Items()) {
            const int n = c["Players"].AsInt();
            ImGui::Text("%-4s", c["Country"].AsString().c_str());
            ImGui::SameLine(60.0f);
            char overlay[16];
            std::snprintf(overlay, sizeof(overlay), "%d", n);
            ImGui::PushStyleColor(ImGuiCol_PlotHistogram, kTeal);
            ImGui::ProgressBar(static_cast<float>(n) / static_cast<float>(countryMax), ImVec2(-1.0f, 0.0f), overlay);
            ImGui::PopStyleColor();
        }
        bool first = true;
        for (size_t i = 0; i < methods.Keys().size(); ++i) {
            if (!first) ImGui::SameLine();
            Pill(methods.Keys()[i] + " " + methods.Values()[i].AsString(), kTeal);
            first = false;
        }
    }

    Heading("Recent sign-ins");
    const Json& recent = d["Recent"];
    if (recent.Empty()) {
        Dim("Nobody yet.");
    } else if (ImGui::BeginTable("##parlex_recent", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
        for (const Json& m : recent.Items()) {
            const std::string name = m["Name"].AsString();
            ImGui::TableNextColumn(); ImGui::TextUnformatted(name.empty() ? "(no name)" : name.c_str());
            ImGui::TableNextColumn(); Dim(m["Country"].AsString());
            ImGui::TableNextColumn(); Dim(Ago(m["At"].AsString()));
        }
        ImGui::EndTable();
    }
    ImGui::Spacing();
    if (ImGui::Button("Open the full dashboard")) OpenUrl(DashboardUrl());
}

void DrawPlayers() {
    ParlexPanelState& p = Panel();
    if (!Ready(p)) { NotConnected("Enter your Title ID and secret to look up players."); return; }
    ImGui::SetNextItemWidth(std::max(120.0f, ImGui::GetContentRegionAvail().x - 150.0f));
    const bool enter = InputStringHint("##parlex_player_search", "Search by name, ID or custom ID", p.playerSearch,
                                       ImGuiInputTextFlags_EnterReturnsTrue);
    ImGui::SameLine();
    if (PrimaryButton("Search") || enter) { p.openPlayer.clear(); Drop("players"); }
    ImGui::SameLine();
    if (ImGui::Button("Clear")) { p.playerSearch.clear(); p.openPlayer.clear(); Drop("players"); }

    Json query = Json::Object();
    query.Set("Search", Trim(p.playerSearch));
    query.Set("Limit", 25);
    Fetch("players", "/Server/ListPlayers", query);
    const ParlexResult* res = Got("players");
    if (Failed(res)) return;
    const int total = res->data["Total"].AsInt();
    Dim(std::to_string(total) + " players" + (total > 25 ? ", showing the first 25. Search to narrow it down." : ""));

    for (const Json& player : res->data["Players"].Items()) {
        const std::string id = player["PlayFabId"].AsString();
        const std::string name = player["DisplayName"].AsString();
        const std::string shown = name.empty() ? "(no name)" : name;
        const bool banned = player["Banned"].AsBool();
        ImGui::PushID(id.c_str());
        const bool isOpen = p.openPlayer == id;
        ImGui::SetNextItemOpen(isOpen, ImGuiCond_Always);
        const std::string header = shown + "   " + player["Country"].AsString() + "   seen " + Ago(player["LastLogin"].AsString()) +
                                   (banned ? "   [banned]" : "") + "###player";
        const bool expanded = ImGui::CollapsingHeader(header.c_str());
        if (expanded != isOpen) p.openPlayer = expanded ? id : std::string();
        if (expanded) {
            Json profileQuery = Json::Object();
            profileQuery.Set("PlayFabId", id);
            Fetch("prof:" + id, "/Server/GetPlayerProfileFull", profileQuery);
            const ParlexResult* prof = Got("prof:" + id);
            const Json* d = prof && prof->ok ? &prof->data : nullptr;
            const Json& discord = d ? (*d)["Discord"] : Json::Object();
            const bool bannedNow = d ? (*d)["Banned"].AsBool() : banned;
            ImGui::Indent();
            Pill(bannedNow ? "Banned" : "Good standing", bannedNow ? kBad : kGood);

            std::string discordLine = "not linked to Discord";
            if (!prof) discordLine = "loading...";
            else if (discord.IsObject() && !discord.Empty()) {
                discordLine = discord["Name"].AsString();
                if (!discord["Id"].AsString().empty()) discordLine += "  (" + discord["Id"].AsString() + ")";
                const std::string source = discord["Source"].AsString();
                discordLine += "  via " + (source.empty() ? std::string("Parlex bot") : source);
            }
            std::string where = d ? (*d)["City"].AsString() : std::string();
            const std::string country = d ? (*d)["Country"].AsString() : player["Country"].AsString();
            if (!where.empty() && !country.empty()) where += ", ";
            where += country;
            if (ImGui::BeginTable("##details", 2, ImGuiTableFlags_SizingFixedFit)) {
                auto row = [](const char* label, const std::string& value) {
                    ImGui::TableNextColumn(); Dim(label);
                    ImGui::TableNextColumn(); ImGui::TextUnformatted(Cut(value, 110).c_str());
                };
                row("Player ID", id);
                row("Discord", discordLine);
                row("Where", where);
                row("Seen", Ago(player["LastLogin"].AsString()));
                row("Created", Ago(player["Created"].AsString()));
                row("First sign-in", player["FirstLoginType"].AsString());
                ImGui::EndTable();
            }
            if (ImGui::Button("Copy ID")) { ImGui::SetClipboardText(id.c_str()); p.notice = "Copied " + id; }
            ImGui::SameLine();
            if (ImGui::Button("Open in dashboard")) OpenUrl(DashboardUrl("/player/" + id));
            ImGui::SameLine();
            if (!bannedNow) {
                if (DangerButton("Ban 24 h")) {
                    Ask("Ban " + shown + "?", "They cannot sign in for 24 hours.", "Ban", [id]() {
                        Json ban = Json::Object();
                        ban.Set("PlayFabId", id);
                        ban.Set("Reason", "Banned from the Modularity Parlex panel");
                        ban.Set("DurationInHours", 24);
                        Json body = Json::Object();
                        body.Set("Bans", Json::List({ban}));
                        Post("/Server/BanUsers", body, [id](const ParlexResult& r) {
                            if (!r.ok) Panel().notice = "Could not ban: " + r.error;
                            Drop("players"); Drop("prof:" + id);
                        });
                    });
                }
            } else if (PrimaryButton("Unban")) {
                Json body = Json::Object();
                body.Set("PlayFabId", id);
                Post("/Server/RevokeAllBansForUser", body, [id](const ParlexResult& r) {
                    if (!r.ok) Panel().notice = "Could not unban: " + r.error;
                    Drop("players"); Drop("prof:" + id);
                });
            }
            ImGui::Unindent();
        }
        ImGui::PopID();
    }
}

void DrawServers() {
    ParlexPanelState& p = Panel();
    if (!Ready(p)) { NotConnected("Enter your Title ID and secret to manage servers."); return; }
    Fetch("servers", "/Server/ListServers");
    const ParlexResult* res = Got("servers");
    if (!Failed(res)) {
        const Json& list = res->data["Servers"];
        int online = 0, ccu = 0, cap = 0;
        for (const Json& sv : list.Items()) {
            if (sv["Status"].AsString() == "online") ++online;
            ccu += sv["Ccu"].AsInt();
            cap += sv["CcuLimit"].AsInt();
        }
        std::string summary = std::to_string(list.Size()) + " servers, " + std::to_string(online) + " online";
        if (cap > 0) summary += ", " + std::to_string(ccu) + " of " + std::to_string(cap) + " player slots in use";
        Dim(summary);
        ImGui::SameLine();
        if (ImGui::SmallButton("Refresh")) Drop("servers");
        if (list.Empty()) Dim("No servers listed yet. Add a Photon app below, or list servers in the dashboard.");

        static const char* kStates[] = {"online", "maintenance", "offline"};
        if (!list.Empty() && ImGui::BeginTable("##parlex_servers", 4, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
            ImGui::TableSetupColumn("Server", ImGuiTableColumnFlags_WidthStretch, 3.0f);
            ImGui::TableSetupColumn("Kind", ImGuiTableColumnFlags_WidthStretch, 2.0f);
            ImGui::TableSetupColumn("Players", ImGuiTableColumnFlags_WidthStretch, 2.0f);
            ImGui::TableSetupColumn("Status", ImGuiTableColumnFlags_WidthFixed, 120.0f);
            ImGui::TableHeadersRow();
            for (const Json& sv : list.Items()) {
                const std::string id = sv["ServerId"].AsString();
                const std::string st = sv["Status"].AsString();
                const int n = sv["Ccu"].AsInt(), limit = sv["CcuLimit"].AsInt();
                ImGui::PushID(id.c_str());
                ImGui::TableNextColumn();
                Dot(st == "online" ? kGood : st == "maintenance" ? kWarn : kBad);
                ImGui::TextUnformatted(sv["Name"].AsString().c_str());
                ImGui::TableNextColumn();
                Dim(sv["Product"].AsString() + (sv["Region"].AsString().empty() ? "" : "   " + sv["Region"].AsString()));
                ImGui::TableNextColumn();
                if (limit > 0) {
                    char overlay[32];
                    std::snprintf(overlay, sizeof(overlay), "%d / %d", n, limit);
                    ImGui::PushStyleColor(ImGuiCol_PlotHistogram, n >= limit ? kBad : kTeal);
                    ImGui::ProgressBar(std::min(1.0f, static_cast<float>(n) / static_cast<float>(limit)), ImVec2(-1.0f, 0.0f), overlay);
                    ImGui::PopStyleColor();
                } else {
                    ImGui::Text("%d", n);
                }
                ImGui::TableNextColumn();
                int current = 0;
                for (int i = 0; i < 3; ++i) if (st == kStates[i]) current = i;
                int pick = current;
                ImGui::SetNextItemWidth(-1.0f);
                if (ImGui::Combo("##status", &pick, kStates, 3) && pick != current) {
                    Json body = Json::Object();
                    body.Set("ServerId", id);
                    body.Set("Status", std::string(kStates[pick]));
                    Post("/Server/SetServerStatus", body, [](const ParlexResult& r) {
                        if (!r.ok) Panel().notice = "Could not change the status: " + r.error;
                        Drop("servers");
                    });
                }
                ImGui::PopID();
            }
            ImGui::EndTable();
        }
    }

    Heading("Add capacity",
            "Need more players at once? Make another Photon app on Photon's website, then add its App ID here. "
            "The game picks the app with the most room, with no new build.");
    ImGui::SetNextItemWidth(220.0f);
    InputStringHint("Product##parlex_add", "pun, voice, chat, fusion", p.addProduct);
    ImGui::SetNextItemWidth(-140.0f);
    InputStringHint("Photon App ID##parlex_add", "xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx", p.addAppId);
    ImGui::SetNextItemWidth(220.0f);
    InputStringHint("Region (optional)##parlex_add", "us, eu, asia ...", p.addRegion);
    ImGui::SetNextItemWidth(220.0f);
    if (ImGui::InputInt("Player limit##parlex_add", &p.ccuLimit)) p.ccuLimit = std::max(0, p.ccuLimit);
    Dim("Photon's free plan allows 20 players at once per app. Parlex stops sending players to an app that is full.");
    ImGui::BeginDisabled(Trim(p.addAppId).empty());
    if (PrimaryButton("Add this Photon app")) {
        std::string product = Trim(p.addProduct);
        std::transform(product.begin(), product.end(), product.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        const std::string appId = Trim(p.addAppId);
        const std::string region = Trim(p.addRegion);
        std::string upper = product;
        std::transform(upper.begin(), upper.end(), upper.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
        std::string idTail = appId.substr(0, std::min<size_t>(8, appId.size()));
        std::transform(idTail.begin(), idTail.end(), idTail.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        Json body = Json::Object();
        body.Set("ServerId", "photon-" + product + "-" + idTail);
        body.Set("Name", "Photon " + upper + (region.empty() ? std::string() : " (" + region + ")"));
        body.Set("Kind", "photon");
        body.Set("Region", region);
        body.Set("Product", product);
        body.Set("AppId", appId);
        body.Set("CcuLimit", p.ccuLimit);
        Post("/Server/RegisterServer", body, [](const ParlexResult& r) {
            ParlexPanelState& s = Panel();
            if (r.ok) { s.notice = "Added. Parlex now spreads players over this app too."; s.addAppId.clear(); }
            else s.notice = "Could not add it: " + r.error;
            Drop("servers");
        });
    }
    ImGui::EndDisabled();
}

void DrawErrors() {
    ParlexPanelState& p = Panel();
    if (!Ready(p)) { NotConnected("Enter your Title ID and secret to see the errors your players hit."); return; }
    Fetch("errors", "/Server/ListClientErrors");
    const ParlexResult* res = Got("errors");
    if (Failed(res)) return;
    Dim(std::to_string(res->data["Total"].AsInt()) + " different problems, " +
        std::to_string(res->data["Last24h"].AsInt()) + " reports in 24 hours");
    if (ImGui::Button("Send test error")) {
        Json body = Json::Object();
        body.Set("Version", "editor");
        Post("/Server/SendTestError", body, [](const ParlexResult& r) {
            Panel().notice = r.ok ? "Test error sent. It is listed below." : "Could not send it: " + r.error;
            Drop("errors");
        });
    }
    ImGui::SameLine();
    if (ImGui::Button("Refresh")) Drop("errors");
    ImGui::SameLine();
    if (DangerButton("Clear all")) {
        Ask("Clear all error reports?", "This deletes every report for this game.", "Clear", []() {
            Post("/Server/ClearClientErrors", Json::Object(), [](const ParlexResult&) { Drop("errors"); });
        });
    }
    const Json& list = res->data["Errors"];
    if (list.Empty()) {
        Heading("Nothing reported yet");
        Dim("Errors show up here when a build running on a player's device reports one. The editor never does. "
            "Use Send test error to see how a report looks.");
        return;
    }
    for (const Json& e : list.Items()) {
        const std::string id = e["Id"].AsString();
        const std::string message = e["Message"].AsString();
        const std::string stack = e["Stack"].AsString();
        ImGui::PushID(id.c_str());
        ImGui::Separator();
        Pill(e["Count"].AsString() + "x", kBad);
        ImGui::SameLine();
        ImGui::TextWrapped("%s", Cut(message, 140).c_str());
        Dim("version " + e["Version"].AsString() + "   " + e["Platform"].AsString() + "   about " + e["Players"].AsString() +
            " players   last " + Ago(e["Last"].AsString()));
        if (ImGui::SmallButton("Copy")) {
            ImGui::SetClipboardText((message + "\n" + stack).c_str());
            p.notice = "Copied the message and stack trace.";
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("Done")) {
            Json body = Json::Object();
            body.Set("Id", id);
            Post("/Server/ClearClientErrors", body, [](const ParlexResult&) { Drop("errors"); });
        }
        if (!stack.empty() && ImGui::TreeNode("Stack trace")) {
            ImGui::TextUnformatted(stack.c_str());
            ImGui::TreePop();
        }
        ImGui::PopID();
    }
}

void DrawData() {
    ParlexPanelState& p = Panel();
    if (!Ready(p)) { NotConnected("Enter your Title ID and secret to edit your title data."); return; }
    Fetch("tdata", "/Server/GetTitleInternalData");
    const ParlexResult* res = Got("tdata");
    if (Failed(res)) return;
    Dim("Values your game and your scripts read. JSON works. They are stored encrypted.");
    const Json& map = res->data["Data"];
    std::vector<size_t> order;
    for (size_t i = 0; i < map.Keys().size(); ++i) {
        if (!map.Keys()[i].empty() && map.Keys()[i][0] != '_') order.push_back(i);
    }
    std::sort(order.begin(), order.end(), [&map](size_t a, size_t b) { return map.Keys()[a] < map.Keys()[b]; });
    for (size_t index : order) {
        const std::string& key = map.Keys()[index];
        const Json& raw = map.Values()[index];
        const std::string value = raw.IsString() ? raw.AsString() : raw.Dump();
        ImGui::PushID(key.c_str());
        ImGui::Separator();
        ImGui::TextUnformatted(key.c_str());
        if (p.editKey != key) {
            const bool hidden = ContainsNoCase(key, "secret") || ContainsNoCase(key, "token") ||
                                ContainsNoCase(key, "password") || ContainsNoCase(key, "key");
            Dim(hidden ? std::string("hidden (press Edit to see it)") : Cut(value, 120));
            if (ImGui::SmallButton("Edit")) { p.editKey = key; p.editText = Tidy(value); }
            ImGui::SameLine();
            ImGui::PushStyleColor(ImGuiCol_Text, kBad);
            const bool remove = ImGui::SmallButton("Delete");
            ImGui::PopStyleColor();
            if (remove) {
                Ask("Delete " + key + "?", "The game stops seeing this value.", "Delete", [key]() {
                    Json body = Json::Object();
                    body.Set("Key", key);
                    body.Set("Value", Json());
                    Post("/Server/SetTitleInternalData", body, [](const ParlexResult&) { Drop("tdata"); });
                });
            }
        } else {
            InputMultiline("##edit", p.editText, ImVec2(-1.0f, 160.0f));
            if (PrimaryButton("Save")) {
                Json body = Json::Object();
                body.Set("Key", key);
                body.Set("Value", p.editText);
                Post("/Server/SetTitleInternalData", body, [key](const ParlexResult& r) {
                    ParlexPanelState& s = Panel();
                    s.editKey.clear();
                    s.notice = r.ok ? "Saved " + key + "." : "Could not save: " + r.error;
                    Drop("tdata");
                });
            }
            ImGui::SameLine();
            if (ImGui::Button("Cancel")) p.editKey.clear();
            ImGui::SameLine();
            if (ImGui::Button("Tidy JSON")) p.editText = Tidy(p.editText);
        }
        ImGui::PopID();
    }
    if (order.empty()) Dim("No title data yet. Add the first value below.");

    Heading("Add a value");
    ImGui::SetNextItemWidth(-1.0f);
    InputStringHint("##parlex_new_key", "Name, for example: SeasonName", p.newKey);
    InputMultiline("##parlex_new_value", p.newValue, ImVec2(-1.0f, 80.0f));
    const bool okKey = ValidDataKey(p.newKey);
    ImGui::BeginDisabled(!okKey);
    if (PrimaryButton("Add")) {
        const std::string key = p.newKey;
        Json body = Json::Object();
        body.Set("Key", key);
        body.Set("Value", p.newValue);
        Post("/Server/SetTitleInternalData", body, [key](const ParlexResult& r) {
            ParlexPanelState& s = Panel();
            s.notice = r.ok ? "Added " + key + "." : "Could not add it: " + r.error;
            if (r.ok) { s.newKey.clear(); s.newValue.clear(); }
            Drop("tdata");
        });
    }
    ImGui::EndDisabled();
    if (!okKey && !p.newKey.empty()) {
        ImGui::SameLine();
        ImGui::PushStyleColor(ImGuiCol_Text, kWarn);
        ImGui::TextUnformatted("Names use letters, numbers, . - _ and cannot start with _");
        ImGui::PopStyleColor();
    }
}

void DrawShop() {
    ParlexPanelState& p = Panel();
    if (!Ready(p)) { NotConnected("Enter your Title ID and secret to see your catalog."); return; }
    Heading("Sales", "Pausing sales keeps them set up but charges the full price until you resume.");
    auto setSales = [](bool off) {
        Json body = Json::Object();
        body.Set("Off", off);
        Post("/Server/SetSales", body, [off](const ParlexResult& r) {
            Panel().notice = r.ok ? (off ? "All sales are paused. They keep their settings." : "All sales are on again.") : r.error;
        });
    };
    if (ImGui::Button("Pause all sales")) setSales(true);
    ImGui::SameLine();
    if (ImGui::Button("Resume all sales")) setSales(false);

    Fetch("currencies", "/Server/ListCurrencies");
    Fetch("catalog", "/Server/ListCatalog");
    Heading("Currencies");
    const ParlexResult* cur = Got("currencies");
    if (!Failed(cur)) {
        if (cur->data["Currencies"].Empty()) Dim("No currencies yet. Create them in the dashboard.");
        bool first = true;
        for (const Json& c : cur->data["Currencies"].Items()) {
            if (!first) ImGui::SameLine();
            Pill(c["Code"].AsString() + (c["Name"].AsString().empty() ? "" : "  " + c["Name"].AsString()), kTeal);
            first = false;
        }
    }
    Heading("Catalog");
    ImGui::SameLine();
    if (ImGui::SmallButton("Refresh##catalog")) { Drop("catalog"); Drop("currencies"); }
    const ParlexResult* cat = Got("catalog");
    if (Failed(cat)) return;
    const Json& items = cat->data["Items"];
    if (items.Empty()) { Dim("The catalog is empty. Add items in the dashboard or from a script."); return; }
    if (ImGui::BeginTable("##parlex_catalog", 4, ImGuiTableFlags_RowBg | ImGuiTableFlags_Borders | ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("Item");
        ImGui::TableSetupColumn("Id");
        ImGui::TableSetupColumn("Category");
        ImGui::TableSetupColumn("Price");
        ImGui::TableHeadersRow();
        for (const Json& it : items.Items()) {
            ImGui::TableNextColumn(); ImGui::TextUnformatted(it["Name"].AsString().c_str());
            ImGui::TableNextColumn(); Dim(it["Id"].AsString());
            ImGui::TableNextColumn(); ImGui::TextUnformatted(it["Category"].AsString().c_str());
            ImGui::TableNextColumn();
            std::string prices;
            const Json& pm = it["Prices"];
            for (size_t i = 0; i < pm.Keys().size(); ++i) {
                if (!prices.empty()) prices += ", ";
                prices += pm.Values()[i].AsString() + " " + pm.Keys()[i];
            }
            ImGui::TextUnformatted(prices.empty() ? "-" : prices.c_str());
        }
        ImGui::EndTable();
    }
}

std::string TitleIdFromScene(const std::vector<SceneObject>& objects) {
    for (const SceneObject& obj : objects) {
        for (const ScriptComponent& sc : obj.scripts) {
            if (sc.path.find("ParlexManager") == std::string::npos) continue;
            for (const ScriptSetting& s : sc.settings) {
                if (s.key == "titleId" && !Trim(s.value).empty()) return Trim(s.value);
            }
        }
    }
    return {};
}

void Connect() {
    ParlexPanelState& p = Panel();
    p.titleId = Trim(p.titleId);
    p.host = Trim(p.host);
    if (p.titleId.empty() || Trim(p.secret).empty()) { p.status = "Enter your Title ID and the Title secret."; p.statusKind = 2; return; }
    if (p.host.rfind("https://", 0) != 0) { p.status = "The Parlex address must start with https://"; p.statusKind = 2; return; }
    p.status = "Connecting...";
    p.statusKind = 0;
    Post("/Server/GetOverview", Json::Object(), [](const ParlexResult& r) {
        ParlexPanelState& s = Panel();
        if (!r.ok) {
            s.status = r.errorName == "NotAuthorized"
                ? "That Title ID and secret do not match. Check them in the dashboard under Settings."
                : "Could not connect: " + r.error;
            s.statusKind = 2;
            s.connected = false;
            return;
        }
        SaveSettings(s);
        s.results.clear();
        s.analyticsLoaded = -1.0;
        s.connected = true;
        s.status = "Connected. This game has " + std::to_string(r.data["Players"].AsInt()) +
                   " players. The Title ID is saved in ProjectSettings/Parlex.ini; the secret stays on this computer.";
        s.statusKind = 1;
    });
}

void DrawConnect(const std::vector<SceneObject>& sceneObjects) {
    ParlexPanelState& p = Panel();
    Heading("Connect your game");
    if (p.showHost) {
        ImGui::SetNextItemWidth(-1.0f);
        InputStringHint("##parlex_host", "https://...", p.host);
    }
    ImGui::TextUnformatted("Title ID");
    ImGui::SetNextItemWidth(-1.0f);
    InputStringHint("##parlex_title", "Six letters and numbers, from the dashboard", p.titleId);
    const std::string sceneTitle = TitleIdFromScene(sceneObjects);
    if (!sceneTitle.empty() && sceneTitle != Trim(p.titleId)) {
        if (ImGui::SmallButton(("Use " + sceneTitle + " from the scene's ParlexManager").c_str())) p.titleId = sceneTitle;
    }
    ImGui::TextUnformatted("Title secret");
    ImGui::SetNextItemWidth(-1.0f);
    InputStringHint("##parlex_secret", "Paste a key from the game's Settings page", p.secret, ImGuiInputTextFlags_Password);
    if (PrimaryButton("Save and connect")) Connect();
    ImGui::SameLine();
    if (ImGui::Button("Open the dashboard")) OpenUrl(DashboardUrl());
    ImGui::SameLine();
    if (ImGui::SmallButton(p.showHost ? "Hide address" : "Change address")) p.showHost = !p.showHost;
    Dim("You find both on the Settings page of the dashboard. The secret stays on this computer only. "
        "It is never saved in your project or your builds.");
    if (!p.status.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, p.statusKind == 1 ? kGood : p.statusKind == 2 ? kBad : kDim);
        ImGui::TextWrapped("%s", p.status.c_str());
        ImGui::PopStyleColor();
    }

    Heading("Moving from PlayFab");
    Dim("Parlex does not need PlayFab. To bring your players over with their IDs, saves, stats and bans, use the import page in the dashboard.");
    if (ImGui::Button("Open the import page")) OpenUrl(DashboardUrl("/data"));
}

void DrawNews() {
    ParlexPanelState& p = Panel();
    if (!Ready(p)) { NotConnected("Connect first to read the Parlex news."); return; }
    Fetch("news", "/Server/GetParlexUpdates");
    const ParlexResult* res = Got("news");
    if (!res) { Dim("Loading..."); return; }
    if (!res->ok) {
        Dim("Could not load the list: " + res->error);
        if (ImGui::Button("Try again")) Drop("news");
        return;
    }
    for (const Json& u : res->data["Updates"].Items()) {
        ImGui::Separator();
        ImGui::TextUnformatted(u["title"].AsString().c_str());
        ImGui::SameLine();
        Dim(u["date"].AsString());
        ImGui::TextWrapped("%s", u["text"].AsString().c_str());
    }
}

void DrawConfirmModal() {
    ParlexPanelState& p = Panel();
    if (p.confirmOpenRequested) {
        ImGui::OpenPopup("Parlex##confirm");
        p.confirmOpenRequested = false;
    }
    ImGui::SetNextWindowSize(ImVec2(380.0f, 0.0f), ImGuiCond_Appearing);
    if (ImGui::BeginPopupModal("Parlex##confirm", nullptr, ImGuiWindowFlags_NoResize)) {
        ImGui::TextUnformatted(p.confirm.title.c_str());
        Dim(p.confirm.text);
        ImGui::Spacing();
        if (DangerButton(p.confirm.okLabel.c_str())) {
            std::function<void()> action = std::move(p.confirm.action);
            p.confirm = PendingConfirm{};
            ImGui::CloseCurrentPopup();
            if (action) action();
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel")) {
            p.confirm = PendingConfirm{};
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
}

} // namespace

void Engine::renderParlexWindow() {
    if (!showParlexWindow) return;
    ParlexPanelState& p = Panel();
    const fs::path projectRoot = projectManager.currentProject.isLoaded ? projectManager.currentProject.projectPath : fs::path();
    if (!p.settingsLoaded || projectRoot != p.loadedProject) LoadSettings(p, projectRoot);

    ImGui::SetNextWindowSize(ImVec2(620.0f, 720.0f), ImGuiCond_FirstUseEver);
    const bool wasOpen = showParlexWindow;
    if (!ImGui::Begin("Parlex", &showParlexWindow)) {
        ImGui::End();
        if (wasOpen != showParlexWindow && projectManager.currentProject.isLoaded) saveEditorUserSettings();
        return;
    }

    // Header: name and connection state.
    ImGui::TextUnformatted("Parlex");
    ImGui::SameLine();
    Dim("by CSVRStudios");
    ImGui::SameLine(std::max(ImGui::GetCursorPosX() + 8.0f, ImGui::GetWindowContentRegionMax().x - 170.0f));
    Dot(p.connected ? kGood : kDim, 4.0f);
    ImGui::TextUnformatted(p.connected ? Trim(p.titleId).c_str() : (Ready(p) ? "Not checked yet" : "Not connected"));

    if (!p.notice.empty()) {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(kTeal.x, kTeal.y, kTeal.z, 0.12f));
        if (ImGui::BeginChild("##parlex_notice", ImVec2(-1.0f, ImGui::GetFrameHeightWithSpacing() + 6.0f), ImGuiChildFlags_None)) {
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(p.notice.c_str());
            ImGui::SameLine(std::max(ImGui::GetCursorPosX() + 8.0f, ImGui::GetWindowContentRegionMax().x - 40.0f));
            if (ImGui::Button("OK##notice")) p.notice.clear();
        }
        ImGui::EndChild();
        ImGui::PopStyleColor();
    }

    static const char* kTabNames[ParlexPanelState::TabCount] = {"Overview", "Players", "Servers", "Errors", "Data", "Shop", "Connect", "News"};
    if (ImGui::BeginTabBar("##parlex_tabs", ImGuiTabBarFlags_FittingPolicyScroll)) {
        for (int i = 0; i < ParlexPanelState::TabCount; ++i) {
            ImGuiTabItemFlags flags = p.requestTab == i ? ImGuiTabItemFlags_SetSelected : 0;
            if (ImGui::BeginTabItem(kTabNames[i], nullptr, flags)) {
                p.tab = i;
                ImGui::EndTabItem();
            }
        }
        p.requestTab = -1;
        ImGui::EndTabBar();
    }

    if (ImGui::BeginChild("##parlex_body", ImVec2(0.0f, 0.0f), ImGuiChildFlags_None)) {
        switch (p.tab) {
            case ParlexPanelState::Overview: DrawOverview(); break;
            case ParlexPanelState::Players: DrawPlayers(); break;
            case ParlexPanelState::Servers: DrawServers(); break;
            case ParlexPanelState::Errors: DrawErrors(); break;
            case ParlexPanelState::Data: DrawData(); break;
            case ParlexPanelState::Shop: DrawShop(); break;
            case ParlexPanelState::Connect: DrawConnect(sceneObjects); break;
            default: DrawNews(); break;
        }
    }
    ImGui::EndChild();
    DrawConfirmModal();
    ImGui::End();
    if (wasOpen != showParlexWindow && projectManager.currentProject.isLoaded) saveEditorUserSettings();
}

#endif // !MODULARITY_RUNTIME_ONLY
