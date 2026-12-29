#pragma once
#include <functional>
#include "Common.h"
#include "SceneObject.h"
#include "TerrainRuntime.h"
#include "Camera.h"
#include "Rendering.h"
#include "Render25D/TMOpenGLRenderer.h"
#include "Render25D/TMSceneBuilder.h"
#include "Render25D/TMRenderer.h"
#include "Lighting2D.h"
#include "AssemblageRuntime.h"
#include "ProjectManager.h"
#include "EditorUI.h"
#include "MeshBuilder.h"
#include "MapCarve.h"
#include "ScriptCompiler.h"
#include "ScriptDiagnostics.h"
#include "ScriptHistory.h"
#include "ScriptLanguageService.h"
#include "ScriptRuntime.h"
#include "PhysicsBackendFactory.h"
#include "AudioSystem.h"
#include "EditorSoundThemes.h"
#include "Network/NetworkSession.h"
#include "Network/HttpClient.h"
#include "PackageManager.h"
#include "ModuPak.h"
#include "ManagedScriptRuntime.h"
#include "Profiler.h"
// Set to 1 to re-run the original hierarchy transform pass on a copy every call and report mismatches.
#ifndef MODULARITY_VERIFY_TRANSFORM_CACHE
#define MODULARITY_VERIFY_TRANSFORM_CACHE 0
#endif
#include "SpritesheetFormat.h"
#include "VideoPlayer.h"
#if !MODULARITY_RUNTIME_ONLY
#include "ThirdParty/ImGuiColorTextEdit/TextEditor.h"
#include "Nebula/NebulaLightmap.h"
#include "VersionControl.h"
#include "ModuNet/ModuNetClient.h"
#include "EditorMatugenTheme.h"
#include "EditorWindows/VREditorWorkspace.h"
#endif
#include "Vulkan/VulkanRenderer.h"
#include "XR/XRSystem.h"
#include "EngineMaterialIO.h"
#include "../include/Window/Window.h"
#include <array>
#include <unordered_map>
#include <random>
#include <unordered_set>
#include <atomic>
#include <deque>
#include <future>
#include <memory>
#include <mutex>
#include <thread>
#include <cstdint>
#include "RigSetupTransfer.h"
#include "MaterialMerge.h"
#include "World/WorldStreamer.h"

void window_size_callback(GLFWwindow* window, int width, int height);
fs::path resolveScriptsConfigPath(const Project& project);

struct PixelSpriteLayerState {
    std::string name = "Layer_0";
    bool visible = true;
    std::vector<unsigned char> pixels;
};

enum class ViewportDisplayMode {
    Stretch = 0,
    Fit = 1,
    Fill = 2,
    IntegerScale = 3
};

enum class ViewportToolbarCorner {
    BottomLeft = 0,
    BottomRight = 1,
    TopLeft = 2,
    TopRight = 3
};

enum class SpriteSheetImportTarget {
    UIImage = 0,
    Sprite25D = 1,
    Sprite2D = 2
};

enum class ScriptScaffoldKind {
    ModuCpp = 0,
    Cpp = 1,
    C = 2,
    CSharp = 3,
    ModuMako = 4
};

class Engine {
    friend void window_size_callback(GLFWwindow* window, int width, int height);
    friend struct ModuNetSceneSyncAccess;  // EditorWindows/ModuNetSceneSync.cpp
    friend struct ModuNetFileSyncAccess;   // EditorWindows/ModuNetFileSync.cpp
private:
    ScreenBorderSystem screenBorder;
    Window window;
    GLFWwindow* editorWindow = nullptr;
    Modularity::GraphicsBackend graphicsBackend = Modularity::GraphicsBackend::OpenGL;
    Renderer renderer;
    enum class OverlayPostFxKind {
        FullRegion = 0,
        BandBegin = 1,
        BandEnd = 2
    };
    struct OverlayPostFxRequest {
        Engine* engine = nullptr;
        Camera camera;
        ImVec2 min = ImVec2(0.0f, 0.0f);
        ImVec2 max = ImVec2(0.0f, 0.0f);
        bool allowHistory = false;
        OverlayPostFxKind kind = OverlayPostFxKind::FullRegion;
    };
    std::deque<OverlayPostFxRequest> overlayPostFxRequests;
    static void applyOverlayPostFxCallback(const ImDrawList* parentList,
                                           const ImDrawCmd* command);
    void queueOverlayPostFx(ImDrawList* drawList, const Camera& effectCamera,
                            const ImVec2& min, const ImVec2& max,
                            bool allowHistory,
                            OverlayPostFxKind kind = OverlayPostFxKind::FullRegion);
    Modularity::Render25D::TMRenderer tmRenderer;
    Modularity::Render25D::TMOpenGLRenderer tmOpenGLRenderer;
    Modularity::Render25D::TMSceneBuilder tmSceneBuilder;
    Lighting2DRenderer lighting2DRenderer;
    std::unique_ptr<Modularity::VulkanRenderer> vulkanRenderer;
    Modularity::XR::XRSystem xrSystem;
    bool xrStartupAttempted = false;
    std::string xrStartupError;
    bool xrFrameSubmitted = false;
    Camera camera;
    ViewportController viewportController;
    float deltaTime = 0.0f;
    float gameDeltaTime = 0.0f;
    float gameTimeScale = 1.0f;
    static constexpr float kMinGameTimeScale = 0.0f;
    static constexpr float kMaxGameTimeScale = 8.0f;
    float lastFrame = 0.0f;
    // Unclamped wall-clock interval of the last frame in ms (deltaTime is clamped to 1/30 s).
    float lastFrameWallMs = 0.0f;
    bool renderSuspended = false;
    bool renderResumeLogPending = false;
    void logWindowLifecycle(const char* event, bool iconified, int fbWidth, int fbHeight) const;
    bool cursorLocked = false; // true only while holding right mouse for freelook
    double viewportMoveSpeedHudTime = -1000.0;
    float viewportMoveSpeedHudValue = 5.0f;
    bool viewportFocusActive = false;
    double viewportFocusStartTime = 0.0;
    double viewportFocusDuration = 0.55;
    glm::vec3 viewportFocusStartPosition = glm::vec3(0.0f);
    glm::vec3 viewportFocusTargetPosition = glm::vec3(0.0f);
    glm::vec3 viewportFocusStartFront = glm::vec3(0.0f, 0.0f, -1.0f);
    glm::vec3 viewportFocusTargetFront = glm::vec3(0.0f, 0.0f, -1.0f);
    int viewportWidth = 800;
    int viewportHeight = 600;
    int gizmoDragObjectId = -1;
    // Terrain sculpt / paint tool (EditorWindows/TerrainEditorTools.cpp). Live while a Terrain object
    // is selected and terrainBrushEnabled is on; the Inspector's Terrain section edits the settings.
    // Declared in every build because InspectorWindow.cpp / ViewportWindows.cpp compile into the player
    // too; there the functions are inert stubs (the editor tool is compiled out).
    bool terrainBrushEnabled = false;
    TerrainRuntime::BrushParams terrainBrush;
    bool terrainFlattenFixed = false;            // Flatten to terrainBrush.flattenHeight instead of the stroke's first height
    bool terrainStrokeActive = false;
    int terrainStrokeObjectId = -1;
    bool terrainStrokeFirstStamp = true;
    double terrainStrokeNextStamp = 0.0;
    bool terrainBrushHasHit = false;             // the cursor is over the selected terrain
    glm::vec3 terrainBrushHitWorld = glm::vec3(0.0f);
    // The selected terrain when the brush is armed (edit mode, enabled terrain with data), else null.
    SceneObject* terrainBrushTarget();
    // Per-frame viewport half of the brush: ring cursor, stroke start/continue/end, hotkeys.
    // `leftClickConsumed` is set while the brush owns the left mouse button (no picking, no gizmo).
    void updateTerrainBrush(const glm::mat4& view, const glm::mat4& proj, const ImVec2& imageMin,
                            const ImVec2& imageMax, bool mouseOverImage, bool& leftClickConsumed);
    void endTerrainStroke();
    struct GizmoDragTransform {
        glm::vec3 position = glm::vec3(0.0f);
        glm::vec3 rotation = glm::vec3(0.0f);
        glm::vec3 scale = glm::vec3(1.0f);
    };
    std::unordered_map<int, GizmoDragTransform> gizmoDragStartTransforms;
    std::unordered_map<int, GizmoDragTransform> gizmoDragLastAppliedTransforms;
    glm::mat4 gizmoDragStartModel = glm::mat4(1.0f);
    glm::vec3 gizmoDragPivotShift = glm::vec3(0.0f);
    glm::mat4 gizmoDragLiveModel = glm::mat4(1.0f);
    bool gizmoDragActive = false;
    bool worldUiGizmoHistoryCaptured = false;
    bool gameUiGizmoHistoryCaptured = false;
    struct UiRectGizmoSnapshot {
        int objectId = -1;
        glm::vec2 position = glm::vec2(0.0f);
        glm::vec2 size = glm::vec2(0.0f);
        float rotation = 0.0f;
        ImVec2 rectMin = ImVec2(0.0f, 0.0f);
        ImVec2 rectMax = ImVec2(0.0f, 0.0f);
        float textScale = 1.0f;
        float fontSize = 0.0f;
    };
    ImGuizmo::OPERATION worldUiRectGizmoOperation = ImGuizmo::TRANSLATE;
    glm::mat4 worldUiRectGizmoModel = glm::mat4(1.0f);
    std::vector<UiRectGizmoSnapshot> worldUiRectGizmoSnapshots;
    ImVec2 worldUiRectGizmoStartMouse = ImVec2(0.0f, 0.0f);
    ImGuizmo::OPERATION gameUiRectGizmoOperation = ImGuizmo::TRANSLATE;
    glm::mat4 gameUiRectGizmoModel = glm::mat4(1.0f);
    std::vector<UiRectGizmoSnapshot> gameUiRectGizmoSnapshots;
    ImVec2 gameUiRectGizmoStartMouse = ImVec2(0.0f, 0.0f);
    // Standalone material inspection cache
    std::string inspectedMaterialPath;
    MaterialProperties inspectedMaterial;
    std::string inspectedAlbedo;
    std::string inspectedOverlay;
    std::string inspectedNormal;
    std::string inspectedMetallicRoughness;
    std::string inspectedMetallicMap;
    std::string inspectedRoughnessMap;
    std::string inspectedOpacityMap;
    std::string inspectedEmissive;
    std::string inspectedOcclusion;
    std::string inspectedHeight;
    std::string inspectedShaderPack;
    std::string inspectedVertShader;
    std::string inspectedFragShader;
    bool inspectedUseOverlay = false;
    bool inspectedMaterialValid = false;
    bool materialColorSamplerActive = false;
    bool materialColorSamplerAwaitMouseRelease = false;
    bool materialColorSamplerHasResult = false;
    std::string materialColorSamplerTargetId;
    glm::vec4 materialColorSamplerResult = glm::vec4(1.0f);
    struct AssemblageCellDelta {
        int layerId = -1;
        int cellX = 0;
        int cellY = 0;
        uint32_t before = 0;
        uint32_t after = 0;
    };
    struct AssemblageEditRecord {
        std::string assetPath;
        std::string label;
        std::vector<AssemblageCellDelta> cells;
    };
    struct SceneSnapshot {
        enum class Kind { Scene = 0, AssemblageCells = 1, Selection = 2 };
        Kind kind = Kind::Scene;
        AssemblageEditRecord assemblageEdit;
        std::vector<SceneObject> objects;
        std::vector<int> selectedIds;
        int primaryId = -1;
        int rangeAnchorId = -1;
        int nextId = 0;
        bool meshEditMode = false;
        bool meshEditLoaded = false;
        bool meshEditDirty = false;
        bool meshEditExtrudeMode = false;
        bool meshEditAutoUV = true;
        bool meshEditTriangleSelection = false;
        int meshEditAutoObjectId = -1;
        std::string meshEditPath;
        RawMeshAsset meshEditAsset;
        std::vector<int> meshEditSelectedVertices;
        std::vector<int> meshEditSelectedEdges;
        std::vector<int> meshEditSelectedFaces;
        int meshEditActiveMaterialSlot = 0;
        int meshEditSelectionMode = 0;
    };
    struct PlayModeSnapshot {
        SceneSnapshot scene;
        bool hadUnsavedChanges = false;
        bool valid = false;
    };
    std::vector<SceneSnapshot> sceneHistory;
    size_t historyIndex = 0; // Number of applied edits, also the next redo slot.
    bool canUndo() const { return historyIndex > 0; }
    bool canRedo() const { return historyIndex < sceneHistory.size(); }
    void clearSceneHistory() { sceneHistory.clear(); historyIndex = 0; }
    void stepSceneHistory(bool forward);
    PlayModeSnapshot playModeSnapshot;

    std::vector<SceneObject> sceneObjects;
    std::unordered_map<int, std::unique_ptr<VideoPlayer>> videoPlayers;
    std::unordered_map<int, std::string> videoLoadFailedPaths;
    std::unordered_set<int> videoActiveIdsScratch; // syncVideoPlayers per-frame scratch
    std::unordered_map<int, size_t> sceneObjectIndexById;
    const SceneObject* sceneObjectIndexData = nullptr;
    size_t sceneObjectIndexCount = 0;
    uint64_t sceneObjectIndexVerifiedFrame = std::numeric_limits<uint64_t>::max();
    // Bumped whenever sceneObjectIndexById is rebuilt; keys the hierarchy traversal cache.
    uint64_t sceneObjectIndexGeneration = 0;
    // updateHierarchyWorldTransforms scratch. The traversal order depends only on ids, parent
    // links, child lists and the index map, so it is rebuilt only when one of those changes.
    struct HierarchyTransformSlot {
        uint32_t objIndex = 0;
        int32_t parentSlot = -1;
    };
    struct HierarchyTransformWorld {
        glm::vec3 pos;
        glm::quat rot;
        glm::vec3 scale;
        bool childEnabled = true;
        // This node or an ancestor can move its subtree at runtime (see hierarchyMovingAncestor).
        bool childMoving = false;
    };
    // Pure-function memo: exact input bits -> exact output bits, so it never needs invalidating.
    struct HierarchyTransformMemo {
        float key[22];
        float out[13];
        float eulerKey[3];
        glm::quat eulerQuat;
        uint8_t kind = 0;
        bool eulerValid = false;
    };
    struct HierarchyTransformBuildFrame {
        uint32_t objIndex = 0;
        uint32_t cursor = 0;
        int32_t slot = -1;
    };
    std::vector<int> hierarchyTopoIds;
    std::vector<int> hierarchyTopoParentIds;
    std::vector<int> hierarchyTopoChildIds;
    std::vector<uint32_t> hierarchyTopoChildOffsets;
    std::vector<HierarchyTransformSlot> hierarchyTransformOrder;
    std::vector<HierarchyTransformWorld> hierarchyTransformWorld;
    std::vector<HierarchyTransformMemo> hierarchyTransformMemo;
    std::vector<uint8_t> hierarchyTransformVisitState;
    std::vector<HierarchyTransformBuildFrame> hierarchyTransformBuildStack;
    uint64_t hierarchyTopoIndexGeneration = std::numeric_limits<uint64_t>::max();
    bool hierarchyTopoValid = false;
    bool hierarchyTopoHasLinks = false;
    struct RuntimeScriptBinding {
        int objectId = -1;
        size_t scriptIndex = 0;
    };
    std::vector<RuntimeScriptBinding> runtimeScriptBindings;
    std::vector<PhysicsCollisionEvent> physicsCollisionEvents;
    // The event OnCollide* scripts are being called for; its point outlives the contact itself.
    PhysicsCollisionEvent dispatchedCollision;
    uint64_t runtimeScriptBindingsVersion = 1;
    uint64_t runtimeScriptBindingsCachedVersion = 0;
    int selectedObjectId = -1; // primary selection (last)
    std::vector<int> selectedObjectIds; // multi-select
    std::vector<int> hierarchyVisibleOrder;
    int hierarchyRangeAnchorId = -1;
    bool fileBrowserPanelFocused = false;
    std::vector<SceneObject> objectClipboard;
    int nextObjectId = 0;

    // Gizmo state
    ImGuizmo::OPERATION mCurrentGizmoOperation = ImGuizmo::TRANSLATE;
    ImGuizmo::MODE mCurrentGizmoMode = ImGuizmo::LOCAL;
    bool useSnap = false;
    float snapValue[3] = { 0.5f, 0.5f, 0.5f };
    float rotationSnapValue = 15.0f;

    FileBrowser fileBrowser;
    bool viewportFullscreen = false;
    bool showHierarchy = true;
    bool showInspector = true;
    bool showFileBrowser = true;
    bool showConsole = true;
    bool consolePanelExpanded = false;
    bool showProjectBrowser = true;  // Now merged into file browser
    bool projectSettingsCompactSidebar = false; // false: named sidebar; true: top icon tabs
    bool projectSettingsTwoColumns = false;
    int projectSettingsVisibilityMode = 0; // Simple / Advanced / Developer
    bool showRegistryPackagesWindow = false;
    bool showModularityDoctorWindow = false;
    bool showVersionControlWindow = false;
    bool showParlexWindow = false;
    bool showModuNetWindow = false;
    bool showMeshBuilder = false;
    bool showBuildSettings = false;
    bool showStyleEditor = false;
    bool showGameProfilerWindow = false;
    bool showScriptingWindow = false;
    bool showModuPakExportDialog = false;
    bool showModuPakImportDialog = false;
    bool showModuObjExportDialog = false;
    bool showModuObjImportDialog = false;
    bool firstFrame = true;
    bool playerMode = false;
    bool autoStartRequested = false;
    bool autoStartPlayerMode = false;
    bool deferInspectorRefresh = false;
    std::string startupProjectPath;
    std::string autoStartBundlePath;
    // How the packaged bundle is consumed: "extract" (unpack to a cache dir, the default and only
    // v1 option) or "mount" (read assets in place out of the single file, data.win style).
    std::string autoStartBundleMode = "extract";
    bool autoStartVerifyIntegrity = false;
    std::string autoStartProjectPath;
    std::string autoStartSceneName;
    struct ConsoleEntry {
        std::string timestamp;
        std::string message;
        ConsoleMessageType type = ConsoleMessageType::Info;
    };
    std::vector<ConsoleEntry> consoleLog;
    std::string latestErrorMessage;
    std::string latestErrorTimestamp;
    int draggedObjectId = -1;

    ProjectManager projectManager;
    PackageManager packageManager;
    bool showLauncher = true;
    bool launcherIntroStarted = false;
    bool launcherIntroFinished = false;
    bool launcherIntroSoundPlayed = false;
    double launcherIntroStartTime = 0.0;
    bool launcherTransitionActive = false;
    bool launcherTransitionPendingHide = false;
    double launcherTransitionStartTime = 0.0;
    ImVec2 launcherTransitionFocus = ImVec2(0.0f, 0.0f);
    std::string launcherLoadingPreviewPath;
    std::string launcherTransitionProjectName;
    bool launcherWindSoundActive = false;
    bool termsPopupOpened = false;
    enum class LegacySceneSaveChoice {
        Ask = 0,
        KeepLegacy = 1,
        SaveModular = 2
    };
    enum class PlayModeSaveChoice {
        Ask = 0,
        SaveAnyway = 1,
        ExitPlayMode = 2
    };
    enum class PendingScenePostAction {
        None = 0,
        LoadScene = 1,
        CreateNewScene = 2,
        CloseProject = 3
    };
    struct PendingSceneSaveRequest {
        bool active = false;
        std::string destinationSceneName;
        PendingScenePostAction postAction = PendingScenePostAction::None;
        std::string postActionPayload;
        bool allowLegacyUpgradePrompt = true;
    };
    SceneSerializer::Metadata currentSceneSerialization;
    LegacySceneSaveChoice legacySceneSaveChoice = LegacySceneSaveChoice::SaveModular;
    PlayModeSaveChoice playModeSaveChoice = PlayModeSaveChoice::Ask;
    PendingSceneSaveRequest pendingSceneSaveRequest;
    bool showLegacySceneLayoutDialog = false;
    bool legacySceneLayoutDialogOpened = false;
    bool showPlayModeSaveDialog = false;
    bool playModeSaveDialogOpened = false;
    bool playModeSaveDontAskAgain = false;
    bool showNewSceneDialog = false;
    bool showSaveSceneAsDialog = false;
    char newSceneName[128] = "";
    char saveSceneAsName[128] = "";
    struct ScriptEditorWindowEntry {
        fs::path binaryPath;
        std::string label;
        bool open = false;
    };
    std::vector<ScriptEditorWindowEntry> scriptEditorWindows;
    bool scriptEditorWindowsDirty = true;
    bool rendererInitialized = false;
    bool vulkanRendererInitialized = false;
    bool vulkanMaterialFeatureWarningShown = false;

    bool showImportOBJDialog = false;
    bool showImportModelDialog = false;  // For Assimp models
    bool showImportSpriteSheetDialog = false;
    std::string pendingOBJPath;
    std::string pendingModelPath;  // For Assimp models
    std::string pendingSpriteSheetPath;
    char importOBJName[128] = "";
    char importModelName[128] = "";  // For Assimp models
    char importSpriteSheetName[128] = "";
    int importSpriteSheetColumns = 4;
    int importSpriteSheetRows = 4;
    float importSpriteSheetFps = 12.0f;
    SpriteSheetImportTarget importSpriteSheetTarget = SpriteSheetImportTarget::Sprite2D;

    char fileBrowserSearch[256] = "";
    float fileBrowserIconScale = 1.0f;  // 0.5 to 2.0 range
    float fileBrowserSidebarWidth = 220.0f;
    bool showFileBrowserSidebar = true;
    std::vector<fs::path> fileBrowserFavorites;
    struct ExternalFileDropEvent {
        fs::path path;
        double mouseX = 0.0;
        double mouseY = 0.0;
    };
    std::vector<ExternalFileDropEvent> pendingExternalFileDrops;
    std::string uiStylePresetName = "Current";
    enum class UIAnimationMode {
        Off = 0,
        Snappy = 1,
        Fluid = 2
    };
    enum class WorkspaceMode {
        Default = 0,
        Animation = 1,
        Scripting = 2
    };
    EditorChromeScale uiChromeScale = EditorChromeScale::Default;
    static constexpr int kWorkspaceLayoutVersion = 2;
    UIAnimationMode uiAnimationMode = UIAnimationMode::Fluid;
    WorkspaceMode currentWorkspace = WorkspaceMode::Default;
    int loadedWorkspaceLayoutVersion = 0;
    std::array<bool, 3> workspaceTabVisible = { true, true, true };
    bool workspaceLayoutDirty = false;
    bool pendingWorkspaceReload = false;
    bool workspaceLayoutSavePending = false;
    bool workspaceLayoutAutoRepairPending = false;
    bool workspaceLayoutSettlingFrame = false;
    double workspaceLayoutStabilizeUntil = 0.0;
    double workspaceSwitchLockUntil = 0.0;
    fs::path pendingWorkspaceIniPath;
    ImGuiID mainDockspaceId = 0;
    bool editorSettingsDirty = false;
    bool windowsDisclaimerPopupOpened = false;
    bool lowSpecBenchmarkPopupOpened = false;
    // Ctrl+T+L on the launcher previews the prompt on machines that never trip the detector.
    bool lowSpecBenchmarkPopupForced = false;
    bool androidStorageAccessPopupOpened = false;
    bool moduCppNvimWarningChecked = false;
    bool moduCppNvimWarningDetected = false;
    bool moduCppNvimWarningPopupOpened = false;
    bool showModuCppNvimRemovalSteps = false;
    bool moduCppNvimRemovalStepsOpened = false;
    bool showEnvironmentWindow = true;
    bool showCameraWindow = true;
    bool showAnimationWindow = false;
    bool showAIPathfindingWindow = false;
    bool showPixelSpriteEditorWindow = false;
    bool showVisualScriptingWindow = false;
    bool showSectorMapWindow = false;
    bool showMaterialMergeWindow = false;
    bool showLightmappingWindow = false;
    bool showXRPreviewWindow = false;
    std::string blenderExecutableOverride;
    struct XRPreviewState {
        int presetIndex = 1;
        int customWidth = 1600;
        int customHeight = 1600;
        float renderScale = 1.0f;
        float ipdMm = 63.0f;
        float fovDegrees = 96.0f;
        float targetHz = 90.0f;
        bool rendering = true;
        unsigned int eyeTexture[2] = {0, 0};
        double eyeGpuMs[2] = {-1.0, -1.0};
        int eyeBatches[2] = {0, 0};
        int eyeMeshes[2] = {0, 0};
    };
    XRPreviewState xrPreview;
#if !MODULARITY_RUNTIME_ONLY
    struct LightmappingWindowState {
        int activeTab = 1;
        int requestedTab = -1;
        Nebula::LightmapSettings settings;
        std::unordered_set<int> excludedObjectIds;
        bool bakeSelectedOnly = false;
        unsigned int previewTexture = 0;
        int previewWidth = 0;
        int previewHeight = 0;
        float previewExposure = 1.0f;
        bool previewDirty = false;
        std::string lastBakeSummary;
        std::string lastBakeError;
        double lastBakeSeconds = 0.0;
        double bakeStartTime = 0.0;
        size_t lastBakeTriangles = 0;
        std::string pendingOutputPath;
        double statsRefreshTime = -1.0;
        size_t statsMeshCount = 0;
        size_t statsTriangleCount = 0;
        float statsSurfaceArea = 0.0f;
        glm::vec3 statsBoundsMin = glm::vec3(0.0f);
        glm::vec3 statsBoundsMax = glm::vec3(0.0f);
    };
    LightmappingWindowState lightmapping;
#endif
    char registryPackageSearch[256] = "";
    std::string registryPackageSelectedId;
    int registryPackageView = 0;
    int registryPackageSubsystemFilter = 0;
    int registryPackageTypeFilter = 0;
    int registryPackageSort = 0;
    bool registryPackageLastActionSucceeded = true;
    std::string registryPackageFeedback;
    char moduPakPackageName[128] = "";
    char moduPakAuthorName[128] = "";
    char moduPakDescription[512] = "";
    char moduPakVersion[32] = "1.0.0";
    char moduPakOutputPath[512] = "";
    char moduPakAddPath[512] = "";
    char moduPakSearch[128] = "";
    bool moduPakRecursiveFolders = true;
    std::vector<fs::path> moduPakExportInputs;
    std::vector<uint8_t> moduPakExportSelections;
    char moduPakImportPath[512] = "";
    std::vector<ModuPakFileEntry> moduPakImportEntries;
    ModuPakManifest moduPakImportManifest;
    std::string moduPakImportFeedback;
    char moduObjName[128] = "";
    char moduObjAuthor[128] = "";
    char moduObjDescription[512] = "";
    char moduObjVersion[32] = "1.0.0";
    char moduObjOutputPath[512] = "";
    char moduObjImportPath[512] = "";
    bool pixelSpriteOpenImagePopupOpen = false;
    bool pixelSpriteOpenImagePopupTrigger = false;
    FileBrowser pixelSpriteOpenImageBrowser;
    char pixelSpriteOpenImageSearch[256] = "";
    int animationTargetId = -1;
    std::vector<int> animationEditTargetIds;
    bool animationApplyToSelection = true;
    int animationSelectedKey = -1;
    int animationSelectedEvent = -1;
    bool animationLogEvents = false;
    bool animationRecordMode = false;
    float animationCurrentTime = 0.0f;
    bool animationIsPlaying = false;
    float animationLastAppliedTime = -1.0f;
    struct AIPathBakeSettings {
        float cellSize = 0.75f;
        float obstaclePadding = 0.2f;
        bool allowDiagonal = true;
        bool autoRebake = false;
        int maxGridResolution = 512;
    };
    struct AIOffMeshLinkBaked {
        int sourceId = -1;
        int fromCell = -1;
        int toCell = -1;
        glm::vec3 startPoint = glm::vec3(0.0f);
        glm::vec3 endPoint = glm::vec3(0.0f);
        bool bidirectional = true;
        float cost = 1.0f;
    };
    struct AIPathGrid {
        bool baked = false;
        glm::vec2 origin = glm::vec2(0.0f);
        int width = 0;
        int height = 0;
        float cellSize = 1.0f;
        std::vector<uint8_t> walkable;
        std::vector<float> cellCost;     // per-cell traversal multiplier (1.0 default)
        std::vector<float> groundTop;    // per-cell ground Y (FLT_MAX if unknown)
        std::vector<int> sourceGroundIds;
        std::vector<int> sourceObstacleIds;
        std::vector<AIOffMeshLinkBaked> links;
    };
    struct AIAgentRuntimeState {
        std::vector<glm::vec3> path;
        int nextIndex = 0;
        float repathTimer = 0.0f;
        glm::vec3 lastGoal = glm::vec3(0.0f);
        bool hasLastGoal = false;
    };
    AIPathBakeSettings aiPathBakeSettings;
    AIPathGrid aiPathGrid;
    std::unordered_map<int, AIAgentRuntimeState> aiAgentRuntimeStates;
    int aiPreviewAgentId = -1;
    int aiPreviewTargetId = -1;
    bool aiPathDrawGrid = true;
    bool aiPathDrawPath = true;
    uint64_t aiPathLastSourceHash = 0;
    bool hierarchyShowTexturePreview = true;
    bool audioPreviewLoop = false;
    bool audioPreviewAutoPlay = false;
    float audioPreviewVolume = 1.0f;
    float audioPreviewBaseVolume = 1.0f;
    bool videoAssetPreviewLoop = false;
    std::unique_ptr<VideoPlayer> videoAssetPreviewPlayer;
    std::string videoAssetPreviewPath;
    enum class EditorFeedbackSoundCategory {
        Click = 0,
        Error = 1,
        Other = 2,
        Boot = 3,
        // Interface sounds the widgets report themselves (see flushWidgetFeedbackSounds).
        Button = 4,
        Toggle = 5,
        Slide = 6,
        Transition = 7,
        Hover = 8
    };
    bool feedbackSoundsEnabled = true;
    bool feedbackClickSoundsEnabled = true;
    bool feedbackErrorSoundsEnabled = true;
    bool feedbackOtherSoundsEnabled = true;
    bool feedbackButtonSoundsEnabled = true;
    bool feedbackToggleSoundsEnabled = true;
    bool feedbackSlideSoundsEnabled = true;
    bool feedbackTransitionSoundsEnabled = true;
    bool feedbackHoverSoundsEnabled = true;
    float feedbackSoundVolume = 0.5f;  // UI volume: scales every themed sound (not the boot or crash sounds)
    // UI sounds are requested by cue; the active theme (a user preference, never per project)
    // decides the file. See EditorSoundThemes.h.
    using EditorSoundCue = Modularity::EditorSounds::Cue;
    Modularity::EditorSounds::ThemeLibrary editorSoundThemes;
    // ModuGUI reports widget interactions as they happen (ImGuiWidgetFeedback). They are only
    // collected here; flushWidgetFeedbackSounds() turns a frame's worth into at most one sound.
    std::array<bool, ImGuiWidgetFeedback_COUNT> pendingWidgetFeedback{};
    double explicitFeedbackCueTime = -1.0;  // glfwGetTime() a call-site cue (compile, dialog...) last played
    std::array<double, static_cast<size_t>(Modularity::EditorSounds::Cue::Count)> lastCueTime{};
    enum class AudioPreviewContext {
        None = 0,
        AssetBrowser,
        AudioSourceComponent
    };
    AudioPreviewContext audioPreviewContext = AudioPreviewContext::None;
    std::string audioPreviewSelectedPath;
    bool isPlaying = false;
    bool isPaused = false;
    bool showViewOutput = true;
    bool showSceneGizmos = true;
    bool gizmoShowCameraOverlays = true;
    bool gizmoShowCameraFrustumLabels = true;
    bool gizmoShowLightOverlays = true;
    bool gizmoShowLightIntensityLabels = true;
    bool gizmoShowInvariableLocks = true;
    bool showViewportHintOverlay = true;
    bool showLight2DStatsOverlay = true;
    bool gizmoShowLight2DBounds = true;
    bool gizmoShowLight2DShapes = true;
    bool gizmoShowShadowCaster2DBounds = true;
    float sceneGizmoIconScale = 1.0f;
    float sceneGizmoOverlayScale = 1.0f;
    SceneRenderMode sceneViewportRenderMode = SceneRenderMode::Normal;
    struct PlayerControllerGroundProbeDebug {
        int playerId = -1;
        glm::vec3 rayStart = glm::vec3(0.0f);
        glm::vec3 rayEnd = glm::vec3(0.0f);
        glm::vec3 hitPos = glm::vec3(0.0f);
        bool hasHit = false;
    };
    struct PlayerControllerRuntimeState {
        glm::vec2 localVelocity = glm::vec2(0.0f);
        glm::vec3 slideVelocity = glm::vec3(0.0f);
        glm::vec3 lastGroundHitPos = glm::vec3(0.0f);
        bool hasGroundSample = false;

        float bobPhase = 0.0f;
        float gaitSpeed = 0.0f;
        float footPhase = 0.25f;
        int lastFootstepClip = -1;
        float idleWeight = 1.0f;
        float idlePhase = 0.0f;
        glm::vec2 lookSwayOffset = glm::vec2(0.0f);
        glm::vec2 lookSwayVelocity = glm::vec2(0.0f);
        glm::vec2 attachedSwayOffset = glm::vec2(0.0f);
        glm::vec2 attachedSwayVelocity = glm::vec2(0.0f);
        float roll = 0.0f;
        float landingDip = 0.0f;
        float landingDipVelocity = 0.0f;
        float previousYaw = 0.0f;
        bool hasPreviousYaw = false;
        bool wasGrounded = true;
        float jumpCrouch = 0.0f;

        glm::vec2 pendingLook = glm::vec2(0.0f);
        float jumpCharge = 0.0f;
        bool jumpCharging = false;

        // Authored local transform of each child the view motion moves, restored when it stops.
        struct AttachedChildBase {
            glm::vec3 localPosition = glm::vec3(0.0f);
            glm::vec3 localRotation = glm::vec3(0.0f);
            bool movedPosition = false;
        };
        std::unordered_map<int, AttachedChildBase> attachedBase;
        float heldAirLift = 0.0f;
        float heldDip = 0.0f;
        float heldDipVelocity = 0.0f;
        float heldTilt = 0.0f;
        float heldTiltVelocity = 0.0f;
    };
    PlayerControllerGroundProbeDebug playerControllerGroundProbeDebug;
    std::unordered_map<int, PlayerControllerRuntimeState> playerControllerRuntimeStates;
    int playerViewMotionCameraId = -1;
    glm::vec3 playerViewMotionOffset = glm::vec3(0.0f);
    bool showViewport = true;
    bool showGameViewport = true;
    int previewCameraId = -1;
    bool gameViewCursorLocked = false;
    bool gameViewportFocused = false;
    double gameViewNextRefreshTime = 0.0;    // edit mode only: when the Game view renders again
    GLFWwindow* sceneViewportCursorWindow = nullptr;
    GLFWwindow* cursorCaptureWindow = nullptr;
    glm::dvec2 cursorCapturePosition{0.0};
    glm::vec2 cursorCaptureDelta{0.0f};
    // Mouse capture on demand (see requestRuntimeMouseCapture). The last script request,
    // whether an enabled PlayerController is steering, and whether the next stretch of
    // wanting capture may grab the mouse by itself. Disarmed once it grabs, so Escape
    // sticks until the player clicks back in instead of being re-grabbed next frame.
    int runtimeMouseCaptureRequestFrame = -1000;
    double runtimeMouseCaptureRequestTime = -1000.0;
    bool runtimePlayerControllerWantsMouse = false;
    bool runtimeMouseCaptureArmed = true;
    // Custom runtime pointer (setRuntimeCursorImage). The game/player viewport reports
    // each frame whether the mouse is over the game image and which OS window that is in.
    std::string runtimeCursorImagePath;
    glm::vec2 runtimeCursorHotspot = glm::vec2(0.0f);
    float runtimeCursorHeightPx = 32.0f;
    std::unordered_map<std::string, GLFWcursor*> runtimeCursorCache;
    GLFWcursor* runtimeCursorApplied = nullptr;
    GLFWwindow* runtimeCursorAppliedWindow = nullptr;
    bool runtimeCursorOverGame = false;
    GLFWwindow* runtimeCursorGameWindow = nullptr;
    bool runtimeCursorOwnsImGuiFlag = false;
    // Play enter/exit restarts every Particle System (main loop, just before the scripts run).
    bool particlesLastPlaying = false;
    bool scriptServicesLastRunning = false;
    // Left-over time (seconds) not yet consumed by a fixed script tick. Cleared whenever the
    // scripts start or stop running. See ProjectPlayerSettings::scriptTickRate.
    double scriptTickAccumulator = 0.0;
    bool showGameProfiler = true;
    bool revealDebugSectionsAndMenus = false;
    bool uiCanvasPreviewEnabled = true;
    bool showCanvasOverlay = false;
    bool showUIWorldGrid = true;
    bool showSceneGrid3D = false;
    bool pixelGridSnapEnabled = true;
    int pixelGridSnapStep = 1;
    enum class PixelSpriteEditorMode {
        Edit = 0,
        SpriteSheet = 1
    };
    enum class PixelSpriteTool {
        Pencil = 0,
        Eraser = 1,
        Bucket = 2,
        ColorPicker = 3,
        MagicSelect = 4,
        Lasso = 5,
        LineCurve = 6,
        MoveSelectedArea = 7,
        Rectangle = 8,
        RoundedRectangle = 9,
        Circle = 10,
        SelectArea = 11
    };
    enum class PixelSpriteCheckerTheme {
        Light = 0,
        Dark = 1
    };
    struct PixelSpriteDocument {
        fs::path imagePath;
        fs::path sidecarPath;
        std::string name = "Untitled";
        int width = 16;
        int height = 16;
        std::vector<unsigned char> pixels;
        bool dirty = false;
        bool loaded = false;
        bool selectionActive = false;
        glm::ivec2 selectionStart = glm::ivec2(0);
        glm::ivec2 selectionEnd = glm::ivec2(0);
        std::string expectedMinimumModuEngineVersionOrHigher;
        bool strictValidation = false;
        std::vector<glm::ivec4> spriteFrames;
        std::vector<std::string> spriteFrameNames;
        std::vector<glm::vec2> spriteFrameScales;
        std::vector<PixelSpriteLayerState> layers;
        int activeLayer = 0;
        int activeFrame = 0;
    };
    struct PixelSpriteHistoryState {
        std::string label = "Edit";
        int width = 16;
        int height = 16;
        std::vector<unsigned char> pixels;
        bool selectionActive = false;
        glm::ivec2 selectionStart = glm::ivec2(0);
        glm::ivec2 selectionEnd = glm::ivec2(0);
        std::string expectedMinimumModuEngineVersionOrHigher;
        bool strictValidation = false;
        std::vector<glm::ivec4> spriteFrames;
        std::vector<std::string> spriteFrameNames;
        std::vector<glm::vec2> spriteFrameScales;
        std::vector<PixelSpriteLayerState> layers;
        int activeLayer = 0;
        int activeFrame = 0;
    };
    PixelSpriteDocument pixelSpriteDocument;
    std::vector<PixelSpriteHistoryState> pixelSpriteUndoStack;
    std::vector<PixelSpriteHistoryState> pixelSpriteRedoStack;
    PixelSpriteEditorMode pixelSpriteEditorMode = PixelSpriteEditorMode::Edit;
    PixelSpriteTool pixelSpriteTool = PixelSpriteTool::Pencil;
    float pixelSpriteZoom = 18.0f;
    float pixelSpriteTargetZoom = 18.0f;
    ImVec2 pixelSpriteCanvasPan = ImVec2(0.0f, 0.0f);
    ImVec2 pixelSpriteCanvasTargetPan = ImVec2(0.0f, 0.0f);
    bool pixelSpriteCanvasStateInitialized = false;
    bool pixelSpriteCanvasCenterPending = false;
    glm::vec4 pixelSpritePrimaryColor = glm::vec4(0.12f, 0.12f, 0.12f, 1.0f);
    glm::vec4 pixelSpriteSecondaryColor = glm::vec4(0.0f, 0.0f, 0.0f, 0.0f);
    std::vector<glm::vec4> pixelSpriteRecentColors;
    int pixelSpriteBrushSize = 1;
    bool pixelSpriteShowGrid = true;
    bool pixelSpritePixelPerfect = true;
    PixelSpriteCheckerTheme pixelSpriteCheckerTheme = PixelSpriteCheckerTheme::Light;
    bool pixelSpriteRightPanelCollapsed = false;
    bool pixelSpriteFloatingSelectionActive = false;
    std::vector<unsigned char> pixelSpriteFloatingSelectionPixels;
    glm::ivec2 pixelSpriteFloatingSelectionSize = glm::ivec2(0);
    glm::ivec2 pixelSpriteFloatingSelectionPosition = glm::ivec2(0);
    int pixelSpriteFloatingSelectionLayer = -1;
    int gameViewportResolutionIndex = 0;
    int gameViewportCustomWidth = 1920;
    int gameViewportCustomHeight = 1080;
    float gameViewportZoom = 1.0f;
    bool gameViewportAutoFit = true;
    int sceneViewportRenderWidth = 1600;
    int sceneViewportRenderHeight = 900;
    ViewportDisplayMode sceneViewportDisplayMode = ViewportDisplayMode::Stretch;
    ViewportDisplayMode gameViewportDisplayMode = ViewportDisplayMode::Fit;
    ViewportToolbarCorner sceneViewportToolbarCorner = ViewportToolbarCorner::BottomLeft;
    bool sceneViewportToolbarVertical = false;
    bool showTouchSticks = true;
    float touchStickRadius = 44.0f;
    float touchStickSensitivity = 6.0f;
    bool touchStickInvertY = false;
    bool quickToolsOpen = false;
    bool quickToolsPinned = false;
    bool mobileEditorLayout = true;
    int gameViewportLastRenderWidth = 0;
    int gameViewportLastRenderHeight = 0;
    int activePlayerId = -1;
    MeshBuilder meshBuilder;
    char meshBuilderPath[260] = "";
    char meshBuilderFaceInput[128] = "";
    bool meshEditMode = false;
    bool meshEditLoaded = false;
    bool meshEditDirty = false;
    bool meshEditExtrudeMode = false;
    bool meshEditAutoUV = true;
    bool meshEditTriangleSelection = false;
    int meshEditAutoObjectId = -1;
    std::string meshEditPath;
    RawMeshAsset meshEditAsset;
    std::vector<int> meshEditSelectedVertices;
    std::vector<int> meshEditSelectedEdges; // indices into generated edge list
    std::vector<int> meshEditSelectedFaces; // indices into mesh faces
    int meshEditActiveMaterialSlot = 0;
    float meshEditInsetAmount = 0.2f;
    float meshEditExtrudeAmount = 0.3f;
    float meshEditBevelAmount = 0.1f;
    float meshEditGridSnap = 0.1f;
    float meshEditWeldDistance = 0.001f;
    float meshEditSmoothFactor = 0.5f;
    int meshEditSmoothIterations = 1;
    float meshEditSimilarFaceAngle = 1.0f;
    int meshEditPivotMode = 0;
    bool meshEditProportionalEditing = false;
    float meshEditProportionalRadius = 1.0f;
    float meshEditProportionalFalloff = 2.0f;
    float meshEditUvMoveStep = 0.1f;
    float meshEditUvScaleStep = 1.1f;
    float meshEditUvRotateStep = 15.0f;
    struct UIAnimationState {
        float hover = 0.0f;
        float active = 0.0f;
        float sliderValue = 0.0f;
        float contentExtent = 0.0f;
        float foldOpen = 0.0f;
        bool initialized = false;
    };
    std::unordered_map<int, UIAnimationState> uiAnimationStates;
    std::unordered_map<ImGuiID, UIAnimationState> editorUiAnimationStates;
    ImGuiID inspectorPendingRevealId = 0;
    bool inspectorPendingRevealOpen = false;
    struct UIWorldCamera2D {
        glm::vec2 position = glm::vec2(0.0f);
        float zoom = 100.0f; // pixels per world unit
        glm::vec2 viewportSize = glm::vec2(0.0f);

        glm::vec2 WorldToScreen(const glm::vec2& world) const {
            return glm::vec2(
                (world.x - position.x) * zoom + viewportSize.x * 0.5f,
                (position.y - world.y) * zoom + viewportSize.y * 0.5f
            );
        }

        glm::vec2 ScreenToWorld(const glm::vec2& screen) const {
            return glm::vec2(
                (screen.x - viewportSize.x * 0.5f) / zoom + position.x,
                position.y - (screen.y - viewportSize.y * 0.5f) / zoom
            );
        }
    };
    bool uiWorldMode = false;
    bool uiWorldPanning = false;
    UIWorldCamera2D uiWorldCamera;
    enum class World2DEditMode { Freeform = 0, Assemblage = 1 };
    enum class AssemblageTool {
        Paint = 0,
        Erase = 1,
        Rectangle = 2,
        Fill = 3,
        Line = 4,
        Picker = 5,
        Select = 6
    };
    AssemblageRuntime assemblageRuntime;
    World2DEditMode world2DEditMode = World2DEditMode::Freeform;
    AssemblageTool assemblageTool = AssemblageTool::Paint;
    bool showAssemblageWindow = false;
    int assemblageActiveObjectId = -1;
    int assemblageActiveLayerId = -1;
    uint32_t assemblageActiveTile = 1;
    bool assemblageShowGridOverlay = true;
    bool assemblageRandomVariants = false;
    bool assemblageStrokeActive = false;
    AssemblageEditRecord assemblageStroke;
    bool assemblageDragActive = false;
    glm::ivec2 assemblageDragStart = glm::ivec2(0);
    glm::ivec2 assemblageDragCurrent = glm::ivec2(0);
    bool assemblageHasSelection = false;
    glm::ivec2 assemblageSelectionMin = glm::ivec2(0);
    glm::ivec2 assemblageSelectionMax = glm::ivec2(0);
    struct AssemblageClipboardCell {
        int dx = 0;
        int dy = 0;
        uint32_t cell = 0;
    };
    std::vector<AssemblageClipboardCell> assemblageClipboard;
    glm::ivec2 assemblageClipboardSize = glm::ivec2(0);
    int assemblageTileQuadsLastFrame = 0;
    std::array<Light2DBlendStyleDefinition, 4> light2DBlendStyles = {{
        { "Additive", Light2DBlendMode::Additive, glm::vec4(1.0f), 1.0f },
        { "Multiply", Light2DBlendMode::Multiply, glm::vec4(1.0f), 1.0f },
        { "Subtractive", Light2DBlendMode::Subtractive, glm::vec4(1.0f), 1.0f },
        { "Soft Additive", Light2DBlendMode::Additive, glm::vec4(0.85f, 0.85f, 0.85f, 1.0f), 0.65f }
    }};
    bool light2DCompositorRanLastFrame = false;
    bool light2DLightBufferHadContentLastFrame = false;
    int light2DActiveCountLastFrame = 0;
    int light2DLitSprite2DCountLastFrame = 0;
    int light2DLitWorldImageCountLastFrame = 0;
    Light2DPostFXSettings world2DPostFx;
    std::unordered_map<int, std::string> light2DObjectRoutingReasonsLastFrame;
    bool light2DShapeEditMode = false;
    int light2DShapeEditingObjectId = -1;
    int light2DShapeEditingPointIndex = -1;
    // What one canvas element drew into the target last redraw. Partial
    // redraws compare these per element and repaint only the pixels that
    // changed elements covered before and after.
    struct UiCanvas3DElementRecord {
        int id = -1;
        uint64_t signature = 0;
        bool hasBounds = false;
        // GL framebuffer pixels (origin bottom-left), max exclusive.
        int boundsMinX = 0, boundsMinY = 0, boundsMaxX = 0, boundsMaxY = 0;
    };
    struct UiCanvas3DContext {
        ImGuiContext* context = nullptr;
        bool backendReady = false;
        bool hadInputLastFrame = false;
        uint64_t lastContentSignature = 0;
        uint64_t lastCanvasSignature = 0;
        bool hasRenderedTarget = false;
        std::vector<UiCanvas3DElementRecord> elementRecords;
        // Auto resolution: target scale in eighths of the (capped) Render
        // Target. Grows at once, shrinks only after staying smaller a while.
        int autoResolutionEighths = 8;
        float autoResolutionShrinkSeconds = 0.0f;
    };
    struct UiCanvas3DFrameStats {
        int active = 0;
        int cached = 0;
        int partialRedraws = 0;
        int fullRedraws = 0;
        double redrawnPixels = 0.0;
    };
    UiCanvas3DFrameStats uiCanvas3DStatsLastFrame;
    struct UiCanvas3DInput {
        ImVec2 mousePos = ImVec2(-FLT_MAX, -FLT_MAX);
        bool mouseDown[3] = { false, false, false };
        float mouseWheel = 0.0f;
        bool hasInput = false;
        float hitT = FLT_MAX;
    };
    std::unordered_map<int, UiCanvas3DContext> uiCanvas3DContexts;
    std::unordered_map<int, UiCanvas3DInput> uiCanvas3DInputs;
    int uiKeyboardCanvasId = -1;
    bool consoleWrapText = true;
    enum class MeshEditSelectionMode { Object = 0, Vertex = 1, Edge = 2, Face = 3, UV = 4, Carve = 5 };
    MeshEditSelectionMode meshEditSelectionMode = MeshEditSelectionMode::Object;
    int carveFaceIndex = -1;
    bool carveHasRect = false;
    glm::vec2 carveRectCenter = glm::vec2(0.0f);
    glm::vec2 carveRectSize = glm::vec2(1.2f, 2.2f);
    bool carveDragActive = false;
    glm::vec2 carveDragStartUV = glm::vec2(0.0f);
    bool carveShapeValid = false;
    std::string carveInvalidReason;
    bool carvePreviewDirty = true;
    bool carveCutThrough = true;
    float carveDepth = 0.25f;
    bool carveCreateFrame = false;
    float carveFrameThickness = 0.08f;
    int carveShapeSegments = 0;
    bool carveSnapToGrid = true;
    float carveSurfaceOffset = 0.0f;
    bool carveCreateConnectedSector = false;
    int carveConnectedPreset = 1;
    void resetCarveToolState() {
        carveFaceIndex = -1;
        carveHasRect = false;
        carveDragActive = false;
        carveShapeValid = false;
        carveInvalidReason.clear();
        carvePreviewDirty = true;
    }
    ScriptCompiler scriptCompiler;
    ScriptRuntime scriptRuntime;
    ManagedScriptRuntime managedRuntime;
    std::unique_ptr<IPhysicsBackend> physics = CreatePhysicsBackend("Jolt");
    AudioSystem audio;
    WeatherRuntime weatherRuntime;
    double weatherLastTickTime = 0.0;
    float weatherClock = 0.0f;
    std::mt19937 movementAudioRng{std::random_device{}()};
    struct EditorToastState {
        bool visible = false;
        ConsoleMessageType type = ConsoleMessageType::Info;
        std::string message;
        double startTime = 0.0;
        double holdSeconds = 1.8;
        bool progressMode = false;
        bool sticky = false;
        float progress = 0.0f;
        std::string detail;
    };
    EditorToastState editorToast;
    bool showCompilePopup = false;
    bool compilePopupOpened = false;
    double compilePopupHideTime = 0.0;
    bool compileUiToast = false;
    bool nextCompileFromAuto = false;
    double compileCompletionStart = 0.0;
    bool lastCompileSuccess = false;
    std::string lastCompileStatus;
    std::string lastCompileLog;
    std::vector<Modularity::ScriptDiagnostic> lastCompileDiagnostics;
    float compileProgress = 0.0f;
    std::string compileStage;
    enum class BuildPlatform {
        Windows = 0,
        Linux = 1,
        Android = 2
    };

    static constexpr int kBuildPlatformCount = 3;
    static constexpr const char* kBuildPlatformLabels[kBuildPlatformCount] = {
        "Windows",
        "Linux",
        "Android (Experimental)"
    };
    static constexpr const char* kBuildPlatformSerializedNames[kBuildPlatformCount] = {
        "Windows",
        "Linux",
        "Android"
    };
    static constexpr bool kBuildPlatformExperimental[kBuildPlatformCount] = {
        false,
        false,
        true
    };

    struct BuildArchitectureInfo {
        const char* label;
        const char* serializedName;
    };
    static constexpr int kDesktopArchitectureCount = 2;
    static constexpr BuildArchitectureInfo kDesktopArchitectures[kDesktopArchitectureCount] = {
        {"x86_64", "x86_64"},
        {"x86",    "x86"},
    };
    static constexpr int kAndroidArchitectureCount = 2;
    static constexpr BuildArchitectureInfo kAndroidArchitectures[kAndroidArchitectureCount] = {
        {"arm64-v8a",   "arm64-v8a"},
        {"armeabi-v7a", "armeabi-v7a"},
    };

    static int buildPlatformIndex(BuildPlatform p) {
        int idx = static_cast<int>(p);
        if (idx < 0 || idx >= kBuildPlatformCount) idx = 0;
        return idx;
    }
    static BuildPlatform buildPlatformFromIndex(int index) {
        if (index < 0 || index >= kBuildPlatformCount) index = 0;
        return static_cast<BuildPlatform>(index);
    }
    static const char* buildPlatformLabel(BuildPlatform p) {
        return kBuildPlatformLabels[buildPlatformIndex(p)];
    }
    static const char* buildPlatformSerializedName(BuildPlatform p) {
        return kBuildPlatformSerializedNames[buildPlatformIndex(p)];
    }
    static bool buildPlatformIsExperimental(BuildPlatform p) {
        return kBuildPlatformExperimental[buildPlatformIndex(p)];
    }
    static BuildPlatform buildPlatformFromSerializedName(const std::string& name, BuildPlatform fallback) {
        for (int i = 0; i < kBuildPlatformCount; ++i) {
            if (name == kBuildPlatformSerializedNames[i]) return static_cast<BuildPlatform>(i);
        }
        return fallback;
    }
    static const BuildArchitectureInfo* buildArchitecturesForPlatform(BuildPlatform p, int& outCount) {
        if (p == BuildPlatform::Android) {
            outCount = kAndroidArchitectureCount;
            return kAndroidArchitectures;
        }
        outCount = kDesktopArchitectureCount;
        return kDesktopArchitectures;
    }
    static const char* defaultArchitectureForPlatform(BuildPlatform p) {
        int count = 0;
        const BuildArchitectureInfo* list = buildArchitecturesForPlatform(p, count);
        return list[0].serializedName;
    }

    // Defined in AndroidExport.cpp. Returns an empty string if no usable NDK
    // can be located via ANDROID_NDK_ROOT / ANDROID_NDK_HOME / ANDROID_NDK.
    static std::string resolveAndroidNdkPath();

    bool crossCompileAndroidScripts(const ScriptBuildConfig& scriptConfig,
                                    const fs::path& projectRoot,
                                    const fs::path& ndkRoot,
                                    const std::string& androidAbi,
                                    const fs::path& libDir,
                                    const fs::path& runtimeStageRoot,
                                    const fs::path& compiledScriptsRel,
                                    const std::function<void(const std::string&)>& appendLog,
                                    std::string& error);

    fs::path ensureOnDeviceToolchain(std::string& error);
    bool configureOnDeviceScriptCompile(ScriptBuildConfig& config, std::string& error);

    struct BuildSceneEntry {
        std::string name;
        bool enabled = true;
    };
    struct BuildSettings {
        std::string profileName = "Default";
        std::string activeProfilePath = "BuildProfiles/Default.modubuild";
        BuildPlatform platform = BuildPlatform::Windows;
        std::string architecture = "x86_64";
        std::string configuration = "Release";
        bool includeEditor = false;
        bool runtimeOnly = true;
        bool leanRuntimeExport = false;
        bool shipScriptSdk = false;
        bool compressAudio = true;       // lossless clips ship as Vorbis (AudioExportCompression.h)
        float audioVorbisQuality = 5.0f; // libvorbis 0-10; 5 is ~160 kbps stereo
        std::string outputFolder = "Builds";
        std::string outputName = "{buildName}-{version}-{platform}";
        std::string moduleAssimp = "auto";
        std::string modulePhysX = "auto";
        std::string moduleJolt = "auto";
        std::string moduleVulkan = "auto";
        std::string moduleSndfile = "auto";
        std::string moduleOpusfile = "auto";
        std::string moduleMono = "auto";
        std::string moduleOpenGLES = "auto";
        std::string companyName = "DefaultCompany";
        std::string buildName = "MyProject";
        std::string version = "0.1.0";
        std::string splashImagePath;
        bool splashEnabled = false;
        float splashDurationSeconds = 2.5f;
        bool packageStandaloneArchive = true;
        // How desktop runtime content is shipped:
        //  "loose"   - assets copied next to the exe, no bundle
        //  "extract" - one content.modbundle unpacked to a cache dir on first run (default)
        //  "mount"   - one content.modbundle read in place, data.win style (assets in the file,
        //              project/scene/script files stay loose so the direct loaders still find them)
        std::string packagingMode = "extract";
        bool bundleVerifyIntegrity = true;   // write + check the whole-bundle SHA-256
        // GLES 2.0 shaders (original RG35XX-class GPUs). The export converts every shader the
        // build scenes use, plus the skybox, to GLSL ES 1.00 next to the original as
        // <name>.es2.glsl (Gles2ShaderTranspiler). Turns preloadShaders on.
        bool gles2Shaders = false;
        // Compile the shaders the build scenes use while the player boots, from the
        // Resources/Shaders/preload.list the export writes, instead of on first draw.
        bool preloadShaders = false;
        // Protection post-build hooks. The commands run after the exe + content are staged.
        // {exe},{bundle},{dir} are substituted. Empty command with the toggle on just warns.
        bool obfuscateScripts = false;
        std::string obfuscationToolCommand;  // e.g. Obscura: obscura --in {dir} --out {dir}
        bool antiTamper = false;
        std::string antiTamperToolCommand;   // e.g. NativeShield/RMG: nshield {exe} --guard
        bool developmentBuild = false;
        bool autoConnectProfiler = false;
        bool scriptDebugging = false;
        bool deepProfiling = false;
        bool scriptsOnlyBuild = false;
        bool serverBuild = false;
        std::string compressionMethod = "Default";
        glm::vec3 rendererAmbientColor = glm::vec3(0.2f, 0.2f, 0.2f);
        int rendererShadowResolution = 512;
        bool rendererAutoReloadShaders = true;
        float light2DLightingResolution = 0.75f;
        bool light2DLightingResolutionAuto = true;
        bool light2DLightingPixelFilter = false;
        bool light2DLightingSDR = false;
        float editorCameraFov = FOV;
        float editorCameraNear = NEAR_PLANE;
        float editorCameraFar = FAR_PLANE;
        std::vector<BuildSceneEntry> scenes;
    };
    BuildSettings buildSettings;
    int buildSettingsSelectedIndex = -1;
    bool buildSettingsDirty = false;

    // What the project actually uses, for resolving "auto" modules. Walking Assets is too slow to
    // repeat every frame, so Build Settings keeps one scan and refreshes it when the window opens
    // or on Rescan; the export always takes a fresh one.
    struct BuildModuleProjectScan {
        bool valid = false;
        fs::path projectRoot;         // the project this scan describes
        std::string modelAsset;       // first model file found -> Assimp
        std::string managedScript;    // first C# script a build scene runs -> Mono
        std::string opusClip;         // first Ogg/Opus clip -> opusfile
        std::string sndfileClip;      // first clip only libsndfile decodes (AIFF, CAF, ...) -> sndfile
    };
    // One optional engine module as the export will build it. A profile stores "auto", "on" or
    // "off" per module; "auto" is resolved here from the project instead of CMake's defaults, so
    // a Jolt project stops compiling PhysX and a project without C# stops embedding Mono.
    struct BuildModuleDecision {
        const char* label = "";
        const char* cmakeOption = "";
        std::string* setting = nullptr;  // the profile field this row edits
        bool automatic = true;
        bool enabled = false;
        std::string reason;
        // What "auto" would pick, kept for forced rows so the window can warn when a forced-off
        // module is one the project needs.
        bool autoEnabled = false;
        std::string autoReason;
    };
    BuildModuleProjectScan buildModuleScan;
    BuildModuleProjectScan scanProjectForBuildModules() const;
    std::vector<BuildModuleDecision> resolveBuildModules(const BuildModuleProjectScan& scan);
    struct ExportJobResult {
        bool success = false;
        std::string message;
        fs::path outputDir;
        std::string executableName;
        fs::path archivePath;
        std::vector<std::pair<fs::path, fs::path>> compiledScripts; // (source, binary) built by the export
    };
    struct ExportJobState {
        bool active = false;
        bool done = false;
        bool success = false;
        bool cancelled = false;
        float progress = 0.0f;
        std::string status;
        std::string log;
        fs::path outputDir;
        std::string executableName;
        fs::path archivePath;
        bool runAfter = false;
        std::future<ExportJobResult> future;
    };
    ExportJobState exportJob;
    std::atomic<bool> exportCancelRequested = false;
    std::mutex exportMutex;
    bool showExportDialog = false;
    bool exportRunAfter = false;
    char exportOutputPath[512] = "";
    // A script's project-local headers, from the .d file the compiler wrote for it.
    // Re-read only when that file changes.
    struct ScriptDependencyCacheEntry {
        fs::file_time_type depFileTime{};
        std::vector<fs::path> projectHeaders;
    };
    struct ScriptCompileJobResult {
        bool success = false;
        bool isManaged = false;
        fs::path scriptPath;
        fs::path binaryPath;
        fs::path stagedBinaryPath;
        std::string compiledSource;
        std::string compileLog;
        std::string linkLog;
        std::string error;
        std::vector<Modularity::ScriptDiagnostic> diagnostics;
    };
    struct ScriptCompileQueueItem {
        fs::path scriptPath;
        std::string displayLabel;
        bool managed = false;
    };
    struct ScriptCompileHistoryItem {
        fs::path scriptPath;
        std::string displayLabel;
        std::string statusLabel;
        std::string summary;
        std::string outputLog;
        std::vector<Modularity::ScriptDiagnostic> diagnostics;
        bool success = false;
        bool warning = false;
        double completedAt = 0.0;
    };
    std::atomic<bool> compileInProgress = false;
    std::vector<std::future<ScriptCompileJobResult>> compileWorkers;
    // Background warm-up of the project's script toolchain (transpiler tables, shared PCH),
    // started once per scripts config. scriptBuildPrewarmKey names the config it ran for.
    std::future<void> scriptBuildPrewarmJob;
    std::string scriptBuildPrewarmKey;
    std::mutex compileMutex;
    std::deque<ScriptCompileQueueItem> compileRequestQueue;
    std::unordered_set<std::string> compileRequestKeys;
    std::vector<ScriptCompileHistoryItem> compileHistory;
    std::string compileCurrentLabel;
    fs::path compileCurrentPath;
    bool compileCurrentManaged = false;
    int compileBatchTotal = 0;
    int compileBatchCompleted = 0;
    std::unordered_map<std::string, fs::file_time_type> scriptLastAutoCompileTime;
    std::unordered_map<std::string, fs::file_time_type> scriptAutoCompileCheckedSourceTime;
    std::unordered_map<std::string, fs::file_time_type> inspectorStaleRecompileAttempted;
    std::unordered_map<std::string, fs::path> scriptAutoCompileBinaryCache;
    std::unordered_map<std::string, ScriptDependencyCacheEntry> scriptAutoCompileDependencyCache;
    std::unordered_set<std::string> scriptAutoCompileDiscoveredSources;
    struct ScriptBinaryResolveCacheEntry {
        fs::file_time_type sourceWriteTime{};
        fs::file_time_type configWriteTime{};
        fs::path binaryPath;
        bool valid = false;
    };
    std::unordered_map<std::string, ScriptBinaryResolveCacheEntry> scriptBinaryResolveCache;
    struct ScriptBuildConfigCacheEntry {
        fs::file_time_type configWriteTime{};
        ScriptBuildConfig config;
        bool valid = false;
        bool haveConfig = false;
        std::string error;
    };
    std::unordered_map<std::string, ScriptBuildConfigCacheEntry> scriptBuildConfigCache;
    struct ScriptEditorWindowProbe {
        fs::file_time_type writeTime{};
        bool hasEditorWindow = false;
    };
    std::unordered_map<std::string, ScriptEditorWindowProbe> scriptEditorWindowProbeCache;
    bool scriptEditorWindowProbeCacheLoaded = false;
    bool scriptEditorWindowProbeCacheDirty = false;
    fs::path scriptEditorWindowProbeCachePath() const;
    void loadScriptEditorWindowProbeCache();
    void saveScriptEditorWindowProbeCache();
    std::deque<fs::path> autoCompileQueue;
    std::unordered_set<std::string> autoCompileQueued;
    // Scripts written by a ModuNet collaborator (EditorWindows/ModuNetFileSync.cpp). Auto-compile
    // leaves them alone until this user compiles them, so nobody else's code is built and
    // loaded into this editor without being looked at first.
    std::unordered_set<std::string> autoCompileHeldScripts;
    std::unordered_set<std::string> nativeScriptMissingLogged;
    std::unordered_set<std::string> nativeScriptLoadErrorLogged;
    // lastBinaryPath string -> parsed fs::path, a pure memo (never erased) for updateScripts.
    std::unordered_map<std::string, fs::path> nativeScriptBinaryPathMemo;
    struct ScriptHttpRequestState {
        int id = 0;
        std::mutex mutex;
        std::deque<std::string> pendingChunks;
        std::string bufferedResponse;
        bool done = false;
        bool success = false;
        bool cancelled = false;
        bool stream = false;
    };
    std::mutex scriptHttpRequestsMutex;
    std::unordered_map<int, std::shared_ptr<ScriptHttpRequestState>> scriptHttpRequests;
    std::atomic<int> nextScriptHttpRequestId = 1;
    struct ScriptProcessState {
        int id = 0;
        std::mutex mutex;
        std::deque<std::string> pendingChunks;
        bool done = false;
        bool success = false;
        bool cancelled = false;
        int exitCode = -1;
        std::mutex stdinMutex;
        int stdinFd = -1;
        long long pid = -1;
#if defined(_WIN32)
        void* jobHandle = nullptr; // Guarded by mutex; worker owns/ closes it.
#endif
        std::string lineBuffer;
    };
    std::mutex scriptProcessesMutex;
    std::unordered_map<int, std::shared_ptr<ScriptProcessState>> scriptProcesses;
    std::atomic<int> nextScriptProcessId = 1;
    bool managedAutoCompileQueued = false;
    double managedAutoCompileLastScan = 0.0;
    double managedAutoCompileScanInterval = 5.0;
    fs::path managedAutoCompileCachedProjectDir;
    fs::file_time_type managedAutoCompileNewestSource{};
    bool managedAutoCompileHasSource = false;
    fs::file_time_type managedAutoCompileCompiledSource{};
    bool managedAutoCompileHasCompiled = false;
    bool scriptAutoCompileEnabled = true;
    double scriptAutoCompileLastCheck = 0.0;
    double scriptAutoCompileInterval = 0.5;
    double scriptAutoCompileLastDirectoryScan = 0.0;
    double scriptAutoCompileDirectoryScanInterval = 5.0;
    struct ScriptAutoCompileScanRequest {
        fs::path projectRoot;
        fs::path scriptsDir;
        fs::path outDir;
        std::vector<fs::path> sceneScriptPaths;
        bool runDirectoryScan = false;
        std::unordered_set<std::string> discoveredSources;
        std::unordered_map<std::string, fs::file_time_type> checkedSourceTime;
        std::unordered_map<std::string, fs::path> binaryCache;
        std::unordered_map<std::string, ScriptDependencyCacheEntry> dependencyCache;
        std::unordered_map<std::string, fs::file_time_type> lastAutoCompileTime;
        ScriptToolchainStamp toolchainStamp;
        std::unordered_map<std::string, ScriptHistoryEntry> historyEntries;
        std::unordered_set<std::string> historyForcedKeys;
        bool historyMigrating = false;
        bool scanManaged = false;
        bool runManagedDirectoryScan = false;
        fs::path managedProject;
        fs::path managedOutput;
        bool managedHasSource = false;
        fs::file_time_type managedNewestSource{};
        fs::file_time_type managedCompiledSource{};
        bool managedHasCompiled = false;
        uint64_t generation = 0;
    };
    struct ScriptAutoCompileScanResult {
        std::unordered_set<std::string> discoveredSources;
        std::unordered_map<std::string, fs::file_time_type> checkedSourceTime;
        std::unordered_map<std::string, fs::path> binaryCache;
        std::unordered_map<std::string, ScriptDependencyCacheEntry> dependencyCache;
        std::unordered_set<std::string> knownSources;
        struct OutdatedSource {
            fs::path path;
            fs::file_time_type sourceTime{};
            bool forcedByHistory = false;
        };
        std::vector<OutdatedSource> outdatedSources;
        std::vector<std::pair<std::string, ScriptHistoryEntry>> adoptedHistoryEntries;
        int historyStaleCount = 0;
        std::vector<std::string> duplicateArtifactWarnings;
        bool ranDirectoryScan = false;
        bool managedScanned = false;
        bool managedHasSource = false;
        fs::file_time_type managedNewestSource{};
        bool managedNeedsCompile = false;
        uint64_t generation = 0;
    };
    std::future<ScriptAutoCompileScanResult> scriptAutoCompileScanFuture;
    bool scriptAutoCompileScanInFlight = false;
    uint64_t scriptAutoCompileScanGeneration = 0;
    ScriptBuildConfig scriptAutoCompileConfig;
    bool scriptAutoCompileConfigValid = false;
    fs::path scriptAutoCompileConfigPath;
    fs::file_time_type scriptAutoCompileConfigTime{};
    ScriptHistory scriptHistory;
    fs::path scriptHistoryPath;
    ScriptToolchainStamp scriptToolchainStamp;
    std::unordered_set<std::string> scriptLoadFailureRecompileRequested;
    std::unordered_set<std::string> scriptHistoryForcedRecompile;
    std::vector<fs::path> scriptLoadFailurePendingSources;
    bool scriptDomainReloadPending = false;
    bool scriptDomainReloadClearsCache = false;
    struct ProjectLoadResult {
        bool success = false;
        Project project;
        std::string error;
        std::string path;
    };
    // ModuHub hand-off: when started by the Hub (MODUHUB_STATUS_FILE set) the engine reports
    // its boot progress through that file, so the Hub can keep its loading screen up until
    // the editor is actually showing something. See updateModuHubStatus().
    void updateModuHubStatus();
    std::string moduHubLastStatus_;
    double moduHubLastStatusWrite_ = 0.0;
    double moduHubNextHubCheck_ = 0.0;
    bool moduHubFocusDone_ = false;
    int moduHubReadyFrames_ = 0;   // presented frames since loading finished (see updateModuHubStatus)
    bool projectLoadInProgress = false;
    double projectLoadStartTime = 0.0;
    std::chrono::steady_clock::time_point projectLoadTraceOrigin{};
    bool projectLoadTraceActive = false;
    void traceProjectLoad(const char* tag);
    std::string projectLoadPath;
    std::future<ProjectLoadResult> projectLoadFuture;
    double startupSplashStartTime = -1.0;
    bool sceneLoadInProgress = false;
    float sceneLoadProgress = 0.0f;
    std::string sceneLoadStatus;
    std::string sceneLoadSceneName;
    std::vector<SceneObject> sceneLoadObjects;
    std::vector<size_t> sceneLoadAssetIndices;
    size_t sceneLoadAssetsDone = 0;
    int bakePreloadFrames = 0;      // frames until unused preloaded bakes are dropped
    int sceneLoadNextId = 0;
    int sceneLoadVersion = 9;
    SceneSerializer::Metadata sceneLoadMetadata;
    float sceneLoadTimeOfDay = -1.0f;
    float sceneTimeOfDay = 0.5f;
    SkyboxSettings sceneLoadSkyboxSettings;
    SkyboxSettings sceneSkyboxSettings;
    bool specMode = false;
    bool testMode = false;
    bool collisionWireframe = false;
    bool fpsCapEnabled = false;
    float fpsCap = 120.0f;
    bool editorVSyncEnabled = true;
    int presentSwapIntervalApplied = -1;
    double framePacingDeadline = 0.0;
    double framePacingInterval = 0.0;
    double framePacingSleepOvershootMs = 1.0;
    uint64_t renderFrameSerial = 0;
    struct UIStylePreset {
        std::string name;
        ImGuiStyle style;
        ImGuiShadeTheme shade;
        std::string fontAsset = "builtin:imgui-default";
        bool builtin = false;
    };
    struct UIFontCatalogEntry {
        std::string id;
        std::string label;
        fs::path path;
        bool builtin = false;
        bool isDefault = false;
    };
    struct UIFontContextState {
        std::unordered_map<std::string, ImFont*> loadedFonts;
    };
    std::vector<UIStylePreset> uiStylePresets;
    std::vector<UIFontCatalogEntry> uiFontCatalog;
    std::unordered_map<ImGuiContext*, UIFontContextState> uiFontContexts;
    int uiStylePresetIndex = 0;
    std::string uiEditorFontAsset = "builtin:imgui-default";
#if !MODULARITY_RUNTIME_ONLY
    struct ScriptEditorDocument {
        fs::path filePath;
        std::string key;
        std::string name;
        std::string tabLabel;
        std::string buffer;
        TextEditor editor;
        ScriptLanguageServiceDocumentData language;
        bool completionPoolDirty = true;
        std::unique_ptr<TextEditor> transpiledEditor;
        std::string transpiledError;
        bool transpiledPreviewDirty = true;
        bool showTranspiled = false;
        bool dirty = false;
        bool hasWriteTime = false;
        fs::file_time_type lastWriteTime;
    };
    std::vector<std::unique_ptr<ScriptEditorDocument>> scriptEditorDocuments;
    ScriptEditorDocument* activeScriptEditor = nullptr;
    ScriptEditorDocument* scriptEditorPendingClose = nullptr;
    fs::path scriptingProjectPath;
    fs::path scriptingDirectory;
    bool selectScriptEditorTab = false;
    void syncScriptEditorProject();
    bool loadScriptEditorDocument(ScriptEditorDocument& document);
    void renderScriptEditorDocument(ScriptEditorDocument& document, float minimapWidth);
    void renderScriptDiagnostics();
#endif
    bool scriptEditorAutoCompileOnSave = true;
    std::vector<fs::path> scriptingFileList;
    std::vector<std::string> scriptingCompletions;
    char scriptingFilter[128] = "";
    bool scriptingFilesDirty = true;
    struct RuntimeAnimKey {
        float time = 0.0f;
        float value = 0.0f;
        float inTangent = 0.0f;
        float outTangent = 0.0f;
        int interpolation = 1; // 0=constant, 1=linear, 2=cubic
    };
    struct RuntimeAnimTrack {
        std::string propertyId;
        std::vector<RuntimeAnimKey> keys;
    };
    struct RuntimeAnimBinding {
        std::string path;
        std::vector<RuntimeAnimTrack> tracks;
    };
    struct RuntimeAnimationClip {
        std::string name;
        int rootObjectId = -1;
        float duration = 2.0f;
        float sampleRate = 30.0f;
        std::vector<RuntimeAnimBinding> bindings;
    };
    struct RuntimeClipCacheEntry {
        RuntimeAnimationClip clip;
        fs::file_time_type lastWriteTime{};
        bool hasWriteTime = false;
        bool valid = false;
    };
    std::unordered_map<std::string, RuntimeClipCacheEntry> runtimeAnimationClipCache;
    // Private methods
    SceneObject* getSelectedObject();
    // Invariable objects are fixed at runtime; in edit mode they move like anything else.
    bool isTransformLocked(const SceneObject& obj) const { return obj.IsInvariable && isPlaying; }
    glm::vec3 getSelectionCenterWorld(bool worldSpace) const;
    void setPrimarySelection(int id, bool additive = false);
    void clearSelection();
    void commitSelection(std::vector<int> ids, int primary, int anchor);
    // Scene loading and commands that already own an undo step.
    void resetSelection(int id = -1);
    static void DecomposeMatrix(const glm::mat4& matrix, glm::vec3& pos, glm::vec3& rot, glm::vec3& scale,
                                const glm::vec3* referenceScale = nullptr,
                                const glm::vec3* referenceRotationDeg = nullptr);
    static glm::mat4 ComposeTransform(const glm::vec3& position, const glm::quat& rotation, const glm::vec3& scale);
    static glm::mat4 ComposeTransform(const glm::vec3& position, const glm::vec3& rotationDeg, const glm::vec3& scale);
    void refreshSceneObjectIndexCache();
    void markRuntimeScriptBindingsDirty() { runtimeScriptBindingsVersion++; }
    void rebuildRuntimeScriptBindings();
    void updateHierarchyWorldTransforms(bool rebuildWorldFromLocal = false);
    void updateHierarchyWorldTransformsCached(bool rebuildWorldFromLocal);
    bool refreshHierarchyTransformTopology();
#if MODULARITY_VERIFY_TRANSFORM_CACHE
    void updateHierarchyWorldTransformsReference(std::vector<SceneObject>& objects, bool rebuildWorldFromLocal);
#endif
    void updateLocalFromWorld(SceneObject& obj, const glm::vec3& parentPos, const glm::quat& parentRot, const glm::vec3& parentScale);
    void initializeLocalTransformsFromWorld(int sceneVersion);
    static bool isScriptScanExcludedDir(const std::string& name, bool atScanRoot);
    void queueScriptCompile(const fs::path& scriptPath);
    void queueScriptCompileBatch(const std::vector<fs::path>& scriptPaths);
    void playCompileStartSound();
    bool isEditorFeedbackSoundEnabled(EditorFeedbackSoundCategory category) const;
    // Unthemed sounds by path: the launcher's boot intro and project-load wind.
    bool playEditorFeedbackOneShot(const std::string& path,
                                   float volume,
                                   EditorFeedbackSoundCategory category);
    // Themed UI sounds. `volume` is the call site's level; the theme's per-cue gain and the UI
    // volume setting scale it. They play on AudioSystem's interface lane, so they layer and never
    // stop the asset / Inspector audio player.
    static EditorFeedbackSoundCategory feedbackCategoryForCue(EditorSoundCue cue);
    bool playEditorSound(EditorSoundCue cue, float volume = 0.95f);
    bool playThemedCue(EditorSoundCue cue, float volume);
    static void onWidgetFeedback(ImGuiWidgetFeedback event, void* userData);
    void flushWidgetFeedbackSounds();
    // Rescans the theme folders and activates `themeId`, logging manifest problems.
    void applyEditorSoundTheme(const std::string& themeId);
    // UI entry point: stores the choice globally, applies it and plays a sample of it.
    // Takes the id by value because the rescan frees editorSoundThemes.themes(); callers
    // iterating that list must finish the loop before calling this.
    void selectEditorSoundTheme(std::string themeId);

    void importOBJToScene(const std::string& filepath, const std::string& objectName);
    // Assimp import. A mesh with several materials becomes one object with a material slot each;
    // separateMaterials makes one object per material instead.
    void importModelToScene(const std::string& filepath, const std::string& objectName,
                            bool separateMaterials = false);

    // Refresh a rigged model's hierarchy from its (re-exported) source file, keeping the scripts,
    // material overrides and extras (poles, hand targets) the scene had on the old instance.
    // Two steps so the user can review the bone pairing: Begin imports a fresh instance next to
    // the old one, Finish moves everything across and removes the old instance. Commands are
    // queued and run at the top of the inspector frame, because importing grows sceneObjects and
    // would invalidate the inspector's SceneObject reference mid-frame.
    struct RigRefreshSession {
        bool active = false;
        int oldRootId = -1;
        int newRootId = -1;
        std::string modelPath;
    };
    struct RigRefreshCommand {
        enum class Kind { None, Begin, Finish, Cancel };
        Kind kind = Kind::None;
        int meshObjectId = -1;  // Begin: a skinned mesh of the model to refresh
        std::vector<RigSetupTransfer::BonePair> pairs;  // Finish
        RigSetupTransfer::Options options;               // Finish
    };
    RigRefreshSession rigRefreshSession;
    RigRefreshCommand rigRefreshCommand;
    void processRigRefreshCommand();
    void drawRigRefreshPopup();
    void convertModelToRawMesh(const std::string& filepath);
    void createRMeshPrimitive(const std::string& primitiveName);
    void createMMeshPrimitive(const std::string& primitiveName);
    void createPipelineDefaultSceneObjects();
    bool ensureMeshEditTarget(SceneObject* obj);
    bool syncMeshEditToGPU(SceneObject* obj);
    bool saveMeshEditAsset(std::string& error);
    void handleKeyboardShortcuts();
    void focusViewportOnSelection();
    void OpenProjectPath(const std::string& path);

    // UI rendering methods
    void renderLauncher();
    bool requiresTermsOfServiceAcceptance() const;
    void renderTermsOfServiceModal();
    void renderLegacySceneLayoutModal();
    void renderPlayModeSaveModal();
    void renderNewProjectDialog();
    void renderOpenProjectDialog();
    void renderMainMenuBar(bool embedded = false);
    void refreshEditorWindowIcons();
    // The shared "create a SceneOBJ" menu. Pass a parentId and everything the menu creates at
    // the root this frame is parented to it, which is what the Hierarchy's right-click
    // "Create Child" submenu uses.
    void renderSceneObjectCreateMenu(int parentId = -1);
    void renderPlayControlsBar();
    void togglePlayMode();
    void toggleSpecMode();
    void togglePause();
    void renderEnvironmentWindow();
    void renderCameraWindow();
    void renderAnimationWindow();
    void renderAIPathfindingWindow();
    void renderPixelSpriteEditorWindow();
    void renderVisualScriptingWindow();
    void renderSectorMapWindow();
    void renderMaterialMergeWindow();
    void mergeMaterialObjects(const std::vector<MaterialMerge::Group>& groups);
#if !MODULARITY_RUNTIME_ONLY
    void renderLightmappingWindow();
    Nebula::BakeSceneData collectLightmapBakeScene() const;
    void refreshLightmapStats();
    void updateLightmapBake();
    void startLightmapBake();
    void releaseLightmapPreviewTexture();
#endif
    SceneObject* ensureMapRootObject(bool recordUndo);
    SceneObject* createMapSectorObject(const std::string& name, const glm::vec2& graphPos,
                                       bool recordUndo);
    SceneObject* createMapTransitionObject(const std::string& sourceSectorId,
                                           const std::string& destinationSectorId,
                                           bool recordUndo);
    void focusMapSector(int sectorObjectId);
    bool mapRoomPresetDimensions(int preset, glm::vec3& outInnerSize) const;
    SceneObject* createRoomMeshObject(RawMeshAsset&& roomMesh, const std::string& name,
                                      const glm::vec3& position, float yawDeg,
                                      std::string& error);
    SceneObject* createMapRoomSectorAt(int preset, const glm::vec3& floorPosition,
                                       float yawDeg, const glm::vec2& graphPos,
                                       bool recordUndo);
    void createConnectedSectorThroughCarve(SceneObject* wallObject,
                                           const MapCarve::CarveOutcome& carve,
                                           const MapCarve::PlaneBasis& basisLocal,
                                           const glm::mat4& wallModelMatrix);
    void applyMapSectorVisibility();
    void renderHierarchyPanel();
    void renderObjectNode(int objectId, const std::string& filter,
                          std::vector<bool>& ancestorHasNext, std::vector<int>& renderPath,
                          bool isLast, int depth, float animStep);
    void renderFileBrowserPanel();
    void renderMeshBuilderPanel();
    void renderInspectorPanel();

    // Unified drag-and-drop reference slots, shared by every panel that assigns an asset or a
    // SceneOBJ. The row shows a type icon (a live thumbnail for images, the Hierarchy's
    // component icon for SceneOBJs) and the reference name, reads "None (<typeName>)" when
    // empty, and carries Clear / Use Selection / Reveal in its right-click menu - which is why
    // the old inline "Use Selection" and "Clear" buttons are gone.
    // Pass FileCategory::Unknown to accept any regular file.
    // Returns true when the user assigned or cleared the reference; `outAssigned` is the new
    // path and is empty when the slot was cleared.
    // `customFilter` overrides the category test for slots whose accepted set is not one
    // FileCategory - a script slot takes .moducpp sources or a prebuilt .dll, for instance.
    // Directories and missing files are rejected before it is consulted.
    using ReferenceSlotFilter = std::function<bool(const fs::path&)>;
    // A second payload type a slot also takes (a ModuOBJ slot accepts both a SceneOBJ from the
    // Hierarchy and a packaged .moduobj file). `accepts` drives the drop highlight; `apply` runs
    // on drop.
    struct ReferenceSlotExtraDrop {
        const char* payloadType = nullptr;
        std::function<bool(const ImGuiPayload&)> accepts;
        std::function<void(const ImGuiPayload&)> apply;
    };
    bool drawAssetReferenceSlot(const char* id, const char* label, const std::string& currentPath,
                                FileCategory expectedCategory, const char* typeName,
                                fs::path& outAssigned,
                                const ReferenceSlotFilter& customFilter = {},
                                const char* iconPathOverride = nullptr,
                                const ReferenceSlotExtraDrop* extraDrop = nullptr);
    // Same slot, writing straight into `path` for the common case.
    bool drawAssetReferenceSlot(const char* id, const char* label, std::string& path,
                                FileCategory expectedCategory, const char* typeName);
    // SceneOBJ reference. `disallowId` keeps an object out of its own slot.
    // `accept` narrows which SceneOBJs the slot takes (e.g. only ones with an Audio Source);
    // `emptyIconPath` is the dimmed type icon an empty slot shows.
    using ObjectSlotFilter = std::function<bool(const SceneObject&)>;
    bool drawObjectReferenceSlot(const char* id, const char* label, int& targetId,
                                 int disallowId, const char* typeName,
                                 const ObjectSlotFilter& accept = {},
                                 const char* emptyIconPath = nullptr,
                                 const ReferenceSlotExtraDrop* extraDrop = nullptr);

    // Assets that can be dropped straight onto a SceneOBJ - in the Scene view (under the cursor),
    // on a Hierarchy row, or anywhere on the Inspector. A material becomes the primary material,
    // a script is added as a Script component, and an audio clip becomes the Audio Source's clip
    // (adding the component when the object has none).
    enum class ObjectAssetDropKind { None, Material, Script, Audio };
    ObjectAssetDropKind classifyObjectAssetDrop(const char* path);
    // The kind of the asset being dragged right now, or None.
    ObjectAssetDropKind activeObjectAssetDragKind(std::string* outPath = nullptr);
    bool canApplyAssetDrop(const SceneObject& obj, ObjectAssetDropKind kind) const;
    // `recordUndo` is false when the caller's own undo capture already covers the change.
    bool applyAssetDropToObject(SceneObject& obj, const fs::path& path, bool recordUndo);
    // The object an in-flight drag would land on. The Scene view outlines it the way it outlines
    // a selection. Set every frame by whichever panel the cursor is over.
    void setAssetDropHover(int objectId);
    int activeAssetDropHover() const;
    int assetDropHoverObjectId = -1;
    int assetDropHoverFrame = -1;
    std::string assetDropKindCachePath;
    ObjectAssetDropKind assetDropKindCache = ObjectAssetDropKind::None;
    // The Scene view's click picking, shared with the asset-drop raycast. Returns -1 on a miss.
    int pickSceneObjectAtScreen(const glm::mat4& view, const glm::mat4& proj,
                                const ImVec2& imageMin, const ImVec2& imageMax,
                                const ImVec2& screenPos,
                                const std::function<bool(const SceneObject&)>& filter = {});
    void renderConsolePanel();
    void renderLatestErrorBar();
    void renderEditorToast();
    void renderViewport();
    void renderPlayerViewport();
    void renderTouchEditToolbar();
    bool updateAndroidTouchScroll(float px, float py, bool active);
    float uiDpiScale = 1.0f;
    bool autoPlayOnLoad_ = false;
#if !MODULARITY_RUNTIME_ONLY
public:
    // Headless-style screenshot tooling (--autoshot ...). Once the project and scene are loaded and
    // delaySeconds of rendering have passed, the chosen view is rendered offscreen at width x height,
    // written to outPath as a PNG, the average frame time is printed, and the editor exits cleanly.
    struct AutoShotConfig {
        bool enabled = false;
        std::string outPath;
        double delaySeconds = 20.0;
        bool sceneView = false;      // false = game (main/player camera), true = editor scene camera
        bool hasCamera = false;      // --autoshot-camera given: place the editor camera, implies scene view
        glm::vec3 cameraPosition = glm::vec3(0.0f);
        glm::vec3 cameraTarget = glm::vec3(0.0f, 0.0f, -1.0f);
        int width = 1280;
        int height = 720;
        std::string sceneName;       // scene to open instead of the project's lastScene (empty = default)
    };
private:
    AutoShotConfig autoShot_;
    int autoShotExitCode_ = 0;
    double autoShotWaitStart_ = -1.0;   // first frame the autoshot logic ran
    double autoShotReadySince_ = -1.0;  // time the project + scene became ready to render
    std::deque<std::pair<double, float>> autoShotFrames_;
    void updateAutoShot();
    bool captureAutoShot(std::string& error);
#endif

public:
    void setAutoPlayDevMode(bool on) { autoPlayOnLoad_ = on; }
private:
    void renderGameViewportWindow();
    void drawGameProfilerContent();
    void renderGameProfilerWindow();
    void renderUiCanvas3DTargets();
    void renderDockedUiCanvas(SceneObject& canvas, ImVec2 min, ImVec2 max);
    void renderBuildSettingsWindow();
    void renderModularityDoctorWindow();
    void renderScriptingWindow();
    void renderModuPakExportDialog();
    void renderModuPakImportDialog();
    void renderModuObjExportDialog();
    void renderModuObjImportDialog();
    void openModuPakExportDialog(const std::vector<fs::path>& seedPaths);
    void openModuPakImportDialog(const fs::path& packagePath = {});
    void openModuObjExportDialog();
    void openModuObjImportDialog(const fs::path& packagePath = {});

    // ModuOBJ prefab edit mode. Opening a packaged object points the scene editor
    // at its contents instead of the scene; the scene it displaced is held in
    // moduObjEditReturnScene and put back on close. See ModuObjEditorWindow.cpp.
    bool createModuObjAssetFromSelection();
    bool openModuObjEditor(const fs::path& assetPath);
    bool saveModuObjEdits();
    void closeModuObjEditor(bool saveFirst);
    void renderModuObjEditorBar();
    bool isEditingModuObj() const { return moduObjEditMode; }

    bool moduObjEditMode = false;
    bool moduObjEditDirty = false;
    fs::path moduObjEditPath;
    std::string moduObjEditAssetId;
    std::string moduObjEditName;
    SceneSnapshot moduObjEditReturnScene;
    bool moduObjEditReturnValid = false;
    bool moduObjEditReturnUnsaved = false;
    void renderDialogs();
    void updateCompileJob();
    void renderProjectBrowserPanel();
    void renderRegistryPackagesWindow();
    void renderScriptEditorWindows();
    void refreshScriptEditorWindows();
    void refreshScriptingFileList();
    Camera makeCameraFromObject(const SceneObject& obj) const;
    const SceneObject* findPlayerCameraObject() const;
    Light2DPostFXSettings resolveWorld2DPostFx(const Camera& effectCamera) const;
    Light2DPostFXSettings resolveWorld2DPostFx(const UIWorldCamera2D& effectCamera) const;
    void compileScriptFile(const fs::path& scriptPath);
    void startQueuedCompileJobs();
    void updateAutoCompileScripts();
    static ScriptAutoCompileScanResult runScriptAutoCompileScan(ScriptAutoCompileScanRequest request);
    void applyScriptAutoCompileScanResult(ScriptAutoCompileScanResult& result);
    void processAutoCompileQueue();
    void queueAutoCompile(const fs::path& scriptPath, const fs::file_time_type& sourceTime);
    void resetScriptRuntimeStateForReload(bool clearBinaryPaths);
    void ensureScriptHistoryLoaded();
    void recordScriptHistoryEntry(const fs::path& sourcePath, const fs::path& binaryPath);
    void flushScriptHistory();
    void requestRecompileForScriptLoadFailure(const fs::path& sourcePath,
                                              ScriptLoadFailure failure);
    void requestScriptDomainReload(bool clearCompiledScripts);
    void updateScriptReloadRequests();
    void reloadScriptDomain(bool clearCompiledScripts);
    void getSceneViewportInternalResolution(int& outWidth, int& outHeight) const;
    float getSceneViewportInternalAspect() const;
    void getRuntimeInternalResolution(int& outWidth, int& outHeight) const;
    float getRuntimeInternalAspect() const;
    void applyProjectGraphicsToRenderer();
    void applyPresentationSettings();
    void paceFrame(double frameStart);
    void startProjectLoad(const std::string& path);
    void pollProjectLoad();
    void finishProjectLoad(ProjectLoadResult& result);
    void beginDeferredSceneLoad(const std::string& sceneName);
    void pollSceneLoad();
    void finalizeDeferredSceneLoad();
    void loadSceneObjectMesh(SceneObject& obj);
    void syncPlayerCamera();
    void updateScripts(float delta);
    // Runs every enabled native script's FixedUpdate(ctx, fixedDt). Called by the physics
    // backend before each fixed step (IPhysicsBackend pre-step callback) while simulating.
    void runFixedUpdateScripts(float fixedDeltaTime);
    static void PhysicsPreStepThunk(void* user, float stepDeltaTime);
    void dispatchPhysicsCollisionEvents(float delta);
    void updatePlayerController(float delta);
    int updatePlayerGait(SceneObject& player,
                         PlayerControllerRuntimeState& runtime,
                         float planarSpeed,
                         bool grounded,
                         float delta);
    void updatePlayerMovementAudio(SceneObject& player,
                                   PlayerControllerRuntimeState& runtime,
                                   int footfalls,
                                   bool jumped,
                                   bool landed,
                                   float landingImpactSpeed);
    void updatePlayerViewMotion(SceneObject& player,
                                PlayerControllerRuntimeState& runtime,
                                const glm::vec2& lookAngleDelta,
                                float landingImpactSpeed,
                                bool landed,
                                float jumpChargeRatio,
                                bool jumpLaunched,
                                float delta,
                                glm::vec3& outAngleOffsetDeg);
    void releasePlayerViewMotionChildren(PlayerControllerRuntimeState& runtime);
    void updateRigidbody2D(float delta);
    void updateCameraFollow2D(float delta);
    void syncVideoPlayers(float delta);
    void clearVideoPlayers();
    fs::path resolveProjectAssetPath(const std::string& rawPath) const;
    void updateRuntimeAnimations(float delta);
    void updateAIAgents(float delta);
    void updateSkeletalAnimations(float delta);
    void updateSkinningMatrices();
    fs::path resolveAnimationClipPath(const std::string& storedPath) const;
    bool loadRuntimeAnimationClipFile(const fs::path& path, RuntimeAnimationClip& outClip) const;
    const RuntimeAnimationClip* getRuntimeAnimationClip(const std::string& storedPath);
    float getAnimationDurationForObject(const SceneObject& obj) const;
    bool applyRuntimeAnimatedProperty(SceneObject& obj, const std::string& propertyId, float value);
    void evaluateRuntimeAnimationClip(const RuntimeAnimationClip& clip, float time, int rootObjectId);
    void rebuildSkeletalBindings();
    void initUIStylePresets();
    int findUIStylePreset(const std::string& name) const;
    const UIStylePreset* getUIStylePreset(const std::string& name) const;
    void registerUIStylePreset(const std::string& name, const ImGuiStyle& style, bool replace);
    void upsertUIStylePreset(const std::string& name, const ImGuiStyle& style, const std::string& fontAsset, bool replace, const ImGuiShadeTheme* shade = nullptr);
    bool applyUIStylePresetByName(const std::string& name);
    bool saveCurrentUIStyleToPreset(const std::string& name, bool replaceExisting);
    fs::path getEditorThemeFilePath() const;
    bool loadEditorThemeFile(const fs::path& path, std::string* outError = nullptr);
    bool saveEditorThemeFile(std::string* outError = nullptr);
    void pollEditorThemeFile();
    ImGuiStyle getEditorBaseStyle() const;
#if !MODULARITY_RUNTIME_ONLY
    Modularity::EditorMatugenTheme editorMatugen;
#endif
    fs::path editorThemeFileTrackedPath;
    double editorThemeFileNextCheck = 0.0;
    fs::file_time_type editorThemeFileLastWrite{};
    bool editorThemeFileTracked = false;
    void refreshUIFontCatalog();
    int findUIFontCatalogIndex(const std::string& id) const;
    fs::path resolveUIFontPath(const std::string& id) const;
    void preloadUIFontCatalogForContext(ImGuiContext* context);
    ImFont* getUIFontForContext(const std::string& fontAsset, ImGuiContext* context);
    bool applyEditorUIFontById(const std::string& fontAsset);
    std::string getDefaultEditorUIFontAsset() const;
    void applyWorkspacePreset(WorkspaceMode mode, bool rebuildLayout);
    void buildWorkspaceLayout(WorkspaceMode mode);
    void updateDockDrawerInteractions();
    void renderWindowsDisclaimerPopup();
    void renderLowSpecBenchmarkPopup();
    void renderAndroidStorageAccessPopup();
    void renderModuCppNvimWarningPopup();
    void renderEditorLanguagePromptPopup();
    void checkModuCppNvimUsage();
    bool bakeAIPathGrid(bool logResult);
    bool findAIPath(const glm::vec3& start, const glm::vec3& goal, std::vector<glm::vec3>& outPath, float clearancePadding = 0.0f) const;
    void autosaveWorkspaceLayout();
    void saveWorkspaceLayout(WorkspaceMode mode) const;
    fs::path getEditorUserSettingsPath() const;
    fs::path getEditorLayoutPath() const;
    void updateXRComponents(float deltaTime);
    void updateXRInteraction(float deltaTime);
    void updateXRUiInput();
    XRActionBasedControllerComponent* findXRActionController(const SceneObject& interactor);
    int raycastXRCanvas(const SceneObject& interactor, float& distance, ImVec2& position,
                        int canvasId = -1) const;
    int pokeXRCanvas(const glm::vec3& point, uint32_t interactionMask, float& distance,
                     ImVec2& position, int canvasId = -1) const;
    int xrUiCapturedInteractorId = -1;
    int xrUiCapturedCanvasId = -1;
    bool xrUiCapturedDirect = false;   // the capture belongs to a Direct (poke) interactor
    int xrUiPokeTouchingId = -1;       // Direct interactor touching a canvas last frame
    const SceneObject* findXROriginObject() const;
    const SceneObject* findXRCameraObject() const;
    Modularity::XR::XRTrackingOrigin resolveXRTrackingOrigin() const;
    glm::vec3 xrTrackingOffset(const SceneObject& origin) const;
    glm::mat4 computeXROriginToWorld(const SceneObject* origin) const;
    bool beginXRGrab(SceneObject& interactable, SceneObject& interactor,
                     XRActionBasedControllerComponent* controller);
    void updateXRGrabFollow(SceneObject& interactable, SceneObject& interactor, float deltaTime);
    void endXRGrab(SceneObject& interactable, SceneObject& interactor);
    std::vector<int> xrInteractableScratch;

    bool isXRRequestedByProject() const;
#if !MODULARITY_RUNTIME_ONLY
    VREditorWorkspace vrEditor;
    bool openProjectInVR = false;
    bool isVREditorActive() const;
    void renderVREditorEntry();
    void renderVREditorMonitor();
    void renderVREditorUI(const Modularity::XR::XRInputState& input);
    void applyVREditorActions();
    void updateVREditorShortcut();
#endif
    void updateXRSystem();
    bool renderXRFrame();
    void shutdownXRSystem();
    bool isXRSessionRunning() const;

    void renderXRPreviewWindow();
    void renderXRPreviewEyes(int eyeWidth, int eyeHeight);

#if !MODULARITY_RUNTIME_ONLY
    // Git backup of the open project; see VersionControl.h and EditorWindows/VersionControlWindow.cpp.
    VersionControl versionControl;
    void updateVersionControl();
    void applyVersionControlFileChanges(const VcResult& result);
    std::string versionControlStatusText() const;
    void renderVersionControlWindow();
    void renderParlexWindow(); // EditorWindows/ParlexWindow.cpp (Tools > Parlex)
    void renderVersionControlSetup();
    void renderVersionControlPending();
    void renderVersionControlDiscardModal();
    void renderVersionControlIncoming();
    void renderVersionControlHistory();
    void renderVersionControlBranches();
    void renderVersionControlSettings();
    void renderCloneProjectDialog();

    // ModuNet live collaboration; see ModuNet/ModuNetClient.h and EditorWindows/ModuNetWindow.cpp.
    ModuNet::Client moduNet;
    void updateModuNet();
    void renderModuNetWindow();
    // Fills renderer.presenceAvatars for the scene view; the caller clears it after rendering.
    void prepareModuNetAvatars();
    // Name tags and action bubbles over each collaborator's camera, on the scene view image.
    void drawModuNetViewportOverlay(ImDrawList* drawList, const ImVec2& imageMin, const ImVec2& imageMax,
                                    const glm::mat4& view, const glm::mat4& proj);

    // Scene sync (EditorWindows/ModuNetSceneSync.cpp): object-level live editing.
    void updateModuNetSceneSync();
    void handleModuNetSceneOps(ModuNet::ClientId from, const std::vector<uint8_t>& payload);
    void resetModuNetSceneSync();

    // File sync (EditorWindows/ModuNetFileSync.cpp): project files changed in the session.
    void updateModuNetFileSync();
    void handleModuNetFileOps(ModuNet::ClientId from, const std::vector<uint8_t>& payload);
    void resetModuNetFileSync();
    // True while files are still queued for that collaborator (their scene waits for them).
    bool moduNetFilesPendingFor(ModuNet::ClientId client) const;
    // One line for the ModuNet panel: transfers in flight, or a warning; empty when idle.
    std::string moduNetFileSyncStatus() const;
    // "<name> is editing this" over the Inspector when a collaborator has the object selected.
    void drawModuNetInspectorNotice(int objectId);
    // Publish-on-end (project setting): checks in and pushes once a hosted session ends.
    void updatePublishAfterSession();
    // Collaboration overlays (EditorWindows/ModuNetWindow.cpp).
    // Username of a collaborator actively working on any of `ids` (dragging / tweaking); "" if none.
    std::string moduNetLockOwner(const std::vector<int>& ids) const;
    // Shows "wait for <owner>" near the mouse for a moment.
    void notifyModuNetLocked(const std::string& owner);
    // Outline a Hierarchy row in the colour of whoever else has it selected (call after the row item).
    void drawModuNetRowMark(int objectId);
    // Other people's mouse pointers over the same editor windows; call after all windows drew.
    void drawModuNetCursors();
    // Bumped whenever restoreSceneSnapshot replaces the scene (undo, redo, play stop), so
    // scene sync knows to re-check every object rather than only the selection.
    uint32_t sceneRestoreCounter = 0;
    // Bumped by pushUndoSnapshot: an edit is starting (the history size stops changing at its cap).
    uint32_t undoPushCounter = 0;
    // Bumped only when a different scene is actually opened (deferred load, direct load, new
    // scene) - not by saves, which rewrite currentSceneName too. ModuNet follows scene switches.
    uint32_t sceneSwitchCounter = 0;
#endif

    fs::path getWorkspaceLayoutPath(WorkspaceMode mode) const;
    void loadEditorUserSettings();
    void saveEditorUserSettings() const;
    void applyGlobalEditorPreferences(bool applyAppearance = true);
    void captureGlobalEditorPreferences();
    void syncGlassBlurToHardwareTier();
    std::vector<std::string> installDefaultPackagesIntoProject();
    void exportEditorThemeLayout();
    bool isProject2DPipeline() const;
    bool isProject25DPipeline() const;
    bool is2DWorldEditingEnabled() const;
    void applyProjectPipelineDefaults(bool force = false);
    bool renderTMViewportPass(const Camera& renderCamera,
                              int width,
                              int height,
                              float fovDeg,
                              float nearPlane,
                              float farPlane,
                              unsigned int* outTexture = nullptr,
                              Modularity::Render25D::TMRenderer::RenderStats* outStats = nullptr,
                              std::string* outError = nullptr,
                              int previewSlot = -1);
    unsigned int getActiveSceneTexture() const;
    std::string buildTMOverlayLabel(const Modularity::Render25D::TMRenderer::RenderStats& stats,
                                    const std::string& error) const;
    int resolveSpriteSheetFrame(const SceneObject& obj) const;
    glm::vec2 getSpriteDisplaySize(const SceneObject& obj) const;
    std::array<ImVec2, 4> buildSpriteSheetUvs(const SceneObject& obj) const;
    void resetBuildSettings();
    void loadBuildSettings();
    // Compiles every program in the exported Resources/Shaders/preload.list before the first
    // scene loads. No list (editor, or an export with preloading off) does nothing.
    void preloadRuntimeShaders();
    void saveBuildSettings();
    void selectBuildSettingsProfile(const fs::path& relativeProfilePath);
    void saveBuildSettingsProfileAs(const std::string& profileName);
    void duplicateBuildSettingsProfile(const std::string& profileName);
    bool deleteBuildSettingsProfile(const std::string& profileName);
    bool addSceneToBuildSettings(const std::string& sceneName, bool enabled);
    fs::path resolveSplashImagePath() const;
    void applyBuildWindowTitle();
    void loadAutoStartConfig();
    void applyAutoStartMode();
    bool isCursorWindowAlive(GLFWwindow* window) const;
    void sampleCapturedMouse();
    void applyMouseCapture();
    void updateRuntimeMouseCapture();
    void updateRuntimeCursorImage();
    GLFWcursor* getRuntimeCursor(float contentScale);
    // Particle Systems: one simulation step per frame on game time (edit-mode preview
    // included), after scripts, physics and transforms have moved the emitters.
    void updateParticleSystems(float dt);
    // Reads a system's material and its texture's .spritesheet clips into runtime fields.
    void refreshParticleAssets(SceneObject& obj, double now);
    void startExportBuild(const fs::path& outputDir, bool runAfter);
    void pollExportBuild();

public:
    struct AndroidBuildRequest {
        std::string projectPath;
        std::string abi = "arm64-v8a";
        std::string outputApk;
        std::string outputDir;
        bool debug = false;
        bool editor = false;
    };
    int buildAndroidApkHeadless(const AndroidBuildRequest& request, std::string& error);
    // --build-desktop: exports the project for the platform the editor runs on, without a window.
    int buildDesktopHeadless(const std::string& projectPath, const std::string& outputDir, std::string& error);
    int buildBareAndroidApk(const AndroidBuildRequest& request, std::string& error);
private:

    void renderFileBrowserToolbar();
    void renderFileBrowserBreadcrumb();
    void renderFileBrowserGridView();
    void renderFileBrowserListView();
    void renderFileContextMenu(const fs::directory_entry& entry);
    void handleFileDoubleClick(const fs::directory_entry& entry);
    void openScriptInEditor(const fs::path& path);
    bool createScriptAsset(ScriptScaffoldKind kind,
                           const std::string& requestedName,
                           const fs::path& preferredDirectory,
                           fs::path& outPath,
                           ScriptLanguage& outLanguage,
                           std::string& outManagedType,
                           std::string& error);
    ImVec4 getFileCategoryColor(FileCategory category) const;
    const char* getFileCategoryIconText(FileCategory category) const;

    // Project/scene management
    void createNewProject(const char* name, const char* location);
    void loadRecentScenes();
    bool saveCurrentScene(bool allowLegacyUpgradePrompt = true);
    void saveProjectPreview();
    fs::path getProjectPreviewPath(const fs::path& projectPathOrFile) const;
    void loadScene(const std::string& sceneName);
    void createNewScene(const std::string& sceneName);
    void applySceneTimeOfDay(float timeOfDay);
    float getSceneTimeOfDay();
    void applySceneSkyboxSettings(const SkyboxSettings& settings);
    struct GIBakeJob { int configId = -1; int variant = -1; };   // configId -1 = the whole scene
    std::vector<GIBakeJob> giBakeQueue;
    size_t giBakeQueueTotal = 0;
    void requestGIBakeArea(int configId, int variant = -1);      // -1 = every variant
    void requestGIBakeAllAreas();
#if !MODULARITY_RUNTIME_ONLY
    // Baked GI (Environment panel "Bake GI"): runs a requested bake at a safe point in the frame,
    // saves it under Assets/Baked/GI/ and points the scene at it. MODU_GI_BAKE_ON_LOAD=1 requests
    // one after a project loads; MODU_GI_EXIT_AFTER_BAKE=1 then saves the scene and quits.
    void updateGIBake();
    bool runGIBakeJob(const GIBakeJob& job, std::string& message);
    // Progress window shown while a GI bake holds the main loop. It has its own ImGui context, so
    // the editor's windows and docking never see the frames it draws.
    struct GIBakeOverlay {
        ImGuiContext* context = nullptr;
        GLuint background = 0;          // the editor's last frame
        int width = 0, height = 0;      // of the background, in framebuffer pixels
        bool captured = false;
        double lastDraw = 0.0;
        int stickyKeys = 0, stickyButtons = 0;
    };
    GIBakeOverlay giBakeOverlay;
    void captureGIBakeBackground(int width, int height);
    void beginGIBakeOverlay();
    bool drawGIBakeOverlay(const std::string& title, float fraction, double elapsed, size_t jobNumber);  // false = cancel
    void endGIBakeOverlay();
#endif
    SkyboxSettings getSceneSkyboxSettings() const;
    bool requestSceneSave(const std::string& destinationSceneName,
                          PendingScenePostAction postAction,
                          const std::string& postActionPayload,
                          bool allowLegacyUpgradePrompt = true);
    bool performSceneSaveRequest(const std::string& destinationSceneName,
                                 PendingScenePostAction postAction,
                                 const std::string& postActionPayload,
                                 bool allowLegacyUpgradePrompt);
    bool executeSceneSave(const std::string& destinationSceneName,
                          SceneSerializer::SavePreference preference,
                          bool moveLegacySourceToCompatibility);
    void continuePendingScenePostAction();
    void resetPendingSceneSaveRequest();
    void initializeNewSceneSerializationState(const fs::path& sourcePath = {});
    void performLoadScene(const std::string& sceneName);
    void performCreateNewScene(const std::string& sceneName);
    void performCloseProject();
    void releaseProjectResources();
    bool projectClosePending = false;
    void clearFileBrowserPreviews();

    // Scene object management
    void addObject(ObjectType type, const std::string& baseName);
    void duplicateSelected();
    void copySelected();
    void pasteClipboard();
    void selectAllObjects();
    void deleteSelected();
    void setParent(int childId, int parentId, int beforeSiblingId = -1, bool recordUndo = true);
    void dropHierarchyObjects(int draggedId, int parentId, int beforeSiblingId = -1);
    void selectHierarchyRange(int firstId, int lastId);
    void loadMaterialFromFile(SceneObject& obj);
    void saveMaterialToFile(const SceneObject& obj);
    // A .mat is a shared asset: every SceneOBJ whose materialPath names it shows its values.
    // These keep the open scene in step when the asset is edited from either inspector.
    static void applyMaterialFileData(SceneObject& obj, const MaterialFileData& data);
    static MaterialFileData materialFileDataFromObject(const SceneObject& obj);
    // Copies `data` onto every object using `materialPath`, except `skipObjectId`. Returns how many.
    int propagateMaterialAsset(const std::string& materialPath, const MaterialFileData& data,
                               int skipObjectId = -1);
    bool loadMaterialLook(const std::string& path, SceneObject& look) const;
    int countMaterialAssetUsers(const std::string& materialPath) const;
    bool materialPathsMatch(const std::string& a, const std::string& b) const;
    // Where a material path actually lives on disk. Scenes store project-relative paths, and
    // the editor's working directory is its build folder, so opening one as-is fails.
    fs::path resolveMaterialAssetPath(const std::string& rawPath) const;
    SceneSnapshot captureSceneSnapshot() const;
    void restoreSceneSnapshot(SceneSnapshot snap);
    void pushUndoSnapshot(SceneSnapshot snap, const char* reason = "");
#if !MODULARITY_RUNTIME_ONLY
    void renderAssemblageWindow();
    void renderAssemblageViewportOverlay(const ImVec2& overlayPos,
                                         const ImVec2& overlaySize,
                                         bool viewportHovered);
    SceneObject* getActiveAssemblageRoot();
    bool resolveAssemblageEditTarget(std::string& outAssetPath,
                                     Assemblage::Asset*& outAsset,
                                     int& outLayerId);
    void beginAssemblageStroke(const char* label);
    bool applyAssemblageCell(int cellX, int cellY, uint32_t value);
    void endAssemblageStroke();
    void applyAssemblageEdit(const AssemblageEditRecord& record, bool forward);
    void assemblageFloodFill(int cellX, int cellY, uint32_t value);
    void assemblageFillRect(glm::ivec2 a, glm::ivec2 b, uint32_t value);
    void assemblageDrawLine(glm::ivec2 a, glm::ivec2 b, uint32_t value);
    void assemblageCopySelection();
    void assemblagePasteAt(glm::ivec2 origin);
    uint32_t resolveAssemblageBrushCell();
    void addAssemblageTilesFromImage(const std::string& droppedPath);
    int createAssemblageInScene(const std::string& name);
    int addAssemblageLayer(const std::string& name);
    void removeAssemblageLayer(int layerId);
    void syncAssemblageLayerObjects(int rootObjectId);
    bool saveDirtyAssemblages(std::string& outError);
#endif  // !MODULARITY_RUNTIME_ONLY
    void syncAssemblageProjectRoot();
    void recordState(const char* reason = "");
    bool saveDirtyMeshEditAssetForSceneSave();
    void capturePlayModeSnapshot();
    void restorePlayModeSnapshot();
    void undo();
    void redo();

    // Console/logging
    void addConsoleMessage(const std::string& message, ConsoleMessageType type);

    void updateNetworking(float delta);
    // Streams the scene's World component (src/World) around the viewer and feeds the renderer.
    void updateWorldStreaming(const SceneObject* runtimeCamera);
    void resetWorldStreaming();
    std::unique_ptr<World::Streamer> worldStreamer;
    std::vector<World::VegetationProto> worldVegetationKinds;
    double nextWorldLogTime = 0.0;
    Net::NetworkSession networkSession;
    bool networkSessionActive = false;
    // Spawn / despawn effects playing on networked objects (see Network Manager). Keyed by
    // the object's instance id; updateNetworkEffects animates SceneObject::spawnFx.
    struct NetworkEffectRun {
        std::string instanceId;
        float elapsed = 0.0f;
        float duration = 1.0f;
        bool outgoing = false;
        float startVisible = 1.0f;
        float visible = 0.0f;
    };
    std::vector<NetworkEffectRun> networkEffects;
    NetworkManagerComponent networkFxSettings;
    void beginNetworkEffect(const std::string& instanceId, bool outgoing);
    void updateNetworkEffects(float delta);
    std::unordered_map<std::string, fs::path> moduObjAssetIndex;
    std::string moduObjAssetIndexRoot;
    ModuObj::AssetCache moduObjAssetCache;
    void rebuildModuObjAssetIndex();
    void logToConsole(const std::string& message);
    void showEditorToast(const std::string& message,
                         ConsoleMessageType type = ConsoleMessageType::Info,
                         double holdSeconds = 1.8);
    void showEditorProgressToast(const std::string& title,
                                 const std::string& detail,
                                 float progress01,
                                 ConsoleMessageType type = ConsoleMessageType::Info);
    void finishEditorProgressToast(const std::string& message,
                                   ConsoleMessageType type,
                                   double holdSeconds = 2.6);

    // Material helpers
    bool loadMaterialData(const std::string& path, MaterialProperties& props,
                          std::string& albedo, std::string& overlay,
                          std::string& normal, bool& useOverlay,
                          std::string* shaderPackOut = nullptr,
                          std::string* vertexShaderOut = nullptr,
                          std::string* fragmentShaderOut = nullptr,
                          std::string* metallicRoughnessOut = nullptr,
                          std::string* metallicMapOut = nullptr,
                          std::string* roughnessMapOut = nullptr,
                          std::string* opacityMapOut = nullptr,
                          std::string* emissiveOut = nullptr,
                          std::string* occlusionOut = nullptr,
                          std::string* heightOut = nullptr);
    bool saveMaterialData(const std::string& path, const MaterialProperties& props,
                          const std::string& albedo, const std::string& overlay,
                          const std::string& normal, bool useOverlay,
                          const std::string& shaderPack,
                          const std::string& vertexShader,
                          const std::string& fragmentShader,
                          const std::string* metallicRoughness = nullptr,
                          const std::string* metallicMap = nullptr,
                          const std::string* roughnessMap = nullptr,
                          const std::string* opacityMap = nullptr,
                          const std::string* emissive = nullptr,
                          const std::string* occlusion = nullptr,
                          const std::string* height = nullptr);
    bool applyTextureAssetToObject(SceneObject& obj, const fs::path& texturePath);

    bool runToolCommand(const std::string& command, std::string& output) const;
    std::string findBlenderExecutable() const;
    bool transcodeExrViaBlender(const fs::path& exrPath, std::string& outError);
    int transcodeProjectExrTextures();
    int autoAssignProjectMaterialMaps();
    bool hasInstalledPackage(const char* id) const;
    bool hasSpriteEditorPackage() const;
    bool hasSpritesheetPackage() const;
    bool has2DWorldPackage() const;
    bool hasMeshBuilderPackage() const;
    bool hasScriptingWindowPackage() const;
    bool hasVulkanPipelinePackage() const;
    void clampOptionalPackageState(bool logMissingRenderer = false);

    // ImGui setup
    void setupImGui();
    bool initRenderer();
    bool initVulkanRenderer();
    Modularity::GraphicsBackend resolveRequestedBackend() const;
    bool usingVulkan() const { return graphicsBackend == Modularity::GraphicsBackend::Vulkan; }
    void onWindowResized(int width, int height);
    void waitForBackgroundJobs();

public:
    Engine() = default;
    ~Engine();
#if !MODULARITY_RUNTIME_ONLY
    void setVREditorMode(bool enabled) { vrEditor.requested = enabled; }

    void setAutoShotConfig(const AutoShotConfig& config) { autoShot_ = config; }
    int autoShotExitCode() const { return autoShotExitCode_; }
#endif

    void setStartupProjectPath(const std::string& path);
    bool init();
    void run();
    void shutdown();
    SceneObject* findObjectByName(const std::string& name);
    SceneObject* findObjectById(int id);
    bool propagateObjectRenameReferences(const std::string& oldName,
                                         const std::string& newName,
                                         int renamedObjectId = -1);
    bool loadPixelSpriteDocument(const fs::path& imagePath);
    bool savePixelSpriteDocument();
    fs::path resolveScriptBinary(const fs::path& sourcePath);
    fs::path resolveManagedAssembly(const fs::path& sourcePath);
    fs::path getManagedProjectPath() const;
    fs::path getManagedOutputDll() const;
    void compileManagedScripts();
    void markProjectDirty();
    // Runtime weather control for scripts: changes the live scene weather only. No undo
    // record, no dirty flag, nothing saved; mode is a WeatherMode value (0 Clear .. 4
    // Thunderstorm), intensity 0..1. Setting a mode also turns weather on.
    bool setRuntimeWeather(int mode, float intensity);
    bool getRuntimeWeather(int& mode, float& intensity) const;
    // Runtime graphics options for scripts (ABI 86). In-memory only: never saves the project or
    // marks it dirty. In the editor the first change during play snapshots graphics/skybox
    // settings and restoreRuntimeGraphicsSnapshot() puts them back when play stops.
    float getRuntimeGraphicsOption(const std::string& key) const;
    bool setRuntimeGraphicsOption(const std::string& key, float value);
    bool applyRuntimeGraphicsPreset(int preset);
    void restoreRuntimeGraphicsSnapshot();
    // Screen border (ABI 91): the game shown inside a larger border canvas (project
    // screenBorder* settings; scripts drive it through ScriptContext::ScreenBorder*).
    ScreenBorderSystem& getScreenBorder() { return screenBorder; }
    const ProjectScreenBorderSettings& getProjectScreenBorderSettings() const {
        return projectManager.currentProject.screenBorderSettings;
    }
    // Syncs the project defaults, advances fades/animation once per frame, and returns
    // where the game and border go inside a viewport panel. Used by the player and the
    // editor Game view; layout.active is false when no border is shown.
    ScreenBorderLayout updateScreenBorderLayout(ImVec2 panelMin, ImVec2 panelSize,
                                                int gameWidth, int gameHeight);
#if !MODULARITY_RUNTIME_ONLY
    struct RuntimeGraphicsSnapshot {
        bool valid = false;
        ProjectGraphicsSettings graphics;
        SkyboxSettings skybox;
        float masterVolume = 1.0f;
    } runtimeGraphicsSnapshot;
#endif
    void beginRuntimeGraphicsChange();
    // Script-accessible logging wrapper
    void addConsoleMessageFromScript(const std::string& message, ConsoleMessageType type);
    fs::path resolveProjectPathFromScript(const std::string& rawPath) const;
    fs::path getProgramRootPathFromScript() const;
    fs::path getEngineDocsRootPathFromScript() const;
    fs::path getPersistentDataPathFromScript(const std::string& subFolder) const;
    std::string getSelectedFilePathFromScript() const;
    std::string getSelectedObjectInfoFromScript() const;
    std::string getSceneHierarchyFromScript(int maxObjects = 0) const;
    int  createSceneObjectFromScript(const std::string& type, const std::string& name, int parentId);
    bool deleteSceneObjectFromScript(int objectId);
    bool renameSceneObjectFromScript(int objectId, const std::string& name);
    bool setSceneObjectParentFromScript(int objectId, int parentId);
    bool setSceneObjectTransformFromScript(int objectId, const glm::vec3& position,
                                           const glm::vec3& rotationDeg, const glm::vec3& scale);
    bool setSceneObjectEnabledFromScript(int objectId, bool enabled);
    bool addObjectComponentFromScript(int objectId, const std::string& component);
    bool attachObjectScriptFromScript(int objectId, const std::string& scriptPath);
    std::string getProjectNameFromScript() const;
    std::string getCurrentSceneNameFromScript() const;
    std::string httpPostFromScript(const std::string& url, const std::string& contentType,
                                   const std::string& body, const std::string& headers);
    int startHttpPostFromScript(const std::string& url, const std::string& contentType,
                                const std::string& body, const std::string& headers, bool stream);
    bool pollHttpPostFromScript(int requestId, std::string& outChunk, bool& outDone, bool& outSuccess);
    void cancelHttpPostFromScript(int requestId);
    int startProcessFromScript(const std::string& command, const std::string& workingDir,
                               bool interactive);
    bool writeProcessStdinFromScript(int processId, const std::string& data);
    bool pollProcessFromScript(int processId, std::string& outChunk, bool& outDone,
                               bool& outSuccess, int& outExitCode);
    void cancelProcessFromScript(int processId);
    std::string runProcessBlockingFromScript(const std::string& command,
                                             const std::string& workingDir,
                                             int timeoutMs, int* exitCode);
    bool readProcessLineFromScript(int processId, std::string& outLine, int timeoutMs);
    std::string readFileTextFromScript(const std::string& path) const;
    std::string readFileBase64FromScript(const std::string& path, size_t maxBytes = 16 * 1024 * 1024) const;
    bool writeFileTextFromScript(const std::string& path, const std::string& content);
    bool deleteFileFromScript(const std::string& path);
    std::string listFilesFromScript(const std::string& path, bool recursive, int maxEntries) const;
    std::string searchFilesFromScript(const std::string& root, const std::string& query, int maxResults) const;
    // Script inspector entry points (ScriptContext::DrawObjectReferenceField/DrawAssetReferenceField).
    bool drawScriptObjectReferenceField(ScriptContext& ctx, const char* label, std::string& objectRef,
                                        const char* typeName, int requiredComponent);
    bool drawScriptAssetReferenceField(const char* label, std::string& assetPath, int assetKind,
                                       const char* typeName);
    ImTextureID getUIImageTextureFromScript(const std::string& path, int* outWidth = nullptr, int* outHeight = nullptr);
    bool saveProjectFromScript();
    // Runtime input queries for script helpers.
    bool isRuntimeKeyDown(int key) const;
    bool isRuntimeMouseDown(int button) const;
    glm::vec2 getRuntimeMouseDelta() const;
    // The game only captures the mouse (hidden + locked) while something steers with it:
    // an enabled PlayerController, or a script that asked within the last couple of frames
    // (ScriptContext::ApplyMouseLook asks while it is applying). Menus and 2D games that
    // never ask keep a visible pointer, and a capture nobody asks for any more is released.
    void requestRuntimeMouseCapture();
    bool runtimeWantsMouseCapture() const;
    bool isRuntimeMouseCaptured() const { return isPlaying && gameViewCursorLocked; }
    // Replace the OS pointer with an image while it is visible over the running game.
    // Hotspot is a 0..1 fraction of the image, height is in pixels at 100% display scale.
    // Sticky until cleared or play stops; repeating the same call each frame is free.
    void setRuntimeCursorImage(const std::string& path, float hotspotX, float hotspotY, float heightPx);
    void clearRuntimeCursorImage();
    int getSelectedObjectId() const;
    // Script-accessible physics helpers
    bool setRigidbodyVelocityFromScript(int id, const glm::vec3& velocity);
    bool getRigidbodyVelocityFromScript(int id, glm::vec3& outVelocity);
    bool getRigidbodyPoseFromScript(int id, glm::vec3& outPosition,
                                    glm::vec3& outRotationDeg);
    bool setContinuousCollisionDetectionFromScript(int id, bool enabled);
    int getObjectContactCountFromScript(int id) const;
    bool areObjectsTouchingFromScript(int a, int b) const;
    bool getContactNormalFromScript(int id, glm::vec3& outNormal) const;
    // Surface tag (MaterialSlots.h) of `id` at a world point, or where `touchingId` touches it.
    std::string getSurfaceTagFromScript(int id, const glm::vec3& worldPoint);
    std::string getContactTagFromScript(int id, int touchingId);
    bool setObjectsCollisionIgnoredFromScript(int a, int b, bool ignored);
    bool setRigidbodyAngularVelocityFromScript(int id, const glm::vec3& velocity);
    bool getRigidbodyAngularVelocityFromScript(int id, glm::vec3& outVelocity);
    bool teleportPhysicsActorFromScript(int id, const glm::vec3& position, const glm::vec3& rotationDeg);
    float getProjectGravityScaleFromScript() const;
    float getPhysicsFixedTimestepFromScript() const;
    void setProjectGravityScaleFromScript(float scale);
    bool addRigidbodyForceFromScript(int id, const glm::vec3& force);
    bool addRigidbodyImpulseFromScript(int id, const glm::vec3& impulse);
    bool addRigidbodyTorqueFromScript(int id, const glm::vec3& torque);
    bool addRigidbodyAngularImpulseFromScript(int id, const glm::vec3& impulse);
    bool setRigidbodyYawFromScript(int id, float yawDegrees);
    bool addRigidbodyForceAtPositionFromScript(int id, const glm::vec3& force, const glm::vec3& worldPoint);
    bool addRigidbodyImpulseAtPositionFromScript(int id, const glm::vec3& impulse, const glm::vec3& worldPoint);
    bool getRigidbodyPointVelocityFromScript(int id, const glm::vec3& worldPoint, glm::vec3& outVelocity) const;
    bool getRigidbodyCenterOfMassFromScript(int id, glm::vec3& outWorldCenterOfMass) const;
    bool getRigidbodyPhysicsPoseFromScript(int id, glm::vec3& outPosition, glm::quat& outRotation) const;
    bool getRigidbodyMassFromScript(int id, float& outMassKg) const;
    bool raycastClosestIgnoringFromScript(const glm::vec3& origin, const glm::vec3& dir, float distance,
                                          int ignoreId, bool skipSensors,
                                          glm::vec3* hitPos, glm::vec3* hitNormal, float* hitDistance,
                                          int* hitObjectId, float* hitFriction) const;
    // Last rendered game frame: draw calls/triangles of the game view pass, wall frame time,
    // and GPU frame time from the profiler's timer query (-1 when none is available).
    void getRenderStatsFromScript(int& drawCalls, int& triangles, float& cpuFrameMs, float& gpuFrameMs) const;
    bool raycastClosestFromScript(const glm::vec3& origin, const glm::vec3& dir, float distance,
                                  int ignoreId, glm::vec3* hitPos, glm::vec3* hitNormal,
                                  float* hitDistance, int* hitActorId = nullptr,
                                  glm::vec3* hitActorVelocity = nullptr,
                                  float* hitStaticFriction = nullptr,
                                  float* hitDynamicFriction = nullptr) const;
    // Audio control exposed to scripts
    bool playAudioFromScript(int id);
    bool stopAudioFromScript(int id);
    bool setAudioLoopFromScript(int id, bool loop);
    // markDirty=false is the per-frame runtime path (ScriptContext::SetObjectAudioVolume).
    bool setAudioVolumeFromScript(int id, float volume, bool markDirty = true);
    bool setAudioPitchFromScript(int id, float pitch);
    bool setAudioClipFromScript(int id, const std::string& path);
    bool playAudioOneShotFromScript(int id, const std::string& clipPath, float volumeScale = 1.0f);
    // Microphone capture lives on AudioSystem (requestMicrophone / getMicrophoneLevel ...).
    AudioSystem& getAudioSystem() { return audio; }
    bool hasAnimationFromScript(int id) const;
    bool playAnimationFromScript(int id, bool restart = true);
    bool stopAnimationFromScript(int id, bool resetTime = true);
    bool pauseAnimationFromScript(int id, bool pause);
    bool reverseAnimationFromScript(int id, bool restartIfStopped = true);
    bool setAnimationTimeFromScript(int id, float timeSeconds);
    float getAnimationTimeFromScript(int id) const;
    bool isAnimationPlayingFromScript(int id) const;
    bool setAnimationLoopFromScript(int id, bool loop);
    bool setAnimationPlaySpeedFromScript(int id, float speed);
    bool setAnimationPlayOnAwakeFromScript(int id, bool playOnAwake);
    // Blend shapes of the object's mesh, or null when it has none.
    const std::vector<OBJLoader::LoadedMesh::BlendShape>* getBlendShapes(const SceneObject& obj) const;
    // Weight in percent. Also moves the sibling objects that hold the other materials of the
    // same mesh. False when the object's mesh has no such shape. Does not mark the project dirty.
    bool setBlendShapeWeight(int id, const std::string& name, float weight);
    void syncLocalTransform(SceneObject& obj);
    const std::vector<SceneObject>& getSceneObjects() const { return sceneObjects; }
    // Script-facing access to the live session. Scripts never name a Net:: type
    // themselves - ScriptContext's Network* methods are the only callers, and they
    // flatten everything to ints, floats and strings before it reaches a script.
    Net::NetworkSession& getNetworkSession() { return networkSession; }
    const Net::NetworkSession& getNetworkSession() const { return networkSession; }
    bool isNetworkSessionActive() const { return networkSessionActive; }
    const std::vector<UIStylePreset>& getUIStylePresets() const { return uiStylePresets; }
    const std::vector<UIFontCatalogEntry>& getUIFontCatalog() const { return uiFontCatalog; }
    const std::string& getEditorUIFontAsset() const { return uiEditorFontAsset; }
    void registerUIStylePresetFromScript(const std::string& name, const ImGuiStyle& style, bool replace = false);
    void setFrameRateCapFromScript(bool enabled, float cap);
};
