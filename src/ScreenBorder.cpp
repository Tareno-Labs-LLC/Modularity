#include "ScreenBorder.h"

#include "Rendering.h"

#include <algorithm>
#include <cmath>

bool ProjectScreenBorderSettings::operator==(const ProjectScreenBorderSettings& o) const {
    return enabled == o.enabled && canvasWidth == o.canvasWidth && canvasHeight == o.canvasHeight &&
           image == o.image && columns == o.columns && rows == o.rows && frameCount == o.frameCount &&
           fps == o.fps && scrollX == o.scrollX && scrollY == o.scrollY && fadeSeconds == o.fadeSeconds &&
           gameScale == o.gameScale && gameOffsetX == o.gameOffsetX && gameOffsetY == o.gameOffsetY &&
           integerScale == o.integerScale && pointFilter == o.pointFilter && folder == o.folder;
}

bool ScreenBorderLayer::sameArt(const ScreenBorderLayer& o) const {
    return frames == o.frames && columns == o.columns && rows == o.rows &&
           frameCount == o.frameCount && fps == o.fps && scrollX == o.scrollX &&
           scrollY == o.scrollY && pointFilter == o.pointFilter;
}

std::string ScreenBorderLayer::describe() const {
    std::string out;
    for (size_t i = 0; i < frames.size(); ++i) {
        if (i) out += ';';
        out += frames[i];
    }
    return out;
}

std::vector<std::string> ScreenBorderSystem::splitFrames(const std::string& list) {
    std::vector<std::string> out;
    size_t start = 0;
    while (start <= list.size()) {
        size_t end = list.find(';', start);
        if (end == std::string::npos) end = list.size();
        std::string part = list.substr(start, end - start);
        const size_t a = part.find_first_not_of(" \t\r\n");
        const size_t b = part.find_last_not_of(" \t\r\n");
        if (a != std::string::npos) out.push_back(part.substr(a, b - a + 1));
        start = end + 1;
    }
    return out;
}

ScreenBorderLayer ScreenBorderSystem::layerFromSettings(const ProjectScreenBorderSettings& s) {
    ScreenBorderLayer layer;
    layer.frames = splitFrames(s.image);
    layer.columns = std::max(1, s.columns);
    layer.rows = std::max(1, s.rows);
    const int gridFrames = layer.columns * layer.rows;
    if (layer.frames.size() > 1) {
        layer.columns = layer.rows = 1;
        layer.frameCount = static_cast<int>(layer.frames.size());
    } else {
        layer.frameCount = s.frameCount > 0 ? std::min(s.frameCount, gridFrames) : gridFrames;
    }
    layer.fps = std::max(0.0f, s.fps);
    layer.scrollX = s.scrollX;
    layer.scrollY = s.scrollY;
    layer.pointFilter = s.pointFilter;
    return layer;
}

void ScreenBorderSystem::sync(const ProjectScreenBorderSettings& settings, bool scriptsMayOverride) {
    bool force = false;
    if (!scriptsMayOverride && scriptOwned) {
        // Play stopped: drop whatever scripts did and show the project defaults again.
        scriptOwned = false;
        force = true;
    }
    if (scriptOwned) {
        // Layout-only settings (canvas size, placement, filter) still follow the project.
        applied = settings;
        return;
    }
    if (!force && initialized && settings == applied) return;
    applied = settings;
    initialized = true;
    enabled = settings.enabled;
    blend = enabled ? 1.0f : 0.0f;
    blendSpeed = 0.0f;
    current = layerFromSettings(settings);
    previous = ScreenBorderLayer();
    fadeDuration = fadeElapsed = 0.0f;
    tintFrom = tintTo = ImVec4(1, 1, 1, 1);
    tintDuration = tintElapsed = 0.0f;
}

void ScreenBorderSystem::advance(float dt, int frameId) {
    if (frameId == lastAdvanceFrame) return;
    lastAdvanceFrame = frameId;
    dt = std::clamp(dt, 0.0f, 0.25f);

    current.time += dt;
    if (!previous.empty()) previous.time += dt;
    if (fadeDuration > 0.0f) {
        fadeElapsed += dt;
        if (fadeElapsed >= fadeDuration) {
            fadeDuration = fadeElapsed = 0.0f;
            previous = ScreenBorderLayer();
        }
    }
    if (tintDuration > 0.0f) {
        tintElapsed += dt;
        if (tintElapsed >= tintDuration) {
            tintFrom = tintTo;
            tintDuration = tintElapsed = 0.0f;
        }
    }
    const float target = enabled ? 1.0f : 0.0f;
    if (blend != target) {
        if (blendSpeed <= 0.0f) {
            blend = target;
        } else {
            blend = target > blend ? std::min(target, blend + blendSpeed * dt)
                                   : std::max(target, blend - blendSpeed * dt);
        }
        if (std::fabs(blend - target) < 1e-4f) blend = target;
    }
}

float ScreenBorderSystem::resolveFade(float fadeSeconds) const {
    return fadeSeconds < 0.0f ? std::max(0.0f, applied.fadeSeconds) : fadeSeconds;
}

bool ScreenBorderSystem::setLayer(const ScreenBorderLayer& layer, float fadeSeconds) {
    scriptOwned = true;
    initialized = true;
    if (layer.sameArt(current) && fadeDuration <= 0.0f) return true;
    const float fade = resolveFade(fadeSeconds);
    if (fade > 0.0f && !current.empty()) {
        previous = current;
        fadeDuration = fade;
        fadeElapsed = 0.0f;
    } else if (fade > 0.0f) {
        // Fading in from nothing: an empty "previous" makes the new layer fade from 0.
        previous = ScreenBorderLayer();
        fadeDuration = fade;
        fadeElapsed = 0.0f;
    } else {
        previous = ScreenBorderLayer();
        fadeDuration = fadeElapsed = 0.0f;
    }
    current = layer;
    current.time = 0.0f;
    return true;
}

void ScreenBorderSystem::clear(float fadeSeconds) {
    setLayer(ScreenBorderLayer(), fadeSeconds);
}

void ScreenBorderSystem::setEnabled(bool value, float fadeSeconds) {
    scriptOwned = true;
    initialized = true;
    if (enabled == value) return;
    enabled = value;
    const float fade = resolveFade(fadeSeconds);
    blendSpeed = fade > 0.0f ? 1.0f / fade : 0.0f;
}

void ScreenBorderSystem::setTint(const ImVec4& tint, float fadeSeconds) {
    scriptOwned = true;
    initialized = true;
    // Start from the colour shown right now so a tint change mid-fade doesn't jump.
    ImVec4 now = tintTo;
    if (tintDuration > 0.0f) {
        const float t = std::clamp(tintElapsed / tintDuration, 0.0f, 1.0f);
        now = ImVec4(tintFrom.x + (tintTo.x - tintFrom.x) * t, tintFrom.y + (tintTo.y - tintFrom.y) * t,
                     tintFrom.z + (tintTo.z - tintFrom.z) * t, tintFrom.w + (tintTo.w - tintFrom.w) * t);
    }
    tintFrom = now;
    tintTo = tint;
    tintDuration = std::max(0.0f, fadeSeconds);
    tintElapsed = 0.0f;
    if (tintDuration <= 0.0f) tintFrom = tintTo;
}

ScreenBorderLayout ScreenBorderSystem::computeLayout(ImVec2 panelMin, ImVec2 panelSize,
                                                     int gameWidth, int gameHeight) const {
    ScreenBorderLayout out;
    out.blend = blend;
    out.active = blend > 0.0f;
    out.panelMin = panelMin;
    out.panelMax = ImVec2(panelMin.x + panelSize.x, panelMin.y + panelSize.y);
    if (!out.active || panelSize.x <= 1.0f || panelSize.y <= 1.0f) {
        out.active = false;
        return out;
    }

    const float gw = static_cast<float>(std::max(1, gameWidth));
    const float gh = static_cast<float>(std::max(1, gameHeight));
    const float cw = static_cast<float>(std::clamp(applied.canvasWidth, 16, 16384));
    const float ch = static_cast<float>(std::clamp(applied.canvasHeight, 16, 16384));

    float scale = std::min(panelSize.x / cw, panelSize.y / ch);
    if (applied.integerScale && scale >= 1.0f) scale = std::floor(scale);
    const ImVec2 canvasSize(std::round(cw * scale), std::round(ch * scale));
    out.canvasMin = ImVec2(std::round(panelMin.x + (panelSize.x - canvasSize.x) * 0.5f),
                           std::round(panelMin.y + (panelSize.y - canvasSize.y) * 0.5f));
    out.canvasMax = ImVec2(out.canvasMin.x + canvasSize.x, out.canvasMin.y + canvasSize.y);

    const float gs = std::clamp(applied.gameScale, 0.05f, 16.0f);
    const float gameCw = gw * gs;
    const float gameCh = gh * gs;
    const ImVec2 borderedMin(out.canvasMin.x + ((cw - gameCw) * 0.5f + applied.gameOffsetX) * scale,
                             out.canvasMin.y + ((ch - gameCh) * 0.5f + applied.gameOffsetY) * scale);
    const ImVec2 borderedMax(borderedMin.x + gameCw * scale, borderedMin.y + gameCh * scale);

    // Border-less placement: aspect-fit the game into the whole panel, as without a border.
    const float fitScale = std::min(panelSize.x / gw, panelSize.y / gh);
    const ImVec2 fitSize(gw * fitScale, gh * fitScale);
    const ImVec2 fitMin(panelMin.x + (panelSize.x - fitSize.x) * 0.5f,
                        panelMin.y + (panelSize.y - fitSize.y) * 0.5f);
    const ImVec2 fitMax(fitMin.x + fitSize.x, fitMin.y + fitSize.y);

    // Smoothstep so enabling/disabling the border eases instead of moving linearly.
    const float t = blend * blend * (3.0f - 2.0f * blend);
    auto lerp = [t](float a, float b) { return std::round(a + (b - a) * t); };
    out.gameMin = ImVec2(lerp(fitMin.x, borderedMin.x), lerp(fitMin.y, borderedMin.y));
    out.gameMax = ImVec2(lerp(fitMax.x, borderedMax.x), lerp(fitMax.y, borderedMax.y));
    return out;
}

void ScreenBorderSystem::draw(ImDrawList* drawList, const ScreenBorderLayout& layout,
                              Renderer& renderer) const {
    if (!drawList || !layout.active) return;

    const float t = layout.blend;
    drawList->AddRectFilled(layout.panelMin, layout.panelMax,
                            IM_COL32(0, 0, 0, static_cast<int>(255.0f * t)));

    ImVec4 tint = tintTo;
    if (tintDuration > 0.0f) {
        const float k = std::clamp(tintElapsed / tintDuration, 0.0f, 1.0f);
        tint = ImVec4(tintFrom.x + (tintTo.x - tintFrom.x) * k, tintFrom.y + (tintTo.y - tintFrom.y) * k,
                      tintFrom.z + (tintTo.z - tintFrom.z) * k, tintFrom.w + (tintTo.w - tintFrom.w) * k);
    }

    auto drawLayer = [&](const ScreenBorderLayer& layer, float alpha) {
        if (layer.empty() || alpha <= 0.0f) return;
        const int count = std::max(1, layer.frameCount);
        int index = 0;
        if (layer.fps > 0.0f && count > 1) {
            index = static_cast<int>(std::floor(layer.time * layer.fps)) % count;
        }
        const bool frameList = layer.frames.size() > 1;
        const std::string& path = frameList ? layer.frames[static_cast<size_t>(index) % layer.frames.size()]
                                            : layer.frames.front();
        Texture* tex = renderer.getTexture(path, layer.pointFilter
                                                     ? MaterialProperties::TextureFilter::Point
                                                     : MaterialProperties::TextureFilter::Bilinear);
        if (!tex || tex->GetID() == 0) return;

        ImVec2 uv0(0.0f, 0.0f);
        ImVec2 uv1(1.0f, 1.0f);
        if (!frameList && (layer.columns > 1 || layer.rows > 1)) {
            const int cols = std::max(1, layer.columns);
            const int rows = std::max(1, layer.rows);
            const int col = index % cols;
            const int row = (index / cols) % rows;
            uv0 = ImVec2(static_cast<float>(col) / cols, static_cast<float>(row) / rows);
            uv1 = ImVec2(static_cast<float>(col + 1) / cols, static_cast<float>(row + 1) / rows);
        } else if (layer.scrollX != 0.0f || layer.scrollY != 0.0f) {
            // Renderer textures use GL_REPEAT, so offset UVs tile seamlessly.
            const float ox = layer.scrollX * layer.time;
            const float oy = layer.scrollY * layer.time;
            const float fx = ox - std::floor(ox);
            const float fy = oy - std::floor(oy);
            uv0 = ImVec2(fx, fy);
            uv1 = ImVec2(fx + 1.0f, fy + 1.0f);
        }
        const float a = std::clamp(alpha * tint.w * t, 0.0f, 1.0f);
        const ImU32 col = ImGui::ColorConvertFloat4ToU32(ImVec4(tint.x, tint.y, tint.z, a));
        drawList->AddImage(static_cast<ImTextureID>(static_cast<intptr_t>(tex->GetID())),
                           layout.canvasMin, layout.canvasMax, uv0, uv1, col);
    };

    if (fadeDuration > 0.0f) {
        const float k = std::clamp(fadeElapsed / fadeDuration, 0.0f, 1.0f);
        if (current.empty()) {
            drawLayer(previous, 1.0f - k);   // fading out to nothing
        } else {
            drawLayer(previous, 1.0f);       // crossfade: new art over the old
            drawLayer(current, k);
        }
    } else {
        drawLayer(current, 1.0f);
    }
}
