// ModuNet panel (Window > ModuNet): live collaboration on a project with other editors.
//
// Sign in with a Forgejo access token, host the open project (keyed by its Forgejo
// repository) or join someone else's session, and see every collaborator in the scene
// view: their camera as the NetworkPlayer model, a name tag in their colour, and a
// thought bubble with the toolbar icon of whatever they are doing.
//
// The protocol and server live in src/ModuNet/; this file is the editor glue only.

#include "Engine.h"

#if !MODULARITY_RUNTIME_ONLY

#include "ModuNet/ImGuiItemHooks.h"
#include "Network/HttpClient.h"
#include "Panels/GizmoToolbar.h"
#include "imgui_internal.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <ctime>
#include <fstream>
#include <map>
#include <unordered_map>
#include <unordered_set>

#if defined(_WIN32)
#include <shellapi.h>
#else
#include <spawn.h>
#include <sys/stat.h>
extern char** environ;
#endif

namespace {

constexpr const char* kAvatarModelPath = "Resources/ModuNet-Root/NetworkPlayer/Camera thingy Front-Facing.fbx";
constexpr float kAvatarSize = 0.6f;         // largest dimension of the avatar, in world units
constexpr float kTagHeightAboveCamera = 0.45f;
constexpr const char* kPlayIconPath = "Resources/Engine-Root/Editor/New Toolbar Play Type Buttons/Play Button ON.png";
// The NetworkPlayer FBX is authored facing 90 degrees off the editor camera's forward;
// this turns it back before the view rotation is applied (checked in-editor).
constexpr float kAvatarYawCorrectionDegrees = 90.0f;

struct ModuNetPanelState {
    bool settingsLoaded = false;
    std::string serverUrl = ModuNet::kDefaultServerUrl;
    std::string token;
    bool rememberToken = true;

    fs::path repoDetectedFor;  // project the repo field was filled from
    std::string repo;

    char chatInput[512] = {0};
    bool chatInputActive = false;
    bool scrollChatToEnd = false;
    uint32_t seenChatRevision = 0;

    bool showAvatars = true;
    bool showTags = true;

    bool avatarLoadTried = false;
    std::vector<int> avatarMeshes;
    glm::vec3 avatarCenter = glm::vec3(0.0f);
    float avatarScale = 1.0f;

    std::string infoRequestedFor;  // server URL the /info request went to
    std::string forgejoPublicUrl;

    double lastUpdateTime = -1.0;
    bool callbacksInstalled = false;

    // Project setting (ProjectSettings/ModuNet.ini): publish to Forgejo when a hosted session ends.
    fs::path projectSettingsFor;
    bool publishOnEnd = false;
    // Publish in progress: 1 = save done, waiting to refresh; 2 = waiting for the refresh.
    int publishStage = 0;
    double publishAt = 0.0;
    std::string publishMessage;

    // Other people's mouse pointers: which editor window, where in it (0..1), and whether
    // they are dragging a control there.
    struct RemoteCursor {
        std::string window;
        float x = 0.0f, y = 0.0f;
        bool adjusting = false;
        ImGuiID widget = 0;      // the control they are holding right now
        std::string widgetLabel;
        double time = -100.0;
    };

    // A control a collaborator changed, outlined in their colour where it shows in this
    // editor. It waits to be seen; once seen it fades after kWidgetNoteSeconds, or as soon as
    // the pointer, having hovered it, moves away.
    struct WidgetNote {
        ModuNet::ClientId from = ModuNet::kInvalidClientId;
        uint8_t color = 0;
        std::string who;
        std::string window;
        ImGuiID id = 0;
        std::string label;
        double createdAt = 0.0;
        bool seen = false;
        double seenAt = 0.0;
        bool hovered = false;
        double leftAt = 0.0;
    };
    std::vector<WidgetNote> widgetNotes;

    // Filled by the ImGui item hook during the frame: where watched controls were laid out.
    struct WidgetRect {
        ImRect bb;
        ImRect clip;
        ImGuiViewport* viewport = nullptr;
        int frame = -1;
    };
    std::unordered_map<ImGuiID, WidgetRect> widgetRects;
    std::unordered_set<ImGuiID> watchedWidgets;
    bool hooksInstalled = false;

    // Our own control in use, for kWidgetEdit when it is released after an edit.
    ImGuiID activeWidget = 0;
    bool activeWidgetEdited = false;
    std::string activeWidgetWindow;
    std::string activeWidgetLabel;
    ImGuiID hoveredWidget = 0;
    std::string hoveredWidgetLabel;
    std::unordered_map<ModuNet::ClientId, RemoteCursor> cursors;
    std::string sentCursorWindow;
    float sentCursorX = -1.0f, sentCursorY = -1.0f;
    bool sentCursorAdjusting = false;
    ImGuiID sentWidget = 0;
    std::string sentWidgetLabel;
    double sentCursorAt = 0.0;

    std::string lockNotice;
    double lockNoticeUntil = 0.0;
};

ModuNetPanelState& Panel() {
    static ModuNetPanelState state;
    return state;
}

constexpr double kWidgetNoteSeconds = 10.0;

// "Turbidity##sky" -> "Turbidity"; "##hidden" -> "".
std::string VisibleLabel(const char* label) {
    std::string s = label ? label : "";
    const size_t hashes = s.find("##");
    if (hashes != std::string::npos) s.resize(hashes);
    while (!s.empty() && (s.back() == ' ' || s.back() == ':')) s.pop_back();
    return s;
}

void OnItemAdd(ImGuiContext* ctx, ImGuiID id, const ImRect& bb) {
    ModuNetPanelState& p = Panel();
    if (!p.watchedWidgets.count(id) || !ctx->CurrentWindow) return;
    ModuNetPanelState::WidgetRect& r = p.widgetRects[id];
    r.bb = bb;
    r.clip = ctx->CurrentWindow->ClipRect;
    r.viewport = ctx->CurrentWindow->Viewport;
    r.frame = ctx->FrameCount;
}

void OnItemInfo(ImGuiContext* ctx, ImGuiID id, const char* label) {
    ModuNetPanelState& p = Panel();
    if (id == ctx->ActiveId && p.activeWidget == id) p.activeWidgetLabel = VisibleLabel(label);
    if (id == p.hoveredWidget) p.hoveredWidgetLabel = VisibleLabel(label);
}

// --- Settings: ~/.config/Modularity/modunet.ini (0600; holds the Forgejo token) ------------

fs::path SettingsFile() {
#if defined(_WIN32)
    if (const char* appData = std::getenv("APPDATA")) {
        if (*appData) return fs::path(appData) / "Modularity" / "modunet.ini";
    }
    return {};
#else
    if (const char* xdg = std::getenv("XDG_CONFIG_HOME")) {
        if (*xdg) return fs::path(xdg) / "Modularity" / "modunet.ini";
    }
    if (const char* home = std::getenv("HOME")) {
        if (*home) return fs::path(home) / ".config" / "Modularity" / "modunet.ini";
    }
    return {};
#endif
}

void LoadSettings(ModuNetPanelState& p) {
    p.settingsLoaded = true;
    const fs::path path = SettingsFile();
    if (path.empty()) return;
    std::ifstream in(path);
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const size_t eq = line.find('=');
        if (eq == std::string::npos || line[0] == '#') continue;
        const std::string key = line.substr(0, eq);
        const std::string value = line.substr(eq + 1);
        if (key == "server" && !value.empty()) p.serverUrl = value;
        else if (key == "token") p.token = value;
        else if (key == "rememberToken") p.rememberToken = value != "0";
        else if (key == "showAvatars") p.showAvatars = value != "0";
        else if (key == "showTags") p.showTags = value != "0";
    }
}

void SaveSettings(const ModuNetPanelState& p) {
    const fs::path path = SettingsFile();
    if (path.empty()) return;
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    std::ofstream out(path, std::ios::trunc);
    if (!out) return;
    out << "server=" << p.serverUrl << '\n';
    out << "token=" << (p.rememberToken ? p.token : std::string()) << '\n';
    out << "rememberToken=" << (p.rememberToken ? 1 : 0) << '\n';
    out << "showAvatars=" << (p.showAvatars ? 1 : 0) << '\n';
    out << "showTags=" << (p.showTags ? 1 : 0) << '\n';
    out.close();
#if !defined(_WIN32)
    chmod(path.c_str(), S_IRUSR | S_IWUSR);
#endif
}

void LoadProjectSettings(ModuNetPanelState& p, const fs::path& projectRoot) {
    p.projectSettingsFor = projectRoot;
    p.publishOnEnd = false;
    if (projectRoot.empty()) return;
    std::ifstream in(projectRoot / "ProjectSettings" / "ModuNet.ini");
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind("publishOnEnd=", 0) == 0) p.publishOnEnd = line.substr(13) == "1";
    }
}

void SaveProjectSettings(const ModuNetPanelState& p) {
    if (p.projectSettingsFor.empty()) return;
    std::error_code ec;
    fs::create_directories(p.projectSettingsFor / "ProjectSettings", ec);
    std::ofstream out(p.projectSettingsFor / "ProjectSettings" / "ModuNet.ini", std::ios::trunc);
    out << "publishOnEnd=" << (p.publishOnEnd ? 1 : 0) << '\n';
}

void OpenInBrowser(const std::string& url) {
#if defined(_WIN32)
    ShellExecuteA(nullptr, "open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
#else
    std::string copy = url;
    char executable[] = "xdg-open";
    char* args[] = {executable, &copy[0], nullptr};
    pid_t pid = 0;
    posix_spawnp(&pid, executable, nullptr, nullptr, args, environ);
#endif
}

// The server's /info answer says where its Forgejo lives, so the panel can link straight
// to the token page. wss://host -> https://host/info.
void RequestServerInfo(ModuNetPanelState& p) {
    if (p.infoRequestedFor == p.serverUrl) return;
    p.infoRequestedFor = p.serverUrl;
    // Known up front for the default server, so the token link works even while it is down.
    p.forgejoPublicUrl = p.serverUrl == ModuNet::kDefaultServerUrl ? ModuNet::kDefaultForgejoUrl : std::string();
    std::string url = p.serverUrl;
    if (url.compare(0, 6, "wss://") == 0) url = "https://" + url.substr(6);
    else if (url.compare(0, 5, "ws://") == 0) url = "http://" + url.substr(5);
    else return;
    while (!url.empty() && url.back() == '/') url.pop_back();
    Net::Http::Request request;
    request.url = url + "/info";
    request.timeoutSeconds = 10;
    const std::string forUrl = p.serverUrl;
    Net::Http::Send(request, [forUrl](const Net::Http::Response& response) {
        ModuNetPanelState& state = Panel();
        if (response.status != 200 || state.infoRequestedFor != forUrl) return;
        // Our own tiny JSON; a key search is enough.
        const std::string key = "\"forgejo\":\"";
        const size_t at = response.body.find(key);
        if (at == std::string::npos) return;
        const size_t end = response.body.find('"', at + key.size());
        if (end == std::string::npos) return;
        std::string value = response.body.substr(at + key.size(), end - at - key.size());
        while (!value.empty() && value.back() == '/') value.pop_back();
        if (value.compare(0, 8, "https://") == 0 || value.compare(0, 7, "http://") == 0) state.forgejoPublicUrl = value;
    });
}

ImU32 MemberColor(uint8_t index, float alpha = 1.0f, float scale = 1.0f) {
    float c[3];
    ModuNet::PaletteColor(index, c);
    return ImGui::ColorConvertFloat4ToU32(
        ImVec4(std::min(1.0f, c[0] * scale), std::min(1.0f, c[1] * scale), std::min(1.0f, c[2] * scale), alpha));
}

const char* ActionLabel(ModuNet::Action action) {
    switch (action) {
        case ModuNet::Action::Translate: return "Moving";
        case ModuNet::Action::Rotate: return "Rotating";
        case ModuNet::Action::Scale: return "Scaling";
        case ModuNet::Action::Bounds: return "Resizing";
        case ModuNet::Action::Universal: return "Transforming";
        case ModuNet::Action::MeshEdit: return "Editing a mesh";
        case ModuNet::Action::Freeform: return "Freeform editing";
        case ModuNet::Action::Assemblage: return "Building an assemblage";
        case ModuNet::Action::Chatting: return "Typing...";
        case ModuNet::Action::Scripting: return "Scripting";
        case ModuNet::Action::Playing: return "Playing (changes not shared)";
        default: return "Idle";
    }
}

bool ToolbarIconFor(ModuNet::Action action, GizmoToolbar::Icon& out) {
    switch (action) {
        case ModuNet::Action::Translate: out = GizmoToolbar::Icon::Translate; return true;
        case ModuNet::Action::Rotate: out = GizmoToolbar::Icon::Rotate; return true;
        case ModuNet::Action::Scale: out = GizmoToolbar::Icon::Scale; return true;
        case ModuNet::Action::Bounds: out = GizmoToolbar::Icon::Bounds; return true;
        case ModuNet::Action::Universal: out = GizmoToolbar::Icon::Universal; return true;
        case ModuNet::Action::MeshEdit: out = GizmoToolbar::Icon::Mesh; return true;
        case ModuNet::Action::Freeform: out = GizmoToolbar::Icon::FreeformMode; return true;
        case ModuNet::Action::Assemblage: out = GizmoToolbar::Icon::AssemblageMode; return true;
        default: return false;
    }
}

// A filled circle the height of a text line. Drawn rather than typed: editor fonts
// do not all carry U+25CF, and a missing glyph renders as "?".
void StatusDot(ImU32 color) {
    const float h = ImGui::GetTextLineHeight();
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(pos.x + h * 0.5f, pos.y + h * 0.5f), h * 0.3f, color);
    ImGui::Dummy(ImVec2(h, h));
}

std::string FormatClock(uint64_t unixSeconds) {
    char buf[16];
    const std::time_t t = static_cast<std::time_t>(unixSeconds);
    std::tm local{};
#if defined(_WIN32)
    localtime_s(&local, &t);
#else
    localtime_r(&t, &local);
#endif
    std::strftime(buf, sizeof(buf), "%H:%M", &local);
    return buf;
}

}  // namespace

// --- Per-frame ----------------------------------------------------------------------------

void Engine::updateModuNet() {
    ModuNetPanelState& p = Panel();
    if (!p.settingsLoaded) LoadSettings(p);
    if (!p.callbacksInstalled) {
        p.callbacksInstalled = true;
        moduNet.onSessionEnded = [this](const std::string& reason) {
            addConsoleMessage("ModuNet: " + reason, ConsoleMessageType::Info);
            resetModuNetSceneSync();
            resetModuNetFileSync();
        };
        moduNet.onConnectionLost = [this](const std::string& reason) {
            addConsoleMessage("ModuNet: connection lost (" + reason + ") - reconnecting", ConsoleMessageType::Warning);
        };
        moduNet.onRelay = [this](ModuNet::ClientId from, uint8_t channel, const std::vector<uint8_t>& payload) {
            if (channel == ModuNet::RelayChannel::kSceneOps) handleModuNetSceneOps(from, payload);
            else if (channel == ModuNet::RelayChannel::kFiles) handleModuNetFileOps(from, payload);
            else if (channel == ModuNet::RelayChannel::kCursor) {
                Net::Reader r(payload);
                ModuNetPanelState::RemoteCursor c;
                c.window = r.readString();
                c.x = r.readFloat();
                c.y = r.readFloat();
                c.adjusting = r.readUInt8() != 0;
                c.widget = r.readUInt32();
                c.widgetLabel = r.readString();
                if (r.failed() || c.window.size() > 512) return;
                c.time = glfwGetTime();
                Panel().cursors[from] = std::move(c);
            } else if (channel == ModuNet::RelayChannel::kWidgetEdit) {
                Net::Reader r(payload);
                ModuNetPanelState::WidgetNote n;
                n.window = r.readString();
                n.id = r.readUInt32();
                n.label = r.readString();
                const ModuNet::Client::RemoteMember* m = moduNet.findMember(from);
                if (r.failed() || !m || n.id == 0) return;
                n.from = from;
                n.color = m->info.color;
                n.who = m->info.username;
                n.createdAt = glfwGetTime();
                ModuNetPanelState& p = Panel();
                // The latest change to a control replaces an older note on it.
                p.widgetNotes.erase(std::remove_if(p.widgetNotes.begin(), p.widgetNotes.end(),
                                                   [&](const ModuNetPanelState::WidgetNote& o) { return o.id == n.id; }),
                                    p.widgetNotes.end());
                p.widgetNotes.push_back(std::move(n));
                if (p.widgetNotes.size() > 64) p.widgetNotes.erase(p.widgetNotes.begin());
            }
        };
    }

    const double now = glfwGetTime();
    const float dt = p.lastUpdateTime < 0.0 ? 0.0f : static_cast<float>(now - p.lastUpdateTime);
    p.lastUpdateTime = now;
    moduNet.update(now, dt);
    if (!showModuNetWindow) p.chatInputActive = false;
    // Files before scenes: a joiner's file request has to reach the host ahead of its scene
    // request, so the scene arrives after the files it refers to.
    updateModuNetFileSync();
    updateModuNetSceneSync();
    updatePublishAfterSession();
    if (!moduNet.inSession()) {
        if (GImGui) GImGui->TestEngineHookItems = false;  // item hooks only while collaborating
        return;
    }

    ModuNet::Presence presence;
    presence.position[0] = camera.position.x;
    presence.position[1] = camera.position.y;
    presence.position[2] = camera.position.z;
    presence.yaw = camera.yaw;
    presence.pitch = camera.pitch;
    // Busy = actively changing something: dragging a gizmo or a control (not typing in chat).
    presence.busy = ImGuizmo::IsUsing() || (ImGui::IsAnyItemActive() && !p.chatInputActive);

    // The control in use: report it once released if it changed something.
    if (GImGui) {
        ImGuiContext& g = *GImGui;
        if (!p.hooksInstalled) {
            ImGuiItemHooks::Install(&OnItemAdd, &OnItemInfo);
            p.hooksInstalled = true;
        }
        g.TestEngineHookItems = true;
        const ImGuiWindow* activeRoot = g.ActiveIdWindow ? g.ActiveIdWindow->RootWindow : nullptr;
        if (g.ActiveId != 0 && !p.chatInputActive) {
            if (p.activeWidget != g.ActiveId) {
                p.activeWidget = g.ActiveId;
                p.activeWidgetEdited = false;
                p.activeWidgetWindow = activeRoot && activeRoot->Name ? activeRoot->Name : "";
                p.activeWidgetLabel.clear();
            }
            if (g.ActiveIdHasBeenEditedBefore || g.ActiveIdHasBeenEditedThisFrame) p.activeWidgetEdited = true;
        } else if (p.activeWidget != 0) {
            if (p.activeWidgetEdited && !p.activeWidgetWindow.empty() && p.activeWidgetWindow != "ModuNet") {
                Net::Writer w;
                w.writeString(p.activeWidgetWindow);
                w.writeUInt32(p.activeWidget);
                w.writeString(p.activeWidgetLabel);
                moduNet.sendRelay(ModuNet::RelayTarget::Others, 0, ModuNet::RelayChannel::kWidgetEdit, w.data());
            }
            p.activeWidget = 0;
            p.activeWidgetEdited = false;
        }
    }

    // Mouse pointer, relative to the editor window under it, ~20 times a second while it moves.
    {
        const ImGuiWindow* hovered = GImGui ? GImGui->HoveredWindow : nullptr;
        const ImGuiWindow* root = hovered ? hovered->RootWindow : nullptr;
        std::string windowName;
        float nx = -1.0f, ny = -1.0f;
        if (root && root->Name && root->Size.x > 1.0f && root->Size.y > 1.0f) {
            const ImVec2 mouse = ImGui::GetIO().MousePos;
            windowName = root->Name;
            nx = (mouse.x - root->Pos.x) / root->Size.x;
            ny = (mouse.y - root->Pos.y) / root->Size.y;
        }
        const bool adjusting = presence.busy;
        // Where they are in the UI: the control under the pointer (last frame's, as this runs
        // before this frame's windows), outside our own ModuNet panel.
        const ImGuiID hoveredNow =
            (GImGui && !p.chatInputActive && windowName != "ModuNet") ? GImGui->HoveredIdPreviousFrame : 0;
        if (hoveredNow != p.hoveredWidget) {
            p.hoveredWidget = hoveredNow;
            p.hoveredWidgetLabel.clear();
        }
        const ImGuiID shownWidget = adjusting && p.activeWidget ? p.activeWidget : p.hoveredWidget;
        const std::string& shownLabel = adjusting && p.activeWidget ? p.activeWidgetLabel : p.hoveredWidgetLabel;
        const bool changed = windowName != p.sentCursorWindow || std::fabs(nx - p.sentCursorX) > 0.002f ||
                             shownWidget != p.sentWidget || (shownLabel != p.sentWidgetLabel) ||
                             std::fabs(ny - p.sentCursorY) > 0.002f || adjusting != p.sentCursorAdjusting;
        if (changed && now - p.sentCursorAt >= 0.05) {
            Net::Writer w;
            w.writeString(windowName);
            w.writeFloat(nx);
            w.writeFloat(ny);
            w.writeUInt8(adjusting ? 1 : 0);
            w.writeUInt32(shownWidget);
            w.writeString(shownLabel);
            moduNet.sendRelay(ModuNet::RelayTarget::Others, 0, ModuNet::RelayChannel::kCursor, w.data());
            p.sentCursorWindow = windowName;
            p.sentCursorX = nx;
            p.sentCursorY = ny;
            p.sentCursorAdjusting = adjusting;
            p.sentCursorAt = now;
            p.sentWidget = shownWidget;
            p.sentWidgetLabel = shownLabel;
        }
    }

    // NavWindow is last frame's focused window, which is exactly "what are they in right now".
    const ImGuiWindow* focused = GImGui ? GImGui->NavWindow : nullptr;
    const bool scripting = focused && focused->Name && std::strstr(focused->Name, "Script") != nullptr;

    if (isPlaying) {
        presence.action = ModuNet::Action::Playing;
    } else if (p.chatInputActive) {
        presence.action = ModuNet::Action::Chatting;
    } else if (scripting) {
        presence.action = ModuNet::Action::Scripting;
    } else if (meshEditMode) {
        presence.action = ModuNet::Action::MeshEdit;
    } else if (isProject2DPipeline() && world2DEditMode == World2DEditMode::Assemblage) {
        presence.action = ModuNet::Action::Assemblage;
    } else {
        switch (mCurrentGizmoOperation) {
            case ImGuizmo::ROTATE: presence.action = ModuNet::Action::Rotate; break;
            case ImGuizmo::SCALE: presence.action = ModuNet::Action::Scale; break;
            case ImGuizmo::BOUNDS: presence.action = ModuNet::Action::Bounds; break;
            case ImGuizmo::UNIVERSAL: presence.action = ModuNet::Action::Universal; break;
            default: presence.action = ModuNet::Action::Translate; break;
        }
    }
    presence.selection.assign(selectedObjectIds.begin(), selectedObjectIds.end());
    moduNet.sendPresence(presence, now);
}

void Engine::prepareModuNetAvatars() {
    renderer.presenceAvatars.clear();
    renderer.presenceSelectionCount = 0;
    ModuNetPanelState& p = Panel();
    if (!moduNet.inSession() || moduNet.members().empty()) return;

    // Each collaborator's selection, outlined in their colour. The entries keep their
    // id buffers between frames (presenceSelectionCount says how many are live).
    for (const ModuNet::Client::RemoteMember& m : moduNet.members()) {
        if (!m.hasPresence || m.presence.selection.empty()) continue;
        if (renderer.presenceSelections.size() <= renderer.presenceSelectionCount) {
            renderer.presenceSelections.emplace_back();
        }
        Renderer::PresenceSelectionDraw& sel = renderer.presenceSelections[renderer.presenceSelectionCount++];
        sel.ids.assign(m.presence.selection.begin(), m.presence.selection.end());
        float c[3];
        ModuNet::PaletteColor(m.info.color, c);
        sel.color = glm::vec3(c[0], c[1], c[2]);
    }

    if (!p.showAvatars) return;

    if (!p.avatarLoadTried) {
        p.avatarLoadTried = true;
        const ModelLoadResult result = getModelLoader().loadModel(kAvatarModelPath);
        if (result.success) {
            p.avatarMeshes = result.meshIndices.empty() && result.meshIndex >= 0 ? std::vector<int>{result.meshIndex}
                                                                                 : result.meshIndices;
            glm::vec3 lo(FLT_MAX), hi(-FLT_MAX);
            for (int index : p.avatarMeshes) {
                if (const auto* info = getModelLoader().getMeshInfo(index)) {
                    lo = glm::min(lo, info->boundsMin);
                    hi = glm::max(hi, info->boundsMax);
                }
            }
            if (lo.x <= hi.x) {
                const glm::vec3 extent = hi - lo;
                const float largest = std::max({extent.x, extent.y, extent.z});
                p.avatarCenter = (lo + hi) * 0.5f;
                p.avatarScale = largest > 1e-5f ? kAvatarSize / largest : 1.0f;
            }
        } else {
            addConsoleMessage("ModuNet: could not load the collaborator avatar (" + result.errorMessage + ")",
                              ConsoleMessageType::Warning);
        }
    }
    if (p.avatarMeshes.empty()) return;

    for (const ModuNet::Client::RemoteMember& m : moduNet.members()) {
        if (!m.hasPresence) continue;
        Renderer::PresenceAvatarDraw draw;
        // Model faces -Z like the editor camera at yaw -90; turn it to the member's view.
        glm::mat4 model(1.0f);
        model = glm::translate(model, glm::vec3(m.drawPosition[0], m.drawPosition[1], m.drawPosition[2]));
        model = glm::rotate(model, glm::radians(-m.drawYaw - 90.0f), glm::vec3(0.0f, 1.0f, 0.0f));
        model = glm::rotate(model, glm::radians(m.drawPitch), glm::vec3(1.0f, 0.0f, 0.0f));
        model = glm::rotate(model, glm::radians(kAvatarYawCorrectionDegrees), glm::vec3(0.0f, 1.0f, 0.0f));
        model = glm::scale(model, glm::vec3(p.avatarScale));
        model = glm::translate(model, -p.avatarCenter);
        draw.model = model;
        float c[3];
        ModuNet::PaletteColor(m.info.color, c);
        draw.color = glm::vec3(c[0], c[1], c[2]);
        draw.meshIndices = &p.avatarMeshes;
        renderer.presenceAvatars.push_back(draw);
    }
}

void Engine::drawModuNetViewportOverlay(ImDrawList* drawList, const ImVec2& imageMin, const ImVec2& imageMax,
                                        const glm::mat4& view, const glm::mat4& proj) {
    ModuNetPanelState& p = Panel();
    if (!drawList || !moduNet.inSession() || (!p.showTags && !p.showAvatars) || moduNet.members().empty()) return;
    const float width = imageMax.x - imageMin.x;
    const float height = imageMax.y - imageMin.y;
    if (width <= 1.0f || height <= 1.0f) return;

    const float time = static_cast<float>(ImGui::GetTime());
    const float scale = uiDpiScale > 0.0f ? uiDpiScale : 1.0f;
    drawList->PushClipRect(imageMin, imageMax, true);

    auto project = [&](const glm::vec3& p3, ImVec2& out) {
        const glm::vec4 clip = proj * view * glm::vec4(p3, 1.0f);
        if (clip.w <= 0.05f) return false;
        const glm::vec3 ndc = glm::vec3(clip) / clip.w;
        out = ImVec2(imageMin.x + (ndc.x * 0.5f + 0.5f) * width, imageMin.y + (1.0f - (ndc.y * 0.5f + 0.5f)) * height);
        return true;
    };

    // Tethers first, so name tags sit on top: a rope from each collaborator's camera to
    // every object they hold selected, sagging under its own weight (LittleBigPlanet's
    // grab line). Built as a 3D curve and projected, so it reads correctly in depth.
    if (p.showAvatars) {
        std::unordered_map<int, const SceneObject*> byId;
        for (const ModuNet::Client::RemoteMember& m : moduNet.members()) {
            if (!m.hasPresence || m.presence.selection.empty()) continue;
            if (byId.empty()) {
                byId.reserve(sceneObjects.size());
                for (const SceneObject& obj : sceneObjects) byId[obj.id] = &obj;
            }
            const glm::vec3 hand(m.drawPosition[0], m.drawPosition[1] - 0.12f, m.drawPosition[2]);
            const ImU32 rope = MemberColor(m.info.color, 0.85f);
            const ImU32 ropeShadow = IM_COL32(0, 0, 0, 90);
            int drawn = 0;
            for (int id : m.presence.selection) {
                if (drawn >= 8) break;  // a box-select of hundreds would just be noise
                auto it = byId.find(id);
                if (it == byId.end()) continue;
                ++drawn;
                const glm::vec3 target = it->second->position;
                const float span = glm::length(target - hand);
                if (span < 1e-3f) continue;
                // Quadratic curve whose middle hangs below the straight line, more for longer ropes;
                // a slow sway keeps it from looking like a rigid wire.
                const float sway = std::sin(time * 1.7f + static_cast<float>(id)) * 0.04f * span;
                const glm::vec3 mid = (hand + target) * 0.5f + glm::vec3(sway, -0.22f * span, 0.0f);
                constexpr int kSegments = 20;
                ImVec2 pts[kSegments + 1];
                int count = 0;
                for (int i = 0; i <= kSegments; ++i) {
                    const float t = static_cast<float>(i) / kSegments;
                    const glm::vec3 q = (1 - t) * (1 - t) * hand + 2 * (1 - t) * t * mid + t * t * target;
                    ImVec2 sp;
                    if (!project(q, sp)) {
                        // Leaving the view through the camera plane: draw what we have and restart.
                        if (count > 1) {
                            drawList->AddPolyline(pts, count, ropeShadow, 0, 4.0f * scale);
                            drawList->AddPolyline(pts, count, rope, 0, 2.2f * scale);
                        }
                        count = 0;
                        continue;
                    }
                    pts[count++] = sp;
                }
                if (count > 1) {
                    drawList->AddPolyline(pts, count, ropeShadow, 0, 4.0f * scale);
                    drawList->AddPolyline(pts, count, rope, 0, 2.2f * scale);
                }
                ImVec2 end;
                if (project(target, end)) {
                    drawList->AddCircleFilled(end, 4.5f * scale, rope);
                    drawList->AddCircle(end, 4.5f * scale, IM_COL32(255, 255, 255, 200), 0, 1.2f * scale);
                }
            }
        }
    }

    for (const ModuNet::Client::RemoteMember& m : moduNet.members()) {
        if (!m.hasPresence || !p.showTags) continue;
        const glm::vec3 world(m.drawPosition[0], m.drawPosition[1] + kTagHeightAboveCamera, m.drawPosition[2]);
        const glm::vec4 clip = proj * view * glm::vec4(world, 1.0f);
        if (clip.w <= 0.05f) continue;  // behind the camera
        const glm::vec3 ndc = glm::vec3(clip) / clip.w;
        if (std::fabs(ndc.x) > 1.3f || std::fabs(ndc.y) > 1.3f) continue;
        const ImVec2 anchor(imageMin.x + (ndc.x * 0.5f + 0.5f) * width,
                            imageMin.y + (1.0f - (ndc.y * 0.5f + 0.5f)) * height);
        const float distance = glm::length(world - camera.position);
        const float alpha = std::max(0.35f, std::min(1.0f, 1.25f - distance / 60.0f));

        // Name tag.
        std::string label = m.info.username;
        if (m.info.host) label += "  (host)";
        const ImVec2 textSize = ImGui::CalcTextSize(label.c_str());
        const ImVec2 pad(7.0f * scale, 3.0f * scale);
        const ImVec2 tagMin(anchor.x - textSize.x * 0.5f - pad.x, anchor.y - textSize.y - pad.y * 2.0f);
        const ImVec2 tagMax(anchor.x + textSize.x * 0.5f + pad.x, anchor.y);
        drawList->AddRectFilled(tagMin, tagMax, MemberColor(m.info.color, 0.92f * alpha, 0.55f), 6.0f * scale);
        drawList->AddRect(tagMin, tagMax, MemberColor(m.info.color, alpha), 6.0f * scale, 0, 1.5f * scale);
        drawList->AddText(ImVec2(tagMin.x + pad.x, tagMin.y + pad.y), IM_COL32(255, 255, 255, int(255 * alpha)),
                          label.c_str());

        // Thought bubble with what they are doing, trailing up from the tag.
        const ModuNet::Action action = m.presence.action;
        if (action == ModuNet::Action::Idle) continue;
        const float bubble = 30.0f * scale;
        const float pulse = m.presence.busy ? 0.5f + 0.5f * std::sin(time * 9.0f) : 0.0f;
        const ImVec2 dot1(tagMax.x - 4.0f * scale, tagMin.y - 5.0f * scale);
        const ImVec2 dot2(tagMax.x + 2.0f * scale, tagMin.y - 12.0f * scale);
        const ImVec2 bubbleMin(tagMax.x - 2.0f * scale, tagMin.y - 16.0f * scale - bubble);
        const ImVec2 bubbleMax(bubbleMin.x + bubble, bubbleMin.y + bubble);
        const ImU32 fill = IM_COL32(250, 250, 252, int(240 * alpha));
        const ImU32 edge = MemberColor(m.info.color, alpha, 1.0f + 0.3f * pulse);
        const float edgeWidth = (1.5f + 1.5f * pulse) * scale;
        drawList->AddCircleFilled(dot1, 2.5f * scale, fill);
        drawList->AddCircle(dot1, 2.5f * scale, edge, 0, 1.0f * scale);
        drawList->AddCircleFilled(dot2, 3.5f * scale, fill);
        drawList->AddCircle(dot2, 3.5f * scale, edge, 0, 1.0f * scale);
        drawList->AddRectFilled(bubbleMin, bubbleMax, fill, bubble * 0.45f);
        drawList->AddRect(bubbleMin, bubbleMax, edge, bubble * 0.45f, 0, edgeWidth);

        const ImVec2 center((bubbleMin.x + bubbleMax.x) * 0.5f, (bubbleMin.y + bubbleMax.y) * 0.5f);
        const ImU32 ink = IM_COL32(40, 44, 54, int(255 * alpha));
        GizmoToolbar::Icon icon;
        bool drewIcon = false;
        if (ToolbarIconFor(action, icon) && rendererInitialized) {
            if (const char* path = GizmoToolbar::IconTexturePath(icon)) {
                Texture* tex = renderer.getTexture(path, MaterialProperties::TextureFilter::Point);
                if (tex && tex->GetID()) {
                    const float s = bubble * 0.62f;
                    drawList->AddImage(static_cast<ImTextureID>(tex->GetID()), ImVec2(center.x - s * 0.5f, center.y - s * 0.5f),
                                       ImVec2(center.x + s * 0.5f, center.y + s * 0.5f), ImVec2(0.0f, 1.0f),
                                       ImVec2(1.0f, 0.0f), IM_COL32(255, 255, 255, int(255 * alpha)));
                    drewIcon = true;
                }
            }
        }
        if (drewIcon) continue;
        if (action == ModuNet::Action::Playing) {
            // The toolbar's own Play button art, lit as it is while playing.
            Texture* tex = rendererInitialized
                               ? renderer.getTexture(kPlayIconPath, MaterialProperties::TextureFilter::Point)
                               : nullptr;
            if (tex && tex->GetID()) {
                const float s = bubble * 0.7f;
                drawList->AddImage(static_cast<ImTextureID>(tex->GetID()), ImVec2(center.x - s * 0.5f, center.y - s * 0.5f),
                                   ImVec2(center.x + s * 0.5f, center.y + s * 0.5f), ImVec2(0.0f, 1.0f), ImVec2(1.0f, 0.0f),
                                   IM_COL32(255, 255, 255, int(255 * alpha)));
            } else {
                const float r = bubble * 0.26f;
                drawList->AddTriangleFilled(ImVec2(center.x - r * 0.75f, center.y - r), ImVec2(center.x - r * 0.75f, center.y + r),
                                            ImVec2(center.x + r, center.y), IM_COL32(70, 200, 90, int(255 * alpha)));
            }
        } else if (action == ModuNet::Action::Chatting) {
            for (int i = 0; i < 3; ++i) {
                const float bounce = std::max(0.0f, std::sin(time * 6.0f - i * 0.9f)) * 3.0f * scale;
                drawList->AddCircleFilled(ImVec2(center.x + (i - 1) * 6.5f * scale, center.y + 2.0f * scale - bounce),
                                          2.4f * scale, ink);
            }
        } else if (action == ModuNet::Action::MeshEdit) {
            // Mesh-edit has no authored art: a triangle with its vertices picked out.
            const float r = bubble * 0.26f;
            const ImVec2 a(center.x, center.y - r), b(center.x - r, center.y + r * 0.8f), c(center.x + r, center.y + r * 0.8f);
            drawList->AddTriangle(a, b, c, ink, 1.5f * scale);
            drawList->AddCircleFilled(a, 2.2f * scale, ink);
            drawList->AddCircleFilled(b, 2.2f * scale, ink);
            drawList->AddCircleFilled(c, 2.2f * scale, ink);
        } else {
            const char* glyph = action == ModuNet::Action::Scripting ? "{ }" : "?";
            const ImVec2 g = ImGui::CalcTextSize(glyph);
            drawList->AddText(ImVec2(center.x - g.x * 0.5f, center.y - g.y * 0.5f), ink, glyph);
        }
    }
    drawList->PopClipRect();
}

// --- Panel --------------------------------------------------------------------------------

void Engine::renderModuNetWindow() {
    ModuNetPanelState& p = Panel();
    if (!p.settingsLoaded) LoadSettings(p);

    ImGui::SetNextWindowSize(ImVec2(420.0f, 560.0f), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin("ModuNet", &showModuNetWindow)) {
        p.chatInputActive = false;
        ImGui::End();
        return;
    }

    // Repository defaults to the project's git remote (Window > Version Control sets it up).
    const fs::path projectRoot = projectManager.currentProject.projectPath;
    if (p.repoDetectedFor != projectRoot || p.repo.empty()) {
        const std::string detected = ModuNet::RepoFromRemoteUrl(versionControl.snapshot().remoteUrl);
        if (!detected.empty() || p.repoDetectedFor != projectRoot) {
            p.repo = detected;
            p.repoDetectedFor = projectRoot;
        }
    }

    if (p.projectSettingsFor != projectRoot) LoadProjectSettings(p, projectRoot);

    // Status line.
    const ModuNet::Client::Status status = moduNet.status();
    ImVec4 dot(0.55f, 0.55f, 0.6f, 1.0f);
    std::string statusText = "Offline";
    if (moduNet.reconnecting()) {
        dot = ImVec4(0.98f, 0.78f, 0.22f, 1.0f);
        const int wait = static_cast<int>(std::ceil(moduNet.secondsUntilReconnect(glfwGetTime())));
        statusText = wait > 0 ? "Connection lost - reconnecting in " + std::to_string(wait) + " s"
                              : std::string("Reconnecting...");
        if (!moduNet.rejoinTarget().empty()) statusText += " (will rejoin " + moduNet.rejoinTarget() + ")";
    } else if (status == ModuNet::Client::Status::Connecting) {
        dot = ImVec4(0.98f, 0.78f, 0.22f, 1.0f);
        statusText = "Connecting...";
    } else if (status == ModuNet::Client::Status::Authenticating) {
        dot = ImVec4(0.98f, 0.78f, 0.22f, 1.0f);
        statusText = "Signing in with Forgejo...";
    } else if (moduNet.inSession()) {
        dot = ImVec4(0.36f, 0.85f, 0.45f, 1.0f);
        statusText = (moduNet.isHost() ? "Hosting " : "In ") + moduNet.session();
    } else if (moduNet.online()) {
        dot = ImVec4(0.26f, 0.62f, 1.0f, 1.0f);
        statusText = "Signed in as " + moduNet.username();
    }
    StatusDot(ImGui::ColorConvertFloat4ToU32(dot));
    ImGui::SameLine();
    ImGui::TextUnformatted(statusText.c_str());
    if (!moduNet.lastError().empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.95f, 0.45f, 0.42f, 1.0f));
        ImGui::TextWrapped("%s", moduNet.lastError().c_str());
        ImGui::PopStyleColor();
    }
    ImGui::Separator();

    // --- Signed out: server + token -------------------------------------------------------
    if (status == ModuNet::Client::Status::Offline) {
        RequestServerInfo(p);
        char serverBuf[256];
        std::snprintf(serverBuf, sizeof(serverBuf), "%s", p.serverUrl.c_str());
        ImGui::SetNextItemWidth(-1.0f);
        if (ImGui::InputTextWithHint("##modunet_server", "wss://net.moduengine.xyz", serverBuf, sizeof(serverBuf))) {
            p.serverUrl = serverBuf;
        }
        if (ImGui::IsItemDeactivatedAfterEdit()) SaveSettings(p);
        ImGui::SetItemTooltip("ModuNet server address");

        char tokenBuf[256];
        std::snprintf(tokenBuf, sizeof(tokenBuf), "%s", p.token.c_str());
        ImGui::SetNextItemWidth(-1.0f);
        if (ImGui::InputTextWithHint("##modunet_token", "Forgejo access token", tokenBuf, sizeof(tokenBuf),
                                     ImGuiInputTextFlags_Password)) {
            p.token = tokenBuf;
        }
        if (ImGui::Checkbox("Remember token on this computer", &p.rememberToken)) SaveSettings(p);

        ImGui::TextDisabled("Make a token in Forgejo: Settings > Applications,");
        ImGui::TextDisabled("with read:user and read:repository access.");
        if (!p.forgejoPublicUrl.empty()) {
            const std::string tokenPage = p.forgejoPublicUrl + "/user/settings/applications";
            if (ImGui::SmallButton("Open token page")) OpenInBrowser(tokenPage);
            ImGui::SameLine();
            if (ImGui::SmallButton("Copy link")) ImGui::SetClipboardText(tokenPage.c_str());
        }

        ImGui::Spacing();
        ImGui::BeginDisabled(p.token.empty());
        if (ImGui::Button("Sign in", ImVec2(-1.0f, 0.0f))) {
            SaveSettings(p);
            moduNet.connect(p.serverUrl, p.token);
        }
        ImGui::EndDisabled();
        ImGui::End();
        return;
    }

    if (!moduNet.online()) {
        if (ImGui::Button("Cancel", ImVec2(-1.0f, 0.0f))) moduNet.disconnect();
        ImGui::End();
        return;
    }

    // --- Signed in, no session: host or join ------------------------------------------------
    if (!moduNet.inSession()) {
        ImGui::SeparatorText("Host this project");
        if (!projectManager.currentProject.isLoaded) {
            ImGui::TextDisabled("Open a project to host it.");
        } else {
            char repoBuf[256];
            std::snprintf(repoBuf, sizeof(repoBuf), "%s", p.repo.c_str());
            ImGui::SetNextItemWidth(-1.0f);
            if (ImGui::InputTextWithHint("##modunet_repo", "owner/repository", repoBuf, sizeof(repoBuf))) p.repo = repoBuf;
            ImGui::SetItemTooltip("The project's Forgejo repository. Collaborators need write access to it.");
            if (p.repo.empty()) {
                ImGui::TextDisabled("No Forgejo remote found; set one up in Window > Version Control.");
            }
            if (ImGui::Checkbox("Publish to Forgejo when I end the session", &p.publishOnEnd)) SaveProjectSettings(p);
            ImGui::SetItemTooltip("Project setting. Ending a session you host saves the scene, then checks in\n"
                                  "and uploads every changed file with a note of who took part.");
            ImGui::BeginDisabled(!ModuNet::IsValidRepoName(p.repo));
            if (ImGui::Button("Host session", ImVec2(-1.0f, 0.0f))) {
                moduNet.clearError();
                moduNet.hostSession(p.repo, projectManager.currentProject.name);
            }
            ImGui::EndDisabled();
        }

        ImGui::SeparatorText("Join a session");
        if (ImGui::SmallButton("Refresh")) moduNet.requestSessions();
        if (!moduNet.sessionsLoaded()) {
            ImGui::TextDisabled("Loading...");
        } else if (moduNet.sessions().empty()) {
            ImGui::TextDisabled("Nobody is hosting a project you can edit.");
        } else if (ImGui::BeginTable("##modunet_sessions", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
            for (const ModuNet::SessionSummary& s : moduNet.sessions()) {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(s.projectName.c_str());
                ImGui::TextDisabled("%s", s.repo.c_str());
                ImGui::TableNextColumn();
                ImGui::Text("%s  (%u)", s.hostName.c_str(), static_cast<unsigned>(s.memberCount));
                ImGui::TableNextColumn();
                ImGui::PushID(s.repo.c_str());
                if (ImGui::SmallButton("Join")) {
                    moduNet.clearError();
                    moduNet.joinSession(s.repo);
                }
                ImGui::PopID();
            }
            ImGui::EndTable();
        }
        const std::string localRepo = ModuNet::RepoFromRemoteUrl(versionControl.snapshot().remoteUrl);
        if (!moduNet.sessions().empty() && localRepo.empty()) {
            ImGui::TextDisabled("Open your clone of the session's repository before joining.");
        }

        ImGui::Spacing();
        if (ImGui::Button("Sign out", ImVec2(-1.0f, 0.0f))) moduNet.disconnect();
        ImGui::End();
        return;
    }

    // --- In a session ---------------------------------------------------------------------
    const std::string localRepo = ModuNet::RepoFromRemoteUrl(versionControl.snapshot().remoteUrl);
    if (!localRepo.empty()) {
        std::string a = localRepo, b = moduNet.session();
        std::transform(a.begin(), a.end(), a.begin(), ::tolower);
        std::transform(b.begin(), b.end(), b.begin(), ::tolower);
        if (a != b) {
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.7f, 0.3f, 1.0f));
            ImGui::TextWrapped("The open project is %s, not %s - collaborators will not line up.", localRepo.c_str(),
                               moduNet.session().c_str());
            ImGui::PopStyleColor();
        }
    }

    if (moduNet.hostAway() && !moduNet.isHost()) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.78f, 0.3f, 1.0f));
        ImGui::TextWrapped("The host lost connection. Waiting up to %d s for them to come back; your edits are kept "
                           "and sent once they are.", static_cast<int>(ModuNet::kHostGraceSeconds));
        ImGui::PopStyleColor();
    }
    const std::string fileStatus = moduNetFileSyncStatus();
    if (!fileStatus.empty()) ImGui::TextWrapped("%s", fileStatus.c_str());
    if (moduNet.isHost()) {
        if (ImGui::Checkbox("Publish to Forgejo when I end the session", &p.publishOnEnd)) SaveProjectSettings(p);
    }

    ImGui::SeparatorText("People");
    {
        StatusDot(MemberColor(moduNet.localColor()));
        ImGui::SameLine();
        ImGui::Text("%s (you)%s", moduNet.username().c_str(), moduNet.isHost() ? "  - host" : "");
        for (const ModuNet::Client::RemoteMember& m : moduNet.members()) {
            ImGui::PushID(static_cast<int>(m.info.id));
            StatusDot(MemberColor(m.info.color));
            ImGui::SameLine();
            ImGui::Text("%s%s", m.info.username.c_str(), m.info.host ? "  - host" : "");
            ImGui::SameLine();
            ImGui::TextDisabled("%s", m.hasPresence ? ActionLabel(m.presence.action) : "joining...");
            if (m.hasPresence) {
                ImGui::SameLine();
                if (ImGui::SmallButton("Go to")) {
                    // Land just behind their camera, looking the same way.
                    camera.yaw = m.drawYaw;
                    camera.pitch = m.drawPitch;
                    const float yawR = glm::radians(m.drawYaw), pitchR = glm::radians(m.drawPitch);
                    const glm::vec3 front(std::cos(yawR) * std::cos(pitchR), std::sin(pitchR), std::sin(yawR) * std::cos(pitchR));
                    camera.front = glm::normalize(front);
                    camera.position = glm::vec3(m.drawPosition[0], m.drawPosition[1], m.drawPosition[2]) - camera.front * 1.5f;
                }
            }
            ImGui::PopID();
        }
    }
    if (ImGui::Checkbox("Show cameras", &p.showAvatars)) SaveSettings(p);
    ImGui::SameLine();
    if (ImGui::Checkbox("Show name tags", &p.showTags)) SaveSettings(p);

    ImGui::SeparatorText("Chat");
    const float inputHeight = ImGui::GetFrameHeightWithSpacing() * 2.0f + 4.0f;
    if (ImGui::BeginChild("##modunet_chat", ImVec2(0.0f, -inputHeight), ImGuiChildFlags_Borders)) {
        for (const ModuNet::Client::ChatLine& line : moduNet.chat()) {
            ImGui::TextDisabled("%s", FormatClock(line.unixSeconds).c_str());
            ImGui::SameLine();
            if (line.from == ModuNet::kInvalidClientId) {
                ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
                ImGui::TextWrapped("%s", line.text.c_str());
                ImGui::PopStyleColor();
                continue;
            }
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(MemberColor(line.color)), "%s:", line.username.c_str());
            ImGui::SameLine();
            ImGui::TextWrapped("%s", line.text.c_str());
        }
        if (p.seenChatRevision != moduNet.chatRevision()) {
            p.seenChatRevision = moduNet.chatRevision();
            p.scrollChatToEnd = true;
        }
        if (p.scrollChatToEnd) {
            ImGui::SetScrollHereY(1.0f);
            p.scrollChatToEnd = false;
        }
    }
    ImGui::EndChild();

    ImGui::SetNextItemWidth(-ImGui::CalcTextSize("Send").x - ImGui::GetStyle().FramePadding.x * 2.0f -
                            ImGui::GetStyle().ItemSpacing.x);
    const bool enter = ImGui::InputTextWithHint("##modunet_chat_input", "Message", p.chatInput, sizeof(p.chatInput),
                                                ImGuiInputTextFlags_EnterReturnsTrue);
    p.chatInputActive = ImGui::IsItemActive();
    if (enter) ImGui::SetKeyboardFocusHere(-1);  // keep typing after Enter
    ImGui::SameLine();
    const bool clicked = ImGui::Button("Send");
    if ((enter || clicked) && p.chatInput[0]) {
        moduNet.sendChat(p.chatInput);
        p.chatInput[0] = 0;
    }

    if (ImGui::Button(moduNet.isHost() ? "End session" : "Leave session", ImVec2(-1.0f, 0.0f))) {
        if (moduNet.isHost() && p.publishOnEnd) {
            std::string who = moduNet.username();
            for (const ModuNet::Client::RemoteMember& m : moduNet.members()) who += ", " + m.info.username;
            char date[32];
            const std::time_t t = std::time(nullptr);
            std::strftime(date, sizeof(date), "%Y-%m-%d %H:%M", std::localtime(&t));
            p.publishMessage = std::string("ModuNet session ") + date + " (" + who + ")";
            saveCurrentScene(false);
            p.publishStage = 1;
            p.publishAt = glfwGetTime() + 0.5;
        }
        moduNet.leaveSession();
    }
    ImGui::End();
}

std::string Engine::moduNetLockOwner(const std::vector<int>& ids) const {
    if (!moduNet.inSession() || ids.empty()) return std::string();
    for (const ModuNet::Client::RemoteMember& m : moduNet.members()) {
        if (!m.hasPresence || !m.presence.busy || m.presence.action == ModuNet::Action::Playing) continue;
        for (int id : ids) {
            if (std::find(m.presence.selection.begin(), m.presence.selection.end(), id) != m.presence.selection.end()) {
                return m.info.username;
            }
        }
    }
    return std::string();
}

void Engine::notifyModuNetLocked(const std::string& owner) {
    ModuNetPanelState& p = Panel();
    p.lockNotice = "Wait for " + owner + " to be done with the object first!";
    p.lockNoticeUntil = glfwGetTime() + 2.5;
}

void Engine::drawModuNetRowMark(int objectId) {
    if (!moduNet.inSession()) return;
    const ImVec2 min = ImGui::GetItemRectMin();
    const ImVec2 max(ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMax().x, ImGui::GetItemRectMax().y);
    float inset = 0.0f;
    for (const ModuNet::Client::RemoteMember& m : moduNet.members()) {
        if (!m.hasPresence) continue;
        const auto& sel = m.presence.selection;
        if (std::find(sel.begin(), sel.end(), objectId) == sel.end()) continue;
        // Several people on one row get nested outlines.
        ImGui::GetWindowDrawList()->AddRect(ImVec2(min.x + inset, min.y + inset), ImVec2(max.x - inset, max.y - inset),
                                            MemberColor(m.info.color, 0.95f), 3.0f, 0, 1.6f);
        inset += 2.0f;
    }
}

void Engine::drawModuNetCursors() {
    ModuNetPanelState& p = Panel();
    const double now = glfwGetTime();
    if (!p.lockNotice.empty() && now < p.lockNoticeUntil) {
        const ImVec2 mouse = ImGui::GetIO().MousePos;
        const ImVec2 size = ImGui::CalcTextSize(p.lockNotice.c_str());
        const ImVec2 a(mouse.x + 18.0f, mouse.y + 18.0f);
        ImDrawList* dl = ImGui::GetForegroundDrawList();
        dl->AddRectFilled(a, ImVec2(a.x + size.x + 16.0f, a.y + size.y + 10.0f), IM_COL32(40, 30, 20, 235), 6.0f);
        dl->AddRect(a, ImVec2(a.x + size.x + 16.0f, a.y + size.y + 10.0f), IM_COL32(255, 180, 60, 255), 6.0f, 0, 1.5f);
        dl->AddText(ImVec2(a.x + 8.0f, a.y + 5.0f), IM_COL32(255, 225, 180, 255), p.lockNotice.c_str());
    }
    if (!moduNet.inSession()) {
        p.cursors.clear();
        p.widgetNotes.clear();
        p.watchedWidgets.clear();
        return;
    }

    // Controls collaborators changed (notes) or are holding (live), where they show here.
    const int frame = ImGui::GetFrameCount();
    const ImVec2 mouse = ImGui::GetIO().MousePos;
    auto shownRect = [&](ImGuiID id, ModuNetPanelState::WidgetRect*& out) {
        auto it = p.widgetRects.find(id);
        if (it == p.widgetRects.end() || it->second.frame != frame) return false;
        const ImRect& bb = it->second.bb;
        const ImRect& clip = it->second.clip;
        if (bb.Max.x <= clip.Min.x || bb.Min.x >= clip.Max.x || bb.Max.y <= clip.Min.y || bb.Min.y >= clip.Max.y) {
            return false;  // scrolled out of view
        }
        out = &it->second;
        return true;
    };
    auto outline = [&](const ModuNetPanelState::WidgetRect& r, uint8_t color, float alpha, const std::string& note) {
        ImDrawList* dl = ImGui::GetForegroundDrawList(r.viewport ? r.viewport : ImGui::GetMainViewport());
        dl->PushClipRect(r.clip.Min, r.clip.Max, true);
        const ImVec2 a(r.bb.Min.x - 2.0f, r.bb.Min.y - 2.0f), b(r.bb.Max.x + 2.0f, r.bb.Max.y + 2.0f);
        dl->AddRectFilled(a, b, MemberColor(color, 0.12f * alpha), 4.0f);
        dl->AddRect(a, b, MemberColor(color, alpha), 4.0f, 0, 2.0f);
        dl->PopClipRect();
        if (note.empty()) return;
        const ImVec2 size = ImGui::CalcTextSize(note.c_str());
        // Above the control, nudged inside the window if it would leave it.
        ImVec2 at(a.x, a.y - size.y - 6.0f);
        if (at.y < r.clip.Min.y) at.y = b.y + 2.0f;
        at.x = std::min(at.x, std::max(r.clip.Min.x, r.clip.Max.x - size.x - 10.0f));
        dl->AddRectFilled(at, ImVec2(at.x + size.x + 10.0f, at.y + size.y + 4.0f), MemberColor(color, 0.9f * alpha, 0.55f), 4.0f);
        dl->AddText(ImVec2(at.x + 5.0f, at.y + 2.0f), IM_COL32(255, 255, 255, int(255 * alpha)), note.c_str());
    };

    for (size_t i = 0; i < p.widgetNotes.size();) {
        ModuNetPanelState::WidgetNote& n = p.widgetNotes[i];
        ModuNetPanelState::WidgetRect* r = nullptr;
        float alpha = 1.0f;
        if (shownRect(n.id, r)) {
            if (!n.seen) {
                n.seen = true;
                n.seenAt = now;
            }
            const bool over = r->bb.Contains(mouse);
            if (over) {
                n.hovered = true;
                n.leftAt = 0.0;
            } else if (n.hovered && n.leftAt == 0.0) {
                n.leftAt = now;  // hovered, then moved away: let it go
            }
        }
        if (n.seen) alpha = std::min(alpha, static_cast<float>(kWidgetNoteSeconds - (now - n.seenAt)));
        if (n.leftAt > 0.0) alpha = std::min(alpha, static_cast<float>(1.0 - (now - n.leftAt) / 0.4));
        const bool expiredUnseen = !n.seen && now - n.createdAt > 600.0;
        if (alpha <= 0.0f || expiredUnseen) {
            p.widgetNotes.erase(p.widgetNotes.begin() + static_cast<std::ptrdiff_t>(i));
            continue;
        }
        if (r) {
            const std::string note = n.who + (n.label.empty() ? " changed this" : " changed " + n.label);
            outline(*r, n.color, std::min(1.0f, alpha), note);
        }
        ++i;
    }
    for (const auto& kv : p.cursors) {
        const ModuNet::Client::RemoteMember* m = moduNet.findMember(kv.first);
        ModuNetPanelState::WidgetRect* r = nullptr;
        if (!m || kv.second.widget == 0 || now - kv.second.time > 10.0 || !shownRect(kv.second.widget, r)) continue;
        if (kv.second.adjusting) outline(*r, m->info.color, 1.0f, m->info.username + " is adjusting this");
        else outline(*r, m->info.color, 0.55f, m->info.username);
    }

    // Watch these controls while the next frame is laid out.
    p.watchedWidgets.clear();
    for (const auto& n : p.widgetNotes) p.watchedWidgets.insert(n.id);
    for (const auto& kv : p.cursors) {
        if (kv.second.widget != 0) p.watchedWidgets.insert(kv.second.widget);
    }
    for (auto it = p.widgetRects.begin(); it != p.widgetRects.end();) {
        it = p.watchedWidgets.count(it->first) ? std::next(it) : p.widgetRects.erase(it);
    }

    // Forget pointers of people who left or went quiet.
    for (auto it = p.cursors.begin(); it != p.cursors.end();) {
        if (!moduNet.findMember(it->first) || now - it->second.time > 10.0) it = p.cursors.erase(it);
        else ++it;
    }
}

void Engine::drawModuNetInspectorNotice(int objectId) {
    if (!moduNet.inSession()) return;
    for (const ModuNet::Client::RemoteMember& m : moduNet.members()) {
        if (!m.hasPresence) continue;
        const auto& sel = m.presence.selection;
        if (std::find(sel.begin(), sel.end(), objectId) == sel.end()) continue;
        const std::string text = m.info.username + (m.presence.busy ? " is editing this" : " has this selected");
        const float h = ImGui::GetTextLineHeight() + ImGui::GetStyle().FramePadding.y * 2.0f;
        const ImVec2 pos = ImGui::GetCursorScreenPos();
        const float w = ImGui::GetContentRegionAvail().x;
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(pos, ImVec2(pos.x + w, pos.y + h), MemberColor(m.info.color, 0.22f), 4.0f);
        dl->AddRectFilled(pos, ImVec2(pos.x + 4.0f, pos.y + h), MemberColor(m.info.color), 4.0f);
        dl->AddText(ImVec2(pos.x + 10.0f, pos.y + ImGui::GetStyle().FramePadding.y), MemberColor(m.info.color, 1.0f, 1.25f),
                    text.c_str());
        ImGui::Dummy(ImVec2(w, h));
    }
}

void Engine::updatePublishAfterSession() {
    ModuNetPanelState& p = Panel();
    if (p.publishStage == 0) return;
    const double now = glfwGetTime();
    if (now < p.publishAt || versionControl.isBusy()) return;
    if (p.publishStage == 1) {
        // The save just changed the scene file; let git see it before choosing what to commit.
        versionControl.refresh(false);
        p.publishStage = 2;
        p.publishAt = now + 3.0;
        return;
    }
    p.publishStage = 0;
    std::vector<std::string> paths;
    for (const VcChange& change : versionControl.snapshot().changes) {
        if (change.kind == VcChangeKind::Conflicted) continue;
        if (change.path.find(".modunet/") != std::string::npos) continue;
        paths.push_back(change.path);
    }
    if (paths.empty()) {
        addConsoleMessage("ModuNet: nothing changed in the session, so nothing to publish.", ConsoleMessageType::Info);
        return;
    }
    addConsoleMessage("ModuNet: publishing " + std::to_string(paths.size()) + " changed file(s) to Forgejo...",
                      ConsoleMessageType::Info);
    versionControl.checkIn(paths, p.publishMessage, true);
}

#endif  // !MODULARITY_RUNTIME_ONLY
