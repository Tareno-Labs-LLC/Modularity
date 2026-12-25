#pragma once
// Bake Resolution picker shared by the Environment panel and the Bake Config inspector.

#include "../GIBakeFile.h"
#include "imgui.h"

#include <cstdio>

// Presets plus a custom size. `value` 0 means "use the scene's", offered when allowInherit is set.
inline bool GIBakeResolutionField(const char* id, int& value, bool allowInherit) {
    static const int kPresets[] = {64, 128, 192, 256, 384, 512, 1024, 2048, 4096};
    bool changed = false;
    char label[48];
    const auto describe = [&](int resolution) {
        if (resolution <= 0) std::snprintf(label, sizeof(label), "Scene Setting");
        else if (resolution == 4096) std::snprintf(label, sizeof(label), "4096 (4K)");
        else std::snprintf(label, sizeof(label), "%d", resolution);
    };
    ImGui::PushID(id);
    describe(value);
    if (ImGui::BeginCombo("##Preset", label)) {
        if (allowInherit && ImGui::Selectable("Scene Setting", value <= 0)) {
            value = 0;
            changed = true;
        }
        for (int preset : kPresets) {
            describe(preset);
            if (ImGui::Selectable(label, preset == value)) {
                value = preset;
                changed = true;
            }
        }
        ImGui::Separator();
        // Applied on Enter or when the field loses focus, not on every digit.
        static int custom = 0;
        if (ImGui::IsWindowAppearing()) custom = value > 0 ? value : 512;
        ImGui::TextDisabled("Custom");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(-1.0f);
        ImGui::InputInt("##Custom", &custom, 32, 256);
        if (ImGui::IsItemDeactivatedAfterEdit()) {
            custom = NormalizeGIBakeResolution(custom);
            value = custom;
            changed = true;
        }
        ImGui::EndCombo();
    }
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
        ImGui::SetTooltip("Voxels across the bake volume, 64 to 4096 in steps of 32. Bake time only:\n"
                          "it adds no cost in the game. Up to 512 is one volume. Above that, small\n"
                          "detail tiles are baked as well, which can take minutes (Esc cancels).\n"
                          "Finer voxels catch thin walls and small gaps; for sharper light and\n"
                          "shadow edges lower Probe Spacing instead.");
    }
    ImGui::PopID();
    return changed;
}
