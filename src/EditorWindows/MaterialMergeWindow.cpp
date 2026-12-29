// Tools > Merge Material Objects: models imported before material slots have one object per
// material. This finds them and makes each model one object again (see MaterialMerge.h).
#include "../EditorLocalization.h"
#include "../MaterialMerge.h"
#include "../UnityAssetImport.h"
#include "Engine.h"
#include "ModelLoader.h"

#include <algorithm>
#include <map>
#include <unordered_set>

namespace Loc = Modularity::Loc;

#if !MODULARITY_RUNTIME_ONLY
namespace {

struct MergeWindowState {
    bool selectionOnly = false;
    bool scanned = false;
    size_t scannedObjects = 0;
    size_t scannedSelection = 0;
    bool scannedSelectionOnly = false;
    MaterialMerge::Plan plan;
    std::unordered_set<std::string> excluded;   // model files the user unticked
};
MergeWindowState g_merge;

} // namespace

void Engine::mergeMaterialObjects(const std::vector<MaterialMerge::Group>& groups) {
    if (groups.empty() || isPlaying) return;
    recordState("Merge Material Objects");

    // Slots after the first draw from a .mat. A part keeps the one it has while its values still
    // match the file; anything edited on the object itself is written out, once per distinct look.
    const fs::path mergedDir = projectManager.currentProject.assetsPath / "Materials" / "Merged";
    const auto comparable = [&](MaterialFileData data) {
        for (std::string* path : {&data.albedo, &data.overlay, &data.normal, &data.metallicRoughness,
                                  &data.metallicMap, &data.roughnessMap, &data.opacityMap, &data.emissive,
                                  &data.occlusion, &data.height, &data.shaderPack, &data.vertexShader,
                                  &data.fragmentShader}) {
            if (path->empty()) continue;
            const fs::path full(*path);
            *path = (full.is_absolute() ? full : projectManager.currentProject.projectPath / full)
                        .lexically_normal().generic_string();
        }
        return materialFileText(data);
    };
    std::unordered_map<std::string, std::string> fileText;      // .mat path -> its contents
    std::unordered_map<std::string, std::string> writtenByText;
    const std::string plainText = comparable(MaterialFileData{});
    int written = 0;
    int failed = 0;
    const auto slotMaterial = [&](const SceneObject& part) -> std::string {
        const MaterialFileData data = materialFileDataFromObject(part);
        const std::string text = comparable(data);
        if (!part.materialPath.empty()) {
            const auto known = fileText.emplace(part.materialPath, std::string());
            if (known.second) {
                const std::string file = resolveMaterialAssetPath(part.materialPath).string();
                MaterialFileData saved;
                if (!UnityAssetImport::IsUnityYamlFile(file) && readMaterialFile(file, saved)) {
                    known.first->second = comparable(saved);
                }
            }
            if (known.first->second == text) return part.materialPath;
        } else if (text == plainText) {
            return {};
        }
        const auto same = writtenByText.find(text);
        if (same != writtenByText.end()) return same->second;

        std::error_code ec;
        fs::create_directories(mergedDir, ec);
        std::string stem = part.materialPath.empty() ? fs::path(part.meshPath).stem().string() + " " + part.name
                                                     : fs::path(part.materialPath).stem().string();
        for (char& c : stem) {
            if (std::string("<>:\"/\\|?*").find(c) != std::string::npos || static_cast<unsigned char>(c) < 32) c = '_';
        }
        fs::path file = mergedDir / (stem + ".mat");
        bool reuse = false;   // another scene's merge may have written this look already
        for (int n = 2; fs::exists(file, ec); ++n) {
            MaterialFileData saved;
            if (readMaterialFile(file.string(), saved) && comparable(saved) == text) {
                reuse = true;
                break;
            }
            file = mergedDir / (stem + " " + std::to_string(n) + ".mat");
        }
        if (!reuse) {
            if (!writeMaterialFile(data, file.string())) {
                ++failed;
                return part.materialPath;
            }
            ++written;
        }
        // Lexical: following a symlinked Materials folder would give a path out of the project.
        std::string stored = file.lexically_relative(projectManager.currentProject.projectPath).generic_string();
        if (stored.empty() || stored.rfind("..", 0) == 0) stored = file.string();
        writtenByText[text] = stored;
        return stored;
    };

    std::unordered_map<int, int> idMap;
    MaterialMerge::Apply(sceneObjects, groups, slotMaterial, idMap);
    sceneObjectIndexById.clear();
    sceneObjectIndexData = nullptr;
    sceneObjectIndexCount = 0;

    std::unordered_set<int> kept;
    for (const MaterialMerge::Group& group : groups) kept.insert(group.keptId);
    for (SceneObject& obj : sceneObjects) {
        if (kept.count(obj.id) && IsMultiMaterialModel(obj)) loadSceneObjectMesh(obj);
    }
    std::vector<int> selection;
    for (int id : selectedObjectIds) {
        const auto moved = idMap.find(id);
        const int now = moved == idMap.end() ? id : moved->second;
        if (std::find(selection.begin(), selection.end(), now) == selection.end()) selection.push_back(now);
    }
    selectedObjectIds = selection;
    selectedObjectId = selection.empty() ? -1 : selection.back();
    hierarchyRangeAnchorId = selectedObjectId;

    rebuildSkeletalBindings();
    markRuntimeScriptBindingsDirty();
    updateHierarchyWorldTransforms();
    if (projectManager.currentProject.isLoaded) projectManager.currentProject.hasUnsavedChanges = true;
    if (written > 0) fileBrowser.needsRefresh = true;

    std::string message = "Merged " + std::to_string(idMap.size() + groups.size()) + " objects into " +
                          std::to_string(groups.size()) + ".";
    if (written > 0) {
        message += " " + std::to_string(written) + " material(s) edited on their object were saved to Assets/Materials/Merged.";
    }
    addConsoleMessage(message, ConsoleMessageType::Success);
    if (failed > 0) {
        addConsoleMessage(std::to_string(failed) + " material(s) could not be written to " + mergedDir.string() +
                              "; those parts use their material file as it is.",
                          ConsoleMessageType::Warning);
    }
}

void Engine::renderMaterialMergeWindow() {
    if (!showMaterialMergeWindow) {
        g_merge.scanned = false;
        return;
    }
    ImGui::SetNextWindowSize(ImVec2(620.0f, 460.0f), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin(Loc::Window("WINDOW_MATERIAL_MERGE", "Merge Material Objects"), &showMaterialMergeWindow)) {
        ImGui::End();
        return;
    }
    if (!projectManager.currentProject.isLoaded || isPlaying) {
        ImGui::TextDisabled("%s", Loc::T("MATERIAL_MERGE_UNAVAILABLE", "Open a project and stop the game first."));
        ImGui::End();
        return;
    }

    ImGui::TextWrapped("%s", Loc::T("MATERIAL_MERGE_INTRO",
        "Models with one object per material become a single object with a slot for each material. "
        "Tags, colliders, scripts and children are kept. Undo brings the objects back."));
    ImGui::Spacing();
    int scope = g_merge.selectionOnly ? 1 : 0;
    ImGui::RadioButton(Loc::T("MATERIAL_MERGE_SCENE", "Whole scene"), &scope, 0);
    ImGui::SameLine();
    ImGui::RadioButton(Loc::T("MATERIAL_MERGE_SELECTION", "Selection and its children"), &scope, 1);
    g_merge.selectionOnly = scope == 1;
    ImGui::SameLine();
    const bool rescan = ImGui::SmallButton(Loc::T("MATERIAL_MERGE_RESCAN", "Rescan"));

    size_t selectionKey = 0;
    if (g_merge.selectionOnly) {
        for (int id : selectedObjectIds) selectionKey = selectionKey * 1000003u + static_cast<size_t>(id) + 1u;
    }
    const auto scan = [&]() {
        std::unordered_set<int> inScope;
        if (g_merge.selectionOnly) {
            std::vector<int> stack = selectedObjectIds;
            while (!stack.empty()) {
                const int id = stack.back();
                stack.pop_back();
                if (!inScope.insert(id).second) continue;
                if (const SceneObject* obj = findObjectById(id)) {
                    stack.insert(stack.end(), obj->childIds.begin(), obj->childIds.end());
                }
            }
        }
        g_merge.plan = MaterialMerge::Scan(sceneObjects, g_merge.selectionOnly ? &inScope : nullptr);
        g_merge.scanned = true;
        g_merge.scannedObjects = sceneObjects.size();
        g_merge.scannedSelection = selectionKey;
        g_merge.scannedSelectionOnly = g_merge.selectionOnly;
    };
    if (rescan || !g_merge.scanned || g_merge.scannedObjects != sceneObjects.size() ||
        g_merge.scannedSelection != selectionKey || g_merge.scannedSelectionOnly != g_merge.selectionOnly) {
        scan();
    }

    struct Row {
        int copies = 0;
        size_t parts = 0;
        bool ownTags = false;
        bool partlySolid = false;
        bool turnsInvariable = false;
    };
    std::map<std::string, Row> rows;
    for (const MaterialMerge::Group& group : g_merge.plan.groups) {
        Row& row = rows[group.meshPath];
        ++row.copies;
        row.parts = std::max(row.parts, group.partIds.size());
        row.ownTags = row.ownTags || group.ownTags;
        row.partlySolid = row.partlySolid || group.colliderSlot >= 0;
        row.turnsInvariable = row.turnsInvariable || group.turnsInvariable;
    }

    std::vector<MaterialMerge::Group> chosen;
    size_t objectsBefore = 0;
    bool anyTags = false;
    for (const MaterialMerge::Group& group : g_merge.plan.groups) {
        if (g_merge.excluded.count(group.meshPath)) continue;
        objectsBefore += group.partIds.size();
        anyTags = anyTags || group.ownTags;
        chosen.push_back(group);
    }
    const char* hint = anyTags ? Loc::T("MATERIAL_MERGE_TAG_HINT",
        "Scripts that check other.tag for a surface should read other.SurfaceTag.") : nullptr;

    ImGui::Spacing();
    float footer = ImGui::GetFrameHeightWithSpacing() + ImGui::GetStyle().ItemSpacing.y;
    if (hint) {
        footer += ImGui::CalcTextSize(hint, nullptr, false, ImGui::GetContentRegionAvail().x).y +
                  ImGui::GetStyle().ItemSpacing.y;
    }
    if (ImGui::BeginChild("##MergeList", ImVec2(0.0f, -footer))) {
        if (rows.empty()) {
            ImGui::TextDisabled("%s", Loc::T("MATERIAL_MERGE_NOTHING", "Nothing to merge here."));
        } else if (ImGui::BeginTable("##Models", 4, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH |
                                                       ImGuiTableFlags_Resizable)) {
            ImGui::TableSetupColumn(Loc::T("MATERIAL_MERGE_MODEL", "Model"), ImGuiTableColumnFlags_WidthStretch, 2.0f);
            ImGui::TableSetupColumn(Loc::T("MATERIAL_MERGE_COPIES", "In scene"), ImGuiTableColumnFlags_WidthFixed, 95.0f);
            ImGui::TableSetupColumn(Loc::T("MATERIAL_MERGE_PARTS", "Materials"), ImGuiTableColumnFlags_WidthFixed, 95.0f);
            ImGui::TableSetupColumn(Loc::T("MATERIAL_MERGE_NOTES", "Notes"), ImGuiTableColumnFlags_WidthStretch, 1.5f);
            ImGui::TableHeadersRow();
            for (const auto& entry : rows) {
                const Row& row = entry.second;
                ImGui::PushID(entry.first.c_str());
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                bool included = g_merge.excluded.count(entry.first) == 0;
                if (ImGui::Checkbox(fs::path(entry.first).filename().string().c_str(), &included)) {
                    if (included) g_merge.excluded.erase(entry.first);
                    else g_merge.excluded.insert(entry.first);
                }
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", entry.first.c_str());
                ImGui::TableNextColumn();
                ImGui::Text("%d", row.copies);
                ImGui::TableNextColumn();
                ImGui::Text("%zu", row.parts);
                ImGui::TableNextColumn();
                std::string notes;
                const auto note = [&](bool shown, const char* text) {
                    if (shown) notes += (notes.empty() ? "" : ", ") + std::string(text);
                };
                note(row.ownTags, Loc::T("MATERIAL_MERGE_NOTE_TAGS", "tag per material"));
                note(row.partlySolid, Loc::T("MATERIAL_MERGE_NOTE_SOLID", "one material is solid"));
                note(row.turnsInvariable, Loc::T("MATERIAL_MERGE_NOTE_INVARIABLE", "all of it becomes Invariable"));
                ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
                ImGui::TextWrapped("%s", notes.c_str());
                ImGui::PopStyleColor();
                ImGui::PopID();
            }
            ImGui::EndTable();
        }
        if (!g_merge.plan.skipped.empty()) {
            ImGui::Spacing();
            char title[160];
            std::snprintf(title, sizeof(title), "%s (%zu)###MergeSkipped",
                          Loc::T("MATERIAL_MERGE_SKIPPED", "Left as they are"), g_merge.plan.skipped.size());
            if (ImGui::CollapsingHeader(title)) {
                for (const MaterialMerge::Skipped& skipped : g_merge.plan.skipped) {
                    ImGui::PushID(skipped.objectId);
                    const std::string label = skipped.objectName + "  (" +
                        fs::path(skipped.meshPath).filename().string() + "): " + skipped.reason;
                    if (ImGui::Selectable(label.c_str())) resetSelection(skipped.objectId);
                    ImGui::PopID();
                }
            }
        }
    }
    ImGui::EndChild();

    if (hint) ImGui::TextWrapped("%s", hint);
    ImGui::BeginDisabled(chosen.empty());
    char button[160];
    std::snprintf(button, sizeof(button), "%s (%zu > %zu)###MergeApply",
                  Loc::T("MATERIAL_MERGE_APPLY", "Merge"), objectsBefore, chosen.size());
    if (ImGui::Button(button)) {
        mergeMaterialObjects(chosen);
        scan();
    }
    ImGui::EndDisabled();
    ImGui::End();
}
#endif
