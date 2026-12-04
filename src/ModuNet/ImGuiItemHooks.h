#pragma once

// Per-widget callbacks from Dear ImGui, through its test-engine hooks
// (IMGUI_ENABLE_TEST_ENGINE is defined for the imgui target in CMakeLists.txt).
//
// ImGui reports every item it lays out - id, bounding box and, for labelled widgets, the
// label - but only while ImGuiContext::TestEngineHookItems is true, so this costs nothing
// until a caller switches it on. ModuNet uses it to find, in this editor, the control a
// collaborator just changed: widget ids hash the window, the label and the id stack
// (e.g. the inspected object's id), so the same control has the same id in every editor.
//
// Compiled into the imgui library itself (not the engine), so every binary that links
// ImGui has the hook symbols ImGui expects.

#include "imgui.h"

struct ImGuiContext;
struct ImRect;

namespace ImGuiItemHooks {

using ItemAddFn = void (*)(ImGuiContext* ctx, ImGuiID id, const ImRect& bb);
using ItemInfoFn = void (*)(ImGuiContext* ctx, ImGuiID id, const char* label);

// Null for either removes it. Set the context's TestEngineHookItems to start/stop the calls.
void Install(ItemAddFn onItemAdd, ItemInfoFn onItemInfo);

}  // namespace ImGuiItemHooks
