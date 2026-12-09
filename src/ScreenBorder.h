#pragma once

// Screen border: the game renders at its own internal resolution (e.g. 720x560) and is
// shown inside a larger border canvas (e.g. 1280x720) that is fit to the window. Border
// art is drawn behind the game and can crossfade, animate (spritesheet grid or a frame
// list), scroll, and be tinted. Shared by the standalone player and the editor's Game
// view; scripts drive it through ScriptContext::ScreenBorder* (ModuEngine's ScreenBorder).

#include "imgui.h"
#include <string>
#include <vector>

class Renderer;

// Project defaults, stored in project.modu as screenBorder* keys.
struct ProjectScreenBorderSettings {
    bool enabled = false;
    int canvasWidth = 1280;
    int canvasHeight = 720;
    // One image, a spritesheet (with columns/rows), or a ';'-separated list of frames.
    std::string image;
    int columns = 1;
    int rows = 1;
    int frameCount = 0;        // 0 = columns * rows (or the frame-list length)
    float fps = 0.0f;          // 0 = not animated
    float scrollX = 0.0f;      // UV units per second (single-image borders only)
    float scrollY = 0.0f;
    float fadeSeconds = 0.5f;  // default crossfade when scripts change the border
    float gameScale = 1.0f;    // game size in canvas pixels = internal resolution * gameScale
    float gameOffsetX = 0.0f;  // canvas pixels from centred
    float gameOffsetY = 0.0f;
    bool integerScale = false; // snap the canvas to whole-number zoom when it fits
    bool pointFilter = false;  // nearest-neighbour sampling for pixel-art borders
    // Folder whose images are always shipped with exports, for borders that only
    // scripts reference (e.g. Assets/Borders).
    std::string folder;

    bool operator==(const ProjectScreenBorderSettings& o) const;
    bool operator!=(const ProjectScreenBorderSettings& o) const { return !(*this == o); }
};

struct ScreenBorderLayer {
    std::vector<std::string> frames; // texture paths; one entry = single image / grid sheet
    int columns = 1;
    int rows = 1;
    int frameCount = 1;
    float fps = 0.0f;
    float scrollX = 0.0f;
    float scrollY = 0.0f;
    bool pointFilter = false;
    float time = 0.0f;

    bool empty() const { return frames.empty(); }
    bool sameArt(const ScreenBorderLayer& o) const;
    std::string describe() const; // frames joined with ';'
};

struct ScreenBorderLayout {
    bool active = false;      // false: caller keeps its normal (border-less) layout
    float blend = 0.0f;       // 0 = border-less placement, 1 = fully bordered
    ImVec2 panelMin, panelMax;
    ImVec2 canvasMin, canvasMax;
    ImVec2 gameMin, gameMax;  // where the game image goes (already blended)
};

class ScreenBorderSystem {
public:
    // Re-applies the project defaults when they change, unless a script has taken
    // control. Pass scriptsMayOverride=false outside play mode so the editor preview
    // always shows the project defaults and script changes revert when play stops.
    void sync(const ProjectScreenBorderSettings& settings, bool scriptsMayOverride);
    // Advances animation and fades; guarded so several draws in one frame advance once.
    void advance(float deltaSeconds, int frameId);

    ScreenBorderLayout computeLayout(ImVec2 panelMin, ImVec2 panelSize,
                                     int gameWidth, int gameHeight) const;
    void draw(ImDrawList* drawList, const ScreenBorderLayout& layout, Renderer& renderer) const;

    // Script control. fadeSeconds < 0 uses the project's default fade.
    bool setLayer(const ScreenBorderLayer& layer, float fadeSeconds);
    void clear(float fadeSeconds);
    void setEnabled(bool enabled, float fadeSeconds);
    bool isEnabled() const { return enabled; }
    void setTint(const ImVec4& tint, float fadeSeconds);
    std::string currentDescription() const { return current.describe(); }

    static ScreenBorderLayer layerFromSettings(const ProjectScreenBorderSettings& settings);
    static std::vector<std::string> splitFrames(const std::string& list);

private:
    float resolveFade(float fadeSeconds) const;

    ProjectScreenBorderSettings applied;
    bool initialized = false;
    bool scriptOwned = false;

    bool enabled = false;
    float blend = 0.0f;          // animates toward enabled ? 1 : 0
    float blendSpeed = 0.0f;     // per second; 0 = snap

    ScreenBorderLayer current;
    ScreenBorderLayer previous;
    float fadeDuration = 0.0f;
    float fadeElapsed = 0.0f;

    ImVec4 tintFrom{1, 1, 1, 1};
    ImVec4 tintTo{1, 1, 1, 1};
    float tintDuration = 0.0f;
    float tintElapsed = 0.0f;

    int lastAdvanceFrame = -1;
};
