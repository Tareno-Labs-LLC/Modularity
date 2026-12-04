#include "ImGuiItemHooks.h"

#include "imgui_internal.h"

namespace {
ImGuiItemHooks::ItemAddFn g_itemAdd = nullptr;
ImGuiItemHooks::ItemInfoFn g_itemInfo = nullptr;
}  // namespace

void ImGuiItemHooks::Install(ItemAddFn onItemAdd, ItemInfoFn onItemInfo) {
    g_itemAdd = onItemAdd;
    g_itemInfo = onItemInfo;
}

#ifdef IMGUI_ENABLE_TEST_ENGINE
// The four symbols ImGui calls when built with IMGUI_ENABLE_TEST_ENGINE.
void ImGuiTestEngineHook_ItemAdd(ImGuiContext* ctx, ImGuiID id, const ImRect& bb, const ImGuiLastItemData*) {
    if (g_itemAdd && id != 0) g_itemAdd(ctx, id, bb);
}

void ImGuiTestEngineHook_ItemInfo(ImGuiContext* ctx, ImGuiID id, const char* label, ImGuiItemStatusFlags) {
    if (g_itemInfo && id != 0 && label) g_itemInfo(ctx, id, label);
}

void ImGuiTestEngineHook_Log(ImGuiContext*, const char*, ...) {}

const char* ImGuiTestEngine_FindItemDebugLabel(ImGuiContext*, ImGuiID) { return nullptr; }
#endif
