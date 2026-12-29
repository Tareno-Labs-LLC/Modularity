#pragma once
#include "MaterialShaderParameters.h"

#include "ScriptSdkCommon.h"
#include "Lighting2DTypes.h"
#include "AudioFX.h"
#include "ReverbEnvironment.h"
#include "TexelSplatSettings.h"
#include <algorithm>
#include <cmath>
#include <atomic>
#include <cstdint>
#include <memory>
#include <string_view>
#include <type_traits>
#include <unordered_set>
#include <vector>

enum class ObjectType {
    Cube = 0,
    Sphere = 1,
    Capsule = 2,
    OBJMesh = 3,
    Model = 4,        // New type for Assimp-loaded models (FBX, GLTF, etc.)
    DirectionalLight = 5,
    PointLight = 6,
    SpotLight = 7,
    AreaLight = 8,
    Camera = 9,
    PostFXNode = 10,
    Mirror = 11,
    Plane = 12,
    Torus = 13,
    Sprite = 14,      // 3D quad sprite (lit/unlit with material)
    Sprite2D = 15,    // Screen-space sprite
    Canvas = 16,      // UI canvas root
    UIImage = 17,
    UISlider = 18,
    UIButton = 19,
    UIText = 20,
    Empty = 21,
    Sprite25D = 22,
    Light2D = 23,
    ShadowCaster2D = 24,
    ParticleSystem2D = 25,
    ReflectionCast = 26
};

enum class RenderType {
    None = 0,
    Cube = 1,
    Sphere = 2,
    Capsule = 3,
    OBJMesh = 4,
    Model = 5,
    Mirror = 6,
    Plane = 7,
    Torus = 8,
    Sprite = 9
};

enum class UIElementType {
    None = 0,
    Canvas = 1,
    Image = 2,
    Slider = 3,
    Button = 4,
    Text = 5,
    Sprite2D = 6,
    Panel = 7, InputField, Toggle, RadioGroup, ProgressBar, RangeSlider,
    Separator, SearchField, ScrollView, Scrollbar, Dropdown, ListView,
    GridView, TreeView, MultiColumnListView, TabView, Foldout, Toolbar,
    Breadcrumb, MenuBar, PopupMenu, Modal, ColorPicker, NumericField,
    Vector2Field, Vector3Field, Vector4Field, EnumDropdown, ReorderableList,
    ObjectField, LogView, SplitView, PropertyGrid, FileBrowser, Tooltip, DockContainer
};

// Append-only scene IDs. Layout is independent of the visual/control type.
enum class UILayoutMode { None = 0, Horizontal, Vertical, Grid };

inline bool IsExtendedUIType(UIElementType type) {
    return type >= UIElementType::Panel && type <= UIElementType::DockContainer;
}
inline bool ClipsUIChildren(const struct UIElementComponent& ui);

struct MaterialProperties {
    enum class TextureFilter {
        Bilinear = 0,
        Point = 1
    };

    glm::vec3 color = glm::vec3(1.0f);
    float alpha = 1.0f;
    float ambientStrength = 0.2f;
    float specularStrength = 0.5f;
    float shininess = 32.0f;
    float normalMapIntensity = 1.0f;
    float textureMix = 0.3f;  // Blend factor between albedo and overlay
    glm::vec2 uvTiling = glm::vec2(1.0f);
    glm::vec2 uvOffset = glm::vec2(0.0f);
    TextureFilter textureFilter = TextureFilter::Bilinear;
    float scrollSpeed = 0.5f;
    glm::vec2 scrollDirection = glm::vec2(1.0f, 0.3f);
    bool uvScrollEnabled = false;

    glm::vec3 cloudColor = glm::vec3(0.85f, 0.36f, 0.96f);
    glm::vec3 cloudSkyColor = glm::vec3(0.10f, 0.02f, 0.14f);
    float cloudScale = 3.0f;
    float cloudCoverage = 0.5f;
    float cloudSoftness = 0.35f;
    int cloudDetail = 5;
    float cloudSpeed = 0.15f;
    float cloudWarp = 0.35f;
    float cloudHighlight = 1.35f;
    float cloudStars = 0.0f;
    float cloudHorizon = 0.0f;

    bool pbrEnabled = false;
    float metallic = 0.0f;
    float roughness = 0.5f;
    float occlusionStrength = 1.0f;
    // Clear lacquer over the base layer (car paint, varnish): a second GGX lobe
    // with a fixed F0 of 0.04. 0 leaves the material exactly as before. Only the
    // PBR path reads these.
    float clearcoat = 0.0f;
    float clearcoatRoughness = 0.04f;

    glm::vec3 emissionColor = glm::vec3(1.0f);
    float emissionStrength = 0.0f;

    float alphaCutoff = 0.0f;

    float heightScale = 0.0f;
    int parallaxSteps = 32;
    bool parallaxInvertHeight = false;

    MaterialShaderParameters shaderParameters;
    bool usesProjectShader() const { return shaderParameters.profileId != 0; }

};

// The renderer compares and hashes materials as raw bytes (refreshMaterials'
// memcmp), so nothing here may own heap memory.
static_assert(std::is_trivially_copyable<MaterialProperties>::value,
              "MaterialProperties must stay trivially copyable");

enum class LightType {
    Directional = 0,
    Point = 1,
    Spot = 2,
    Area = 3
};

enum class ReflectionCastUpdateMode {
    EveryFrame = 0,
    FirstFrame = 1
};

enum class UIAnchor {
    Center = 0,
    TopLeft = 1,
    TopRight = 2,
    BottomLeft = 3,
    BottomRight = 4
};

enum class UITextHAlign {
    Left = 0,
    Center = 1,
    Right = 2
};

enum class UITextVAlign {
    Top = 0,
    Middle = 1,
    Bottom = 2
};

enum class UISliderStyle {
    ImGui = 0,
    Fill = 1,
    Circle = 2,
    Vertical = 3,
    Ring = 4,
    Stepped = 5
};

enum class UIButtonStyle {
    ImGui = 0,
    Outline = 1
};

enum class ReverbPreset {
    Room = 0,
    LivingRoom = 1,
    Hall = 2,
    Forest = 3,
    Custom = 4
};

enum class ReverbZoneShape {
    Box = 0,
    Sphere = 1
};

enum class AudioRolloffMode {
    Logarithmic = 0,
    Linear = 1,
    Exponential = 2,
    Custom = 3
};

enum class AnimationInterpolation {
    Linear = 0,
    SmoothStep = 1,
    EaseIn = 2,
    EaseOut = 3,
    EaseInOut = 4,
    Step = 5,
    Cubic = 6
};

enum class AnimationCurveMode {
    Preset = 0,
    Bezier = 1
};

struct AnimationKeyframe {
    float time = 0.0f;
    glm::vec3 position = glm::vec3(0.0f);
    glm::vec3 rotation = glm::vec3(0.0f);
    glm::vec3 scale = glm::vec3(1.0f);
    AnimationInterpolation interpolation = AnimationInterpolation::SmoothStep;
    AnimationCurveMode curveMode = AnimationCurveMode::Preset;
    glm::vec2 bezierIn = glm::vec2(0.25f, 0.0f);
    glm::vec2 bezierOut = glm::vec2(0.75f, 1.0f);
};

struct AnimationEvent {
    float time = 0.0f;
    std::string eventId;
    std::string payload;
};

struct AnimationPropertyKeyframe {
    float time = 0.0f;
    float value = 0.0f;
    AnimationInterpolation interpolation = AnimationInterpolation::SmoothStep;
    AnimationCurveMode curveMode = AnimationCurveMode::Preset;
    glm::vec2 bezierIn = glm::vec2(0.25f, 0.0f);
    glm::vec2 bezierOut = glm::vec2(0.75f, 1.0f);
};

struct AnimationPropertyTrack {
    bool enabled = true;
    std::string path;
    std::string label;
    float defaultValue = 0.0f;
    std::vector<AnimationPropertyKeyframe> keyframes;
};

struct AnimationClipSlot {
    std::string name;
    std::string assetPath;
};

struct AnimationComponent {
    bool enabled = true;
    std::string clipAssetPath;
    std::vector<AnimationClipSlot> clips;
    int activeClipIndex = -1;
    float clipLength = 2.0f;
    float playSpeed = 1.0f;
    bool loop = true;
    bool playOnAwake = true;
    bool applyOnScrub = true;
    bool runtimePlaying = false;
    bool runtimePaused = false;
    float runtimeTime = 0.0f;
    float runtimeDirection = 1.0f;
    bool runtimeInitialized = false;
    std::string runtimeClipPath;
    std::vector<AnimationKeyframe> keyframes;
    std::vector<AnimationEvent> events;
    std::vector<AnimationPropertyTrack> tracks;
};

inline std::string AnimationClipNameFromPath(const std::string& assetPath) {
    if (assetPath.empty()) return "Animation";
    fs::path path(assetPath);
    std::string stem = path.stem().string();
    if (!stem.empty()) return stem;
    std::string fileName = path.filename().string();
    if (!fileName.empty()) return fileName;
    return "Animation";
}

inline int AnimationGetActiveClipIndex(const AnimationComponent& animation) {
    if (animation.clips.empty()) return -1;
    if (animation.activeClipIndex >= 0 &&
        animation.activeClipIndex < static_cast<int>(animation.clips.size())) {
        return animation.activeClipIndex;
    }
    if (!animation.clipAssetPath.empty()) {
        for (int i = 0; i < static_cast<int>(animation.clips.size()); ++i) {
            if (animation.clips[i].assetPath == animation.clipAssetPath) {
                return i;
            }
        }
    }
    return 0;
}

inline const AnimationClipSlot* AnimationGetActiveClip(const AnimationComponent& animation) {
    const int index = AnimationGetActiveClipIndex(animation);
    if (index < 0 || index >= static_cast<int>(animation.clips.size())) return nullptr;
    return &animation.clips[index];
}

inline AnimationClipSlot* AnimationGetActiveClip(AnimationComponent& animation) {
    const int index = AnimationGetActiveClipIndex(animation);
    if (index < 0 || index >= static_cast<int>(animation.clips.size())) return nullptr;
    return &animation.clips[index];
}

inline std::string AnimationGetActiveClipAssetPath(const AnimationComponent& animation) {
    const AnimationClipSlot* clip = AnimationGetActiveClip(animation);
    if (clip) return clip->assetPath;
    return animation.clipAssetPath;
}

inline std::string AnimationGetActiveClipName(const AnimationComponent& animation) {
    const AnimationClipSlot* clip = AnimationGetActiveClip(animation);
    if (clip == nullptr) {
        if (!animation.clipAssetPath.empty()) {
            return AnimationClipNameFromPath(animation.clipAssetPath);
        }
        return {};
    }
    if (!clip->name.empty()) return clip->name;
    return AnimationClipNameFromPath(clip->assetPath);
}

inline void NormalizeAnimationClipSlots(AnimationComponent& animation) {
    if (!animation.clipAssetPath.empty()) {
        bool foundLegacyPath = false;
        for (AnimationClipSlot& clip : animation.clips) {
            if (clip.assetPath == animation.clipAssetPath) {
                foundLegacyPath = true;
            }
            if (clip.name.empty()) {
                clip.name = AnimationClipNameFromPath(clip.assetPath);
            }
        }
        if (!foundLegacyPath) {
            AnimationClipSlot clip;
            clip.assetPath = animation.clipAssetPath;
            clip.name = AnimationClipNameFromPath(clip.assetPath);
            animation.clips.push_back(std::move(clip));
        }
    } else {
        for (AnimationClipSlot& clip : animation.clips) {
            if (clip.name.empty()) {
                clip.name = AnimationClipNameFromPath(clip.assetPath);
            }
        }
    }

    if (animation.clips.empty()) {
        animation.activeClipIndex = -1;
        animation.clipAssetPath.clear();
        return;
    }

    int resolvedIndex = AnimationGetActiveClipIndex(animation);
    if (resolvedIndex < 0 || resolvedIndex >= static_cast<int>(animation.clips.size())) {
        resolvedIndex = 0;
    }
    animation.activeClipIndex = resolvedIndex;
    animation.clipAssetPath = animation.clips[resolvedIndex].assetPath;
}

// Duplicate, paste and prefab packaging append " (Copy)" to object names, sometimes
// more than once. Imported bone/node names never carry it, so skeletal binding and
// animation channel lookup compare against the name with those suffixes removed.
inline std::string_view StripDuplicateNameSuffixes(std::string_view name) {
    constexpr std::string_view kCopySuffix = " (Copy)";
    while (name.size() > kCopySuffix.size() &&
           name.substr(name.size() - kCopySuffix.size()) == kCopySuffix) {
        name.remove_suffix(kCopySuffix.size());
    }
    return name;
}

inline bool ImportedNodeNameMatches(std::string_view objectName, std::string_view importedName) {
    return objectName == importedName || StripDuplicateNameSuffixes(objectName) == importedName;
}

struct SkeletalAnimationComponent {
    bool enabled = true;
    bool useGpuSkinning = true;
    bool allowCpuFallback = true;
    bool useAnimation = false;
    int clipIndex = 0;
    float time = 0.0f;
    float playSpeed = 1.0f;
    bool loop = true;
    int skeletonRootId = -1;
    int maxBones = 128;
    // Never frustum-cull this skinned mesh (e.g. the player's own VR rig, which should
    // always draw however the IK has posed it). Serialized as skelAlwaysRender.
    bool alwaysRender = false;
    // Runtime only: mesh-local box enclosing the current skinned pose, rebuilt each frame
    // by Engine::updateSkinningMatrices. Culling uses it instead of the bind-pose box.
    bool poseBoundsValid = false;
    glm::vec3 poseBoundsMin{0.0f};
    glm::vec3 poseBoundsMax{0.0f};
    std::vector<std::string> boneNames;
    std::vector<int> boneNodeIds;
    std::vector<int> armatureNodeIds;
    std::vector<glm::mat4> inverseBindMatrices;
    std::vector<glm::mat4> finalMatrices;
};

// One blend shape (shape key / morph target) weight, in percent: 0 = off, 100 = the full shape.
// Weights are stored by name so they survive a re-export that reorders the shapes.
struct BlendShapeWeight {
    std::string name;
    float weight = 0.0f;
};

inline bool operator==(const BlendShapeWeight& a, const BlendShapeWeight& b) {
    return a.weight == b.weight && a.name == b.name;
}
inline bool operator!=(const BlendShapeWeight& a, const BlendShapeWeight& b) { return !(a == b); }

inline float FindBlendShapeWeight(const std::vector<BlendShapeWeight>& weights, const std::string& name) {
    for (const BlendShapeWeight& entry : weights) {
        if (entry.name == name) return entry.weight;
    }
    return 0.0f;
}

// Only non-zero weights are kept, so an object at rest stores (and saves) nothing.
inline void AssignBlendShapeWeight(std::vector<BlendShapeWeight>& weights, const std::string& name, float weight) {
    if (!std::isfinite(weight)) return;
    for (size_t i = 0; i < weights.size(); ++i) {
        if (weights[i].name != name) continue;
        if (weight == 0.0f) weights.erase(weights.begin() + static_cast<std::ptrdiff_t>(i));
        else weights[i].weight = weight;
        return;
    }
    if (weight != 0.0f) weights.push_back({name, weight});
}

enum class LightBakeMode { Mixed = 0, Baked = 1, Realtime = 2 };

struct LightComponent {
    LightType type = LightType::Point;
    glm::vec3 color = glm::vec3(1.0f);
    float intensity = 1.0f;
    float range = 10.0f;
    float edgeFade = 0.2f; // 0 = sharp cutoff, 1 = fully softened edges (area lights)
    // Spot
    float innerAngle = 15.0f;
    float outerAngle = 25.0f;
    // Area (rect) size in world units
    glm::vec2 size = glm::vec2(1.0f, 1.0f);
    bool castShadows = false;
    bool softShadows = true;
    float shadowBias = 0.02f;
    float shadowSoftness = 0.04f;
    int shadowResolution = 0; // 0 = use renderer default
    bool enabled = true;
    // Whether this light's shafts show in Volumetric Lighting (shadow casting lights only).
    // Sits in padding after `enabled`, so the layout native scripts compiled against holds.
    bool volumetric = true;
    // Shadow opacity (point/spot/area; directional shadows stay opaque).
    // 1 = full shadow, 0 = no shadow. With dynamicShadowOpacity on, the
    // opacity applies between min and max distance from the light, fading
    // to shadowOpacityOutside over fadeIn (inward of min) and fadeOut
    // (outward of max). A fade of 0 is a hard edge.
    float shadowOpacity = 1.0f;
    bool dynamicShadowOpacity = false;
    float shadowOpacityOutside = 1.0f;
    float shadowOpacityMinDistance = 0.0f;
    float shadowOpacityMaxDistance = 5.0f;
    float shadowOpacityFadeIn = 0.0f;
    float shadowOpacityFadeOut = 2.0f;
    // Baked GI interaction: see LightBakeMode. Only matters while baked GI is in use.
    LightBakeMode bakeMode = LightBakeMode::Mixed;
};

// One bake of a BakeConfig area, used while its condition object is enabled in the scene (for
// example the parent of the night lights). No condition object = the fallback variant.
struct BakeConfigVariant {
    std::string name = "Default";
    int conditionObjectId = -1;
    std::string bakePath;               // project-relative .modugi, written by the bake
};

// Put on the parent of an area to bake it into its own GI probe grid, separate from the scene
// bake and from other areas. Invariable meshes under it sample that grid; see docs/BakedGI.md.
struct BakeConfigComponent {
    bool enabled = true;
    std::string tag;                    // names the area in the editor and in its bake files
    float probeSpacing = 0.0f;          // metres; 0 = the Environment panel's Probe Spacing
    int resolution = 0;                 // voxel resolution; 0 = the Environment panel's
    bool includeSurroundings = true;    // geometry and lights outside the area affect its light
    bool keepVariantsLoaded = true;     // all variants stay in video memory for instant switching
    std::vector<BakeConfigVariant> variants = std::vector<BakeConfigVariant>(1);
};

struct ReflectionCastComponent {
    bool enabled = true;
    ReflectionCastUpdateMode updateMode = ReflectionCastUpdateMode::FirstFrame;
    glm::vec3 boxSize = glm::vec3(6.0f);
    float blendDistance = 8.0f;
    float intensity = 1.0f;
    int resolution = 128;
    bool baked = false;
    bool boxProjection = false;
};

// Built-in Mirror (RenderType::Mirror). A port of the MirrorV2 package (MirrorRenderer +
// MirrorSurface + the MirrorSurface BakedLit/Unlit shader graphs): the scene is rendered
// through a reflection matrix with an oblique near plane on the mirror, then sampled in
// screen space by the surface, optionally distorted by the normal map. The albedo
// texture's alpha masks a lit albedo layer over the reflection; with no albedo texture
// the surface is a pure mirror. Material Color is the albedo tint, Material Alpha the
// surface alpha, uv tiling the albedo tiling.
enum class MirrorSurfaceMode {
    Lit = 0,    // MirrorSurfaceBakedLit: albedo layer lit by the scene, masked by albedo alpha
    Unlit = 1   // MirrorSurfaceUnlit: albedo rgb * alpha added on top of the reflection
};

struct MirrorSettings {
    // -- MirrorRenderer --
    int recursions = 1;                 // mirrors seen in mirrors, 1..8
    float resolutionScale = 0.5f;       // reflection texture size relative to the view, 0.05..2
    bool filtering = true;              // bilinear sampling of the reflection; off = point
    bool hdr = true;                    // 16-bit float reflection texture; off = 8-bit (clips > 1)
    bool postProcessing = false;        // run the post FX stack on the reflection itself
    bool renderShadows = false;
    // -- Environment effects drawn inside the reflection --
    bool envFog = true;
    bool envParticles = false;
    bool envRain = false;
    bool envVolumetrics = false;
    bool envGlobalIllumination = false;
    uint32_t cullingMask = 0xFFFFFFFFu; // layers drawn in the reflection
    bool useClearColor = false;         // clear to clearColor instead of drawing the sky
    glm::vec3 clearColor = glm::vec3(0.0f);
    float clipPlaneOffset = 0.0f;
    // -- MirrorSurface --
    float maxRenderDistance = 10.0f;    // beyond this the mirror stops rendering (fade colour)
    float fadeDistance = 0.5f;          // fraction of maxRenderDistance it fades over
    float maxBlend = 1.0f;              // reflection strength when close
    glm::vec3 fadeColor = glm::vec3(0.0f);
    bool recursiveDarkening = true;     // deeper recursions blend towards fadeColor
    // -- Surface shader --
    MirrorSurfaceMode surfaceMode = MirrorSurfaceMode::Lit;
    glm::vec3 reflectionTint = glm::vec3(1.0f);
    float specular = 1.0f;              // albedo mask strength: mask = albedo.a * (2 - specular)
    float refraction = 0.0f;            // normal map distortion of the reflection
    float normalToAlbedo = 0.0f;        // normal map distortion of the albedo
    glm::vec4 normalTilingOffset = glm::vec4(1.0f, 1.0f, 0.0f, 0.0f);
    glm::vec2 normalSpeed = glm::vec2(0.0f); // normal map scroll, uv per second
    float blur = 0.0f;                  // 0..2, 9-tap blur radius in % of the view
};

// Instancer: one Empty object that draws (and optionally collides) thousands of copies of
// template objects. A prototype's template is any scene object (normally a disabled tree/rock
// hierarchy); every mesh-bearing descendant is drawn once per instance through the renderer's
// instance groups, so a forest costs a handful of draw calls instead of one object per tree.
enum class InstancerColliderMode {
    None = 0,
    Capsule = 1
};

struct InstancerPrototype {
    int sourceObjectId = -1;          // Template object (root of the hierarchy that is drawn).
    int lodSourceObjectId = -1;       // Optional cheaper template used beyond lodDistance.
    float lodDistance = 80.0f;        // Metres from the camera; <= 0 disables LOD switching.
    float maxDrawDistance = 400.0f;   // Instances farther than this are not drawn; <= 0 = unlimited.
    bool castShadows = true;
    float shadowDistance = 120.0f;    // Instances farther than this skip the shadow pass; <= 0 = unlimited.
    InstancerColliderMode colliderMode = InstancerColliderMode::None;
    float colliderRadius = 0.35f;     // Capsule, in metres before the instance scale.
    float colliderHeight = 4.0f;
    float colliderOffsetY = 0.0f;     // Capsule base offset above the instance origin.
    bool alignToGround = false;       // Scatter / convert tilt the instance to the ground normal.
    float scatterWeight = 1.0f;       // Relative share when scattering several prototypes.
    float scaleMin = 0.85f;           // Scatter scale range (multiplies the template scale).
    float scaleMax = 1.25f;
};

struct InstancerInstance {
    glm::vec3 position = glm::vec3(0.0f);   // Local to the instancer object.
    float yawDegrees = 0.0f;
    float scale = 1.0f;                     // Uniform, multiplies the template's own scale.
    uint16_t prototype = 0;
    uint8_t tint = 255;                     // Reserved per-instance variation byte (255 = none).
    int8_t tiltX = 0;                       // Ground-normal xz components * 127 (alignToGround).
    int8_t tiltZ = 0;
};

struct InstancerComponent {
    bool enabled = true;
    std::vector<InstancerPrototype> prototypes;
    // Copy-on-write: scene undo snapshots copy SceneObjects, so thousands of instances must
    // never be deep-copied per snapshot. Edit only through mutableInstances().
    std::shared_ptr<std::vector<InstancerInstance>> instances;
    // Not saved. Globally unique and bumped by every edit (and every load) so renderer and
    // physics caches can tell "same list" from "different list that reuses the allocation".
    uint64_t revision = 0;

    size_t instanceCount() const { return instances ? instances->size() : 0u; }
    static uint64_t NextRevision() {
        static std::atomic<uint64_t> counter{0};
        return ++counter;
    }
    void touch() { revision = NextRevision(); }
    std::vector<InstancerInstance>& mutableInstances() {
        if (!instances) {
            instances = std::make_shared<std::vector<InstancerInstance>>();
        } else if (instances.use_count() > 1) {
            instances = std::make_shared<std::vector<InstancerInstance>>(*instances);
        }
        touch();
        return *instances;
    }
    void setInstances(std::vector<InstancerInstance> list) {
        instances = std::make_shared<std::vector<InstancerInstance>>(std::move(list));
        touch();
    }
};

// Terrain: one Empty object that owns a heightmap + splat map and draws/collides as chunked ground.
// Local space is centred: X/Z span [-size/2, size/2], local Y = heightOffset + height01 * heightScale.
// Heights and splat live behind shared_ptr (copy-on-write) so undo snapshots stay cheap, and are
// stored in a sidecar `.modterrain` file (see TerrainRuntime.h), never in the scene text.
struct TerrainLayer {
    std::string albedoPath;                 // Empty = procedural default for the slot.
    std::string normalPath;
    float tiling = 4.0f;                    // Metres per texture repeat.
    glm::vec3 tint = glm::vec3(1.0f);
    float normalStrength = 1.0f;
};

struct TerrainPond {
    glm::vec2 center = glm::vec2(0.0f);     // Terrain-local XZ.
    float radius = 8.0f;
    float waterHeight = 0.0f;               // Terrain-local Y of the water surface.
};

struct TerrainClearing {
    glm::vec2 center = glm::vec2(0.0f);     // Terrain-local XZ.
    glm::vec2 size = glm::vec2(12.0f, 12.0f);   // Circle: x = radius. Rectangle: half extents.
    float rotationDegrees = 0.0f;           // Rectangles only.
    bool rectangle = false;
    float blend = 8.0f;                     // Metres of smooth falloff outside the shape.
    bool useHeight = false;                 // false: flatten to the terrain height at the centre.
    float height = 0.0f;                    // Terrain-local Y when useHeight.
    bool keepOut = true;                    // Instancer scatter stays out (open space for the author).
};

struct TerrainRect {
    int minX = 0, minZ = 0, maxX = -1, maxZ = -1;   // Inclusive sample rect; empty when max < min.
    bool empty() const { return maxX < minX || maxZ < minZ; }
    void include(int x0, int z0, int x1, int z1) {
        if (empty()) { minX = x0; minZ = z0; maxX = x1; maxZ = z1; return; }
        minX = std::min(minX, x0); minZ = std::min(minZ, z0);
        maxX = std::max(maxX, x1); maxZ = std::max(maxZ, z1);
    }
};

// Impostor tree for the distant forest (World streamer; drawn by RenderBillboards.cpp). 16 bytes, tile-local.
struct BillboardInstance {
    float x = 0.0f, y = 0.0f, z = 0.0f;     // tile-local metres (y = absolute ground height)
    // bits 0-9 scale*16 (0..63.9), 10-13 type, 14-21 yaw (0..255 -> 360 deg), 22-29 mesh rank (0..254), 30 hasMesh
    uint32_t packed = 0;
    static uint32_t Pack(float scale, int type, float yawDegrees, int rank, bool hasMesh) {
        const uint32_t s = static_cast<uint32_t>(std::min(1023.0f, std::max(0.0f, scale * 16.0f)));
        const uint32_t t = static_cast<uint32_t>(type & 15);
        float yaw = std::fmod(yawDegrees, 360.0f); if (yaw < 0.0f) yaw += 360.0f;
        const uint32_t y = static_cast<uint32_t>(yaw / 360.0f * 255.0f) & 255u;
        return s | (t << 10) | (y << 14) | ((static_cast<uint32_t>(rank) & 255u) << 22) | (hasMesh ? (1u << 30) : 0u);
    }
};

struct TerrainComponent {
    bool enabled = true;
    float size = 256.0f;                    // World X/Z extent in metres (before object scale).
    float heightScale = 30.0f;              // Metres for a normalized height of 1.
    float heightOffset = -10.0f;            // Metres added to every height (local Y of normalized 0).
    int resolution = 513;                   // Height samples per side.
    int splatResolution = 512;              // Splat texels per side.
    bool castShadows = true;
    bool collision = true;                  // Static Jolt heightfield at play start.
    float lodDistance = 70.0f;              // Metres to the first LOD step; doubles per level.
    TerrainLayer layers[4];                 // R grass, G forest floor/dirt, B path, A rock.

    // GPU grass (RenderGrass: generated in the vertex shader around the camera, nothing uploaded per frame).
    bool grassEnabled = true;
    float grassDensityScale = 1.0f;         // >= 0 multiplier (unbounded) on the blade count of every LOD ring.
    float grassBladeHeight = 0.70f;         // Metres, average blade (varies per blade and per patch).
    float grassBladeWidth = 0.045f;         // Metres at the root of a close-up blade.
    float grassHeightVariation = 0.55f;      // 0 uniform .. 1 very uneven.
    float grassBend = 0.35f;                // How far blades arch over (0 straight .. 1 drooping).
    float grassDistance = 45.0f;            // Metres; blades shrink and thin out towards this.
    float grassWindStrength = 1.0f;         // Multiplier on the scene wind.
    float grassDryAmount = 0.22f;           // Share of the field covered by dry / yellow patches.
    glm::vec3 grassBaseColor = glm::vec3(0.05f, 0.13f, 0.025f);   // Display colour at the root.
    glm::vec3 grassTipColor = glm::vec3(0.58f, 0.73f, 0.16f);     // ... at the tip.
    glm::vec3 grassDryColor = glm::vec3(0.64f, 0.56f, 0.27f);     // Dry patches.

    // Pond water surface (RenderGrass.cpp). Ponds themselves are the list below.
    bool waterEnabled = true;
    glm::vec3 waterShallowColor = glm::vec3(0.10f, 0.30f, 0.24f);
    glm::vec3 waterDeepColor = glm::vec3(0.012f, 0.07f, 0.075f);
    float waterClarity = 1.6f;              // Metres of depth that hide 63% of what lies below.
    float waterWaveScale = 1.0f;            // Ripple size multiplier (1 = ~0.5 m ripples).
    float waterWaveStrength = 0.35f;        // Normal perturbation.
    float waterReflection = 1.0f;           // Sky reflection multiplier.
    float waterFoam = 0.6f;                 // Shore foam amount.
    std::vector<TerrainPond> ponds;
    std::vector<TerrainClearing> clearings;
    std::string dataPath;                   // Project-relative `.modterrain` sidecar ("" = assigned on save).

    // Generate panel recipe (remembered so a terrain can be re-rolled).
    int genSeed = 1;
    float genAmplitude = 3.0f;              // Metres of hills.
    float genScale = 90.0f;                 // Metres per base noise feature.
    int genOctaves = 5;
    float genPersistence = 0.5f;
    float genRidged = 0.0f;                 // 0 smooth fBm .. 1 ridged.

    // Copy-on-write payloads. Edit only through the Terrain runtime helpers / begin*Edit().
    std::shared_ptr<std::vector<float>> heights;     // resolution^2, normalized 0..1, index z*res+x
    std::shared_ptr<std::vector<uint8_t>> splat;     // splatResolution^2 * 4 (RGBA8), row = Z
    // Optional painted grass density (splatResolution^2, 255 = full). Null = full everywhere.
    // Shares splatRevision: any change to it also bumps the splat revision.
    std::shared_ptr<std::vector<uint8_t>> grassDensity;
    // Distant-forest impostors (not serialised, owned by the world streamer). Copy-on-write like the other buffers.
    std::shared_ptr<const std::vector<BillboardInstance>> billboards;
    uint64_t billboardRevision = 0;
    // Not saved: globally unique ids bumped on every change/load, so renderer, physics and the
    // sidecar writer can tell "same data" from "different data that reuses the allocation".
    uint64_t heightRevision = 0;
    uint64_t splatRevision = 0;
    // Dirty rectangles accumulated since `*DirtyBase` so the renderer can rebuild only the touched
    // chunks. Only valid for a consumer whose last seen revision lies in [base, current].
    TerrainRect heightDirty;
    TerrainRect splatDirty;
    uint64_t heightDirtyBase = 0;
    uint64_t splatDirtyBase = 0;
    // The revisions last written to / read from the sidecar. Mutable: the scene writer is const.
    mutable uint64_t savedHeightRevision = 0;
    mutable uint64_t savedSplatRevision = 0;

    static uint64_t NextRevision() {
        static std::atomic<uint64_t> counter{0};
        return ++counter;
    }
    bool hasData() const { return heights && splat && resolution >= 2; }
    bool dataDirty() const {
        return hasData() && (heightRevision != savedHeightRevision || splatRevision != savedSplatRevision);
    }
    // Start a height edit: unshares the buffer, returns it for writing. Follow with
    // markHeightsChanged(rect) once the touched sample rectangle is known.
    std::vector<float>& mutableHeights() {
        if (!heights) heights = std::make_shared<std::vector<float>>();
        else if (heights.use_count() > 1) heights = std::make_shared<std::vector<float>>(*heights);
        return *heights;
    }
    std::vector<uint8_t>& mutableSplat() {
        if (!splat) splat = std::make_shared<std::vector<uint8_t>>();
        else if (splat.use_count() > 1) splat = std::make_shared<std::vector<uint8_t>>(*splat);
        return *splat;
    }
    void markHeightsChanged(const TerrainRect& rect, bool newStroke) {
        const uint64_t previous = heightRevision;
        heightRevision = NextRevision();
        if (newStroke || heightDirty.empty() || heightDirtyBase > previous) {
            heightDirty = rect;
            heightDirtyBase = previous;
        } else {
            if (!rect.empty()) heightDirty.include(rect.minX, rect.minZ, rect.maxX, rect.maxZ);
        }
    }
    void markSplatChanged(const TerrainRect& rect, bool newStroke) {
        const uint64_t previous = splatRevision;
        splatRevision = NextRevision();
        if (newStroke || splatDirty.empty() || splatDirtyBase > previous) {
            splatDirty = rect;
            splatDirtyBase = previous;
        } else {
            if (!rect.empty()) splatDirty.include(rect.minX, rect.minZ, rect.maxX, rect.maxZ);
        }
    }
    // Whole-buffer replacement (generate, load, resize): consumers do a full rebuild.
    void markAllChanged() {
        heightRevision = NextRevision();
        splatRevision = NextRevision();
        heightDirty = TerrainRect{};
        splatDirty = TerrainRect{};
        heightDirtyBase = heightRevision;
        splatDirtyBase = splatRevision;
    }
};


// World: an opt-in streamed open world (src/World/WorldStreamer). The object only stores settings; the
// streamer builds temporary Terrain tiles around the viewer from a `.moduworld` definition. Nothing it
// creates is ever written to the scene.
struct WorldComponent {
    bool enabled = true;
    std::string definitionPath;             // Project-relative `.moduworld` (see World::Definition).
    float viewDistance = 12000.0f;          // Metres of terrain drawn around the viewer (coarse tiles far out).
    float collisionDistance = 700.0f;       // Metres within which fine tiles get a physics heightfield.
    float splitFactor = 1.7f;               // A tile splits into 4 finer tiles within splitFactor * its size.
    int maxCollisionTiles = 48;
    int tileCacheSize = 96;                 // Built-but-hidden tiles kept to avoid reloading on direction changes.
    int tilesPerFrame = 2;                  // Finished tiles integrated per frame (GPU / physics budget).
    int workerThreads = 2;
    int fineResolution = 129;               // Height samples per tile side (all levels).
    bool streamInEditor = true;             // Also stream around the editor camera outside play mode.
    bool showTileBounds = false;            // Debug: tint tiles by level.
    // Mall reservation override: replaces the definition's "mall" reservation without editing the file.
    bool overrideMall = false;
    glm::vec2 mallCenter = glm::vec2(12.0f, -14.0f);
    glm::vec2 mallHalfSize = glm::vec2(400.0f, 400.0f);
    float mallRotationDegrees = 0.0f;
    // Vegetation: name of a scene object with an Instancer component whose prototypes (and their template
    // objects) form the library. Trees / bushes / rocks are placed on fine tiles from the geography.
    std::string vegetationLibrary = "World Vegetation Library";
    float vegetationDensity = 1.0f;         // multiplier on trees per hectare (quality tier)
    float forestMaxTreesPerHectare = 1100.0f;   // dense-forest ceiling of the forest mask (sparse ~150, medium ~350, dense ~650-900)
    int treeBillboardLevels = 3;            // tile levels 0..N get impostor trees (0 = only mesh-tree tiles)
    // Grass on fine tiles (GPU grass of the Terrain renderer). Colours are tuned to melt into the ground layer at distance.
    float grassDistance = 75.0f;
    float grassDensityScale = 1.0f;
    glm::vec3 grassBaseColor = glm::vec3(0.07f, 0.14f, 0.04f);
    glm::vec3 grassTipColor = glm::vec3(0.30f, 0.44f, 0.12f);
    glm::vec3 grassDryColor = glm::vec3(0.45f, 0.40f, 0.22f);
    // Streetlights at night: pooled real lights (the nearest lamps) + emissive lamp heads. Strength 0 = always off.
    float streetlightStrength = 1.0f;
    float streetlightIntensity = 5.0f;
    float streetlightRange = 28.0f;
    float treeMeshDistance = 45.0f;         // all mesh trees inside this distance; beyond it they thin out (see treeMeshFadeDistance)
    float treeMeshFadeDistance = 150.0f;    // no mesh trees beyond this distance (impostors only)
    // Infinite ocean (RenderOcean.cpp): surface at the definition's sea level, Gerstner waves, depth shading.
    bool oceanEnabled = true;
    float oceanWaveAmplitude = 1.0f;        // multiplier on every wave height
    float oceanWaveLength = 1.0f;           // multiplier on every wavelength
    float oceanWaveSpeed = 1.0f;
    float oceanWindDegrees = 25.0f;         // direction the swell travels toward, degrees from +X toward +Z
    float oceanChoppiness = 0.8f;
    float oceanClarity = 14.0f;             // metres of depth that hide 63% of the sea floor
    float oceanFoam = 0.7f;
    float oceanReflection = 1.0f;
    int oceanQuality = 2;                   // 0 low (Quest), 1 medium, 2 high
    glm::vec3 oceanShallowColor = glm::vec3(0.10f, 0.45f, 0.50f);
    glm::vec3 oceanDeepColor = glm::vec3(0.035f, 0.20f, 0.36f);
    // Terrain material layers shared by every tile (R grass, G forest floor, B sand, A rock).
    TerrainLayer layers[4];
};

enum class SceneCameraType {
    Scene = 0,
    Player = 1
};

enum class SceneCameraProjection {
    Perspective = 0,
    Orthographic = 1
};

enum class SceneCameraFovAxis {
    Vertical = 0,
    Horizontal = 1
};

enum class SceneCameraBackground {
    Skybox = 0,
    SolidColor = 1
};

enum class PostFXToneMapper {
    None = 0,
    Reinhard = 1,
    ACES = 2
};

enum class PostFXDitherPalette {
    FullColor = 0,
    PS1Warm = 1,
    PS1Cool = 2,
    Mono = 3,
    Sepia = 4
};

enum class PostFXDitherPattern {
    Classic4x4 = 0,
    Bayer8x8 = 1,
    Bayer16x16 = 2,
    Checker = 3,
    HybridPS1 = 4
};

enum class PostFXVhsSignalMode {
    Composite = 0,
    SVideo = 1,
    RF = 2,
    VhsSP = 3,
    VhsLP = 4,
    VhsEP = 5
};

enum class PostFX2DScopeMode {
    AtOrBelow = 0,
    Band = 1
};

struct CameraComponent {
    SceneCameraType type = SceneCameraType::Player;
    float fov = FOV;
    float nearClip = NEAR_PLANE;
    float farClip = FAR_PLANE;
    bool applyPostFX = true;
    bool use2D = false;
    float pixelsPerUnit = 100.0f;
    SceneCameraProjection projection = SceneCameraProjection::Perspective;
    SceneCameraFovAxis fovAxis = SceneCameraFovAxis::Vertical;
    float orthoSize = 5.0f;
    bool renderShadows = true;
    SceneCameraBackground background = SceneCameraBackground::Skybox;
    glm::vec3 backgroundColor = glm::vec3(0.10f, 0.10f, 0.12f);
    uint32_t cullingMask = 0xFFFFFFFFu;
    TexelSplatSettings texelSplat; // 2.5D Camera
};

inline float ResolveCameraVerticalFovDeg(const CameraComponent& cam, float aspectWidthOverHeight) {
    float fovDeg = glm::clamp(cam.fov, 1.0f, 179.0f);
    if (cam.fovAxis != SceneCameraFovAxis::Horizontal) return fovDeg;
    const float aspect = glm::max(aspectWidthOverHeight, 0.0001f);
    const float halfH = glm::radians(fovDeg) * 0.5f;
    return glm::clamp(glm::degrees(2.0f * std::atan(std::tan(halfH) / aspect)), 1.0f, 179.0f);
}

struct PostFXSettings {
    bool enabled = true;
    bool isGlobal = true;
    float priority = 0.0f;
    float blendWeight = 1.0f;
    float blendRadius = 4.0f;
    bool hdrEnabled = true;
    PostFXToneMapper toneMapper = PostFXToneMapper::ACES;
    float whitePoint = 4.0f;
    float gamma = 2.2f;
    bool bloomEnabled = true;
    float bloomThreshold = 1.1f;
    float bloomSoftKnee = 0.25f;
    float bloomIntensity = 0.8f;
    float bloomRadius = 1.5f;
    bool colorAdjustEnabled = false;
    float exposure = 0.0f;      // in EV stops
    float contrast = 1.0f;
    bool eyeAdaptationEnabled = false;
    float eyeAdaptationMinEv = -3.0f;
    float eyeAdaptationMaxEv = 3.0f;
    float eyeAdaptationSpeedUp = 3.0f;
    float eyeAdaptationSpeedDown = 0.6f;
    float eyeAdaptationKeyValue = 0.18f;
    bool purkinjeEnabled = false;
    float purkinjeStrength = 0.7f;
    float purkinjeThreshold = 0.06f;
    float purkinjeRange = 0.25f;
    glm::vec3 purkinjeTint = glm::vec3(0.60f, 0.76f, 1.0f);
    float saturation = 1.0f;
    glm::vec3 colorFilter = glm::vec3(1.0f);
    bool motionBlurEnabled = false;
    float motionBlurStrength = 0.15f; // Shutter duration relative to 1/60 second
    float motionBlurThreshold = 0.04f; // Minimum motion in pixels / 10
    float motionBlurClamp = 0.35f; // Maximum trail as a fraction of image height / 0.1
    bool vignetteEnabled = false;
    float vignetteIntensity = 0.35f;
    float vignetteSmoothness = 0.25f;
    bool lensFlareEnabled = false;
    float lensFlareIntensity = 0.6f;
    float lensFlareThreshold = 0.75f;
    int lensFlareGhosts = 4;
    float lensFlareGhostSpacing = 0.3f;
    float lensFlareHaloRadius = 0.4f;
    float lensFlareStreak = 0.5f;
    glm::vec3 lensFlareTint = glm::vec3(1.0f, 0.92f, 0.78f);
    bool lensFlareGhostsEnabled = true;
    bool lensFlareHaloEnabled = true;
    bool lensFlareStreakEnabled = true;
    bool lensFlareGlowEnabled = true;
    float lensFlareGlowSize = 0.18f;
    float lensFlareGlowIntensity = 0.7f;
    bool chromaticAberrationEnabled = false;
    float chromaticAmount = 0.0025f;
    bool sharpenEnabled = false;
    float sharpenStrength = 0.15f;
    bool ambientOcclusionEnabled = false;
    float aoRadius = 0.0035f; // World-space radius in meters / 100 (legacy serialization scale)
    float aoStrength = 0.6f;
    bool ditherEnabled = false;
    float ditherIntensity = 0.65f;
    int ditherColorBits = 5;
    float ditherDarkAdjustment = 0.35f;
    float ditherPixelation = 0.0f;
    float ditherSize = 1.0f;
    float ditherContrast = 0.35f;
    float ditherOffset = 0.0f;
    PostFXDitherPalette ditherPalette = PostFXDitherPalette::FullColor;
    PostFXDitherPattern ditherPattern = PostFXDitherPattern::HybridPS1;
    bool staticEnabled = false;
    float staticIntensity = 0.15f;
    float staticGrainScale = 2.0f;
    float staticDarkAreaInfluence = 0.5f;
    float staticSpeed = 1.0f;
    bool staticMonochrome = false;
    float staticSparkle = 0.1f;
    bool staticDistortionEnabled = false;
    float staticDistortionHorizontalJitterAmount = 0.003f;
    float staticDistortionLineDensity = 128.0f;
    float staticDistortionGlitchFrequency = 1.5f;
    float staticDistortionStrength = 0.2f;
    bool lensDistortionEnabled = false;
    float lensDistortionAmount = 0.08f;
    float lensDistortionEdgeFalloff = 0.75f;
    glm::vec2 lensDistortionCenterOffset = glm::vec2(0.0f);
    bool lensDistortionEdgeVignetteEnabled = false;
    float lensDistortionEdgeVignetteIntensity = 1.0f;
    float lensDistortionEdgeVignetteRadius = 0.9f;
    float lensDistortionEdgeVignetteSoftness = 0.25f;
    glm::vec3 lensDistortionEdgeVignetteColor = glm::vec3(0.0f);
    bool pixelationEnabled = false;
    float pixelationSize = 4.0f;
    bool posterizeEnabled = false;
    int posterizeLevels = 8;
    bool scanlinesEnabled = false;
    float scanlinesIntensity = 0.25f;
    float scanlinesDensity = 1.0f;
    float scanlinesSpeed = 0.0f;
    bool vhsOverlayEnabled = false;
    float vhsOverlayOpacity = 0.6f;
    float vhsOverlayScanlineStrength = 0.55f;
    float vhsOverlayTapeNoise = 0.45f;
    float vhsOverlayChromaBleed = 0.15f;
    float vhsOverlayBottomNoiseBandHeight = 0.18f;
    float vhsOverlayBottomNoiseBandIntensity = 0.85f;
    float vhsOverlayDistortionStrength = 0.35f;
    float vhsOverlayAnimationSpeed = 1.0f;
    float vhsOverlayColorBleed = 0.4f;
    float vhsOverlayBanding = 0.25f;
    PostFXVhsSignalMode vhsOverlaySignalMode = PostFXVhsSignalMode::VhsSP;
    float vhsOverlayDropouts = 0.35f;
    bool wavyEnabled = false;
    float wavyAmplitude = 0.006f;
    float wavyFrequency = 16.0f;
    float wavySpeed = 1.0f;
    bool wavyVertical = false;
    float distortionPolarization = 1.0f;
    bool scope2DEnabled = false;
    PostFX2DScopeMode scope2DMode = PostFX2DScopeMode::AtOrBelow;
    int scope2DMinOrder = -4096;
    int scope2DMaxOrder = 0;
};

inline bool PostFX2DScopeContains(const PostFXSettings& fx, int sortOrder) {
    if (fx.scope2DMode == PostFX2DScopeMode::Band && sortOrder < fx.scope2DMinOrder) {
        return false;
    }
    return sortOrder <= fx.scope2DMaxOrder;
}

enum class ConsoleMessageType {
    Info,
    Warning,
    Error,
    Success
};

struct ScriptSetting {
    std::string key;
    std::string value;
};

enum class ScriptLanguage {
    Cpp = 0,
    CSharp = 1,
    C = 2
};

struct ScriptComponent {
    bool enabled = true;
    ScriptLanguage language = ScriptLanguage::Cpp;
    std::string path;
    std::string managedType;
    int inspectorId = 0;
    std::vector<ScriptSetting> settings;
    std::string lastBinaryPath;
    bool lastBinaryVerified = false;
    std::vector<void*> activeIEnums; // function pointers registered via IEnum_Start
};

struct RigidbodyComponent {
    bool enabled = true;
    float mass = 1.0f;
    bool useCustomCenterOfMass = false;
    glm::vec3 centerOfMass = glm::vec3(0.0f);
    bool useGravity = true;
    bool isKinematic = false;
    float linearDamping = 0.05f;
    float angularDamping = 0.05f;
    int interpolationMode = 1;
    float maxExtrapolationTime = 0.05f;
    bool lockRotationX = false;
    bool lockRotationY = false;
    bool lockRotationZ = false;
};

enum class ColliderType {
    Box = 0,
    Mesh = 1,
    ConvexMesh = 2,
    Capsule = 3,
    Sphere = 4
};

struct ColliderComponent {
    bool enabled = true;
    ColliderType type = ColliderType::Box;
    glm::vec3 boxSize = glm::vec3(1.0f);
    glm::vec3 offset = glm::vec3(0.0f);
    bool convex = true; // For mesh colliders: true = convex hull, false = triangle mesh (static only)
    bool isTrigger = false;
    float staticFriction = 0.9f;
    float dynamicFriction = 0.8f;
    float restitution = 0.0f;
    // Mesh colliders on a model with several materials: collide only with the triangles of this
    // material slot (a tree's bark, not its leaves). -1 = the whole mesh.
    int materialSlot = -1;
};

struct PlayerControllerComponent {
    bool enabled = true;
    float moveSpeed = 6.0f;
    float runSpeed = 9.0f;
    float lookSensitivity = 0.12f;
    float groundAcceleration = 24.0f;
    float airAcceleration = 8.0f;
    float braking = 16.0f;
    float minSurfaceControl = 0.2f;
    float slideGravity = 40.0f;
    float platformCarry = 1.0f;
    float height = 1.8f;
    float radius = 0.4f;
    float jumpStrength = 6.5f;
    float verticalVelocity = 0.0f;
    float pitch = 0.0f;
    float yaw = 0.0f;
};

struct PlayerViewMotionSettings {
    bool enabled = false;

    float bobFrequency = 0.95f;
    float bobVertical = 0.035f;
    float bobHorizontal = 0.025f;
    float bobRoll = 0.55f;
    float runMultiplier = 1.6f;
    float gaitBlend = 4.0f;
    float runLean = 1.2f;

    float lookSway = 0.9f;
    float lookSwayStiffness = 26.0f;
    float lookSwayDamping = 9.0f;
    float lookSwayMax = 3.5f;

    float strafeRoll = 1.6f;
    float turnRoll = 0.9f;
    float rollSmoothing = 7.0f;

    float idleAmount = 0.5f;
    float idleFrequency = 0.25f;
    float idleBlend = 2.2f;

    float jumpCrouchDip = 0.05f;

    float landingDip = 0.06f;
    float landingStiffness = 55.0f;
    float landingDamping = 9.0f;

    bool attachedSwayEnabled = true;
    float attachedSway = 1.3f;
    float attachedStiffness = 18.0f;
    float attachedDamping = 7.0f;
    float attachedMax = 4.0f;

    // A direct child that carries a light (a flashlight model with its spot light inside)
    // is animated as though a hand holds it. Each value scales one part of that motion.
    bool heldItemEnabled = true;
    float heldItemBob = 1.0f;
    float heldItemIdle = 1.0f;
    float heldItemJump = 1.0f;
    float heldItemRunPose = 1.0f;
};

struct PlayerMovementAudioSettings {
    bool enabled = false;
    std::vector<std::string> footstepClips;
    std::string jumpClip;
    std::string landClip;
    float volume = 0.8f;
    float runVolumeScale = 1.25f;
    float landVolumeScale = 1.0f;
    float pitchVariance = 0.08f;
};

struct PlayerControlFeelSettings {
    float lookSmoothing = 0.0f;

    bool chargedJump = false;
    float jumpChargeTime = 0.35f;
    float jumpChargeMinScale = 0.62f;
};

struct UIElementComponent {
    UIElementType type = UIElementType::None;
    UIAnchor anchor = UIAnchor::Center;
    glm::vec2 position = glm::vec2(0.0f); // offset in pixels from anchor
    glm::vec2 size = glm::vec2(160.0f, 40.0f);
    bool maskChildren = true; // Canvas-only: clip descendants to this canvas rect.
    float rotation = 0.0f;
    float sliderValue = 0.5f;
    float sliderMin = 0.0f;
    float sliderMax = 1.0f;
    std::string label = "UI Element";
    bool buttonPressed = false;
    glm::vec4 color = glm::vec4(1.0f);
    bool interactable = true;
    UISliderStyle sliderStyle = UISliderStyle::ImGui;
    UIButtonStyle buttonStyle = UIButtonStyle::ImGui;
    std::string stylePreset = "Default";
    float textScale = 1.0f;
    std::string textFont;
    bool textAutoWrap = true;
    UITextHAlign textHAlign = UITextHAlign::Left;
    UITextVAlign textVAlign = UITextVAlign::Top;
    int textEffectFlags = 0;
    float textEffectSpeed = 1.0f;
    float textEffectIntensity = 1.0f;
    bool renderIn3D = false;
    glm::ivec2 renderTargetSize = glm::ivec2(512, 512);
    MaterialProperties::TextureFilter renderTargetFilter = MaterialProperties::TextureFilter::Bilinear;
    bool pseudo3DEnabled = false;
    bool pseudo3DUseOffscreenSurface = true;
    glm::vec2 pseudo3DPanelSize = glm::vec2(0.0f); // <= 0 uses ui.size
    glm::vec2 pseudo3DTopLeftOffset = glm::vec2(0.0f);
    glm::vec2 pseudo3DTopRightOffset = glm::vec2(0.0f);
    glm::vec2 pseudo3DBottomRightOffset = glm::vec2(0.0f);
    glm::vec2 pseudo3DBottomLeftOffset = glm::vec2(0.0f);
    glm::vec2 pseudo3DPivot = glm::vec2(0.5f, 0.5f);
    float pseudo3DPerspectiveIntensity = 0.0f;
    float pseudo3DSkewAmount = 0.0f;
    float pseudo3DCurvatureAmount = 0.0f;
    int pseudo3DAnchorTargetId = -1;
    bool pseudo3DDistanceScalingEnabled = false;
    bool pseudo3DAdjustPerspectiveWithDistance = false;
    float pseudo3DMinDistance = 1.0f;
    float pseudo3DMaxDistance = 20.0f;
    float pseudo3DInteractionDistance = 0.0f; // 0 disables distance gating
    int pseudo3DDepthSort = 0;
    bool pseudo3DAllowInteraction = true;
    bool spriteSheetEnabled = false;
    int spriteSheetColumns = 1;
    int spriteSheetRows = 1;
    int spriteSheetFrame = 0;
    float spriteSheetFps = 12.0f;
    bool spriteSheetLoop = true;
    bool spriteCustomFramesEnabled = false;
    int spriteSourceWidth = 0;
    int spriteSourceHeight = 0;
    std::vector<glm::ivec4> spriteCustomFrames;
    std::vector<std::string> spriteCustomFrameNames;
    std::vector<glm::vec2> spriteCustomFrameScales;
    std::string spriteSheetAssetPath;
    bool nineSliceEnabled = false;
    glm::vec4 nineSliceBorder = glm::vec4(12.0f, 12.0f, 12.0f, 12.0f); // left, right, top, bottom in source pixels
    bool nineSliceTileEdges = true;
    bool nineSliceTileCenter = false;
    bool receiveLighting2D = true;
    bool unlitLighting2D = false;
    float emissiveLighting2D = 0.0f;
    // Per-component color overrides (alpha == 0 means "use derived default")
    glm::vec4 fillColor = glm::vec4(0.0f);        // slider fill / image tint override
    glm::vec4 backgroundColor = glm::vec4(0.0f);  // slider/button background override
    glm::vec4 borderColor = glm::vec4(0.0f);      // slider/button border override
    glm::vec4 textColor = glm::vec4(0.0f);        // label/text color override
    float fontSize = 0.0f;                         // explicit font size in px (0 = inherit textScale)
    int sortingOrder = 0;                          // draw order within layer
    float backdropBlur = 0.0f;
    float backdropRounding = 0.0f;
    bool uiHovered = false;
    bool uiActive = false;
    float textRevealChars = -1.0f;
    float textRevealPopScale = 1.0f;
    float textRevealSoftness = 1.0f;

    // Opt-in additions: defaults leave legacy scenes and transforms unchanged.
    bool clipChildren = false;
    UILayoutMode layout = UILayoutMode::None;
    glm::vec2 spacing = glm::vec2(8.0f);
    glm::vec4 padding = glm::vec4(0.0f); // left, top, right, bottom
    glm::vec4 margin = glm::vec4(0.0f);
    glm::vec2 minimumSize = glm::vec2(0.0f);
    glm::vec2 preferredSize = glm::vec2(-1.0f);
    glm::vec2 maximumSize = glm::vec2(65536.0f);
    float flexibleSize = 0.0f;
    int gridColumns = 2;
    bool fitWidth = false;
    bool fitHeight = false;
    float aspectRatio = 0.0f; // >0 derives height from width
    bool responsive = false;
    glm::vec2 anchorMin = glm::vec2(0.0f);
    glm::vec2 anchorMax = glm::vec2(1.0f);
    glm::vec2 pivot = glm::vec2(0.5f);
    float rounding = 4.0f;
    float borderWidth = 1.0f;
    bool checked = false;
    std::string inputText;
    std::string placeholder;
    std::string tooltip;
    bool multiline = false;
    bool password = false;
    float rangeUpper = 0.75f;
    bool indeterminate = false;
    bool vertical = false;
    std::vector<std::string> items;
    std::vector<int> itemParents; // TreeView: parent index, -1 = root
    std::vector<int> expandedItems;
    int selectedIndex = -1;
    bool virtualize = true;
    bool sortable = false;
    float rowHeight = 24.0f;
    glm::vec2 scrollOffset = glm::vec2(0.0f);
    glm::vec2 contentSize = glm::vec2(0.0f);
    int linkedObjectId = -1; // Scrollbar -> ScrollView, Search -> collection
    bool open = true;
    bool dimBackground = true;
    glm::vec4 numericValue = glm::vec4(0.0f);
    float numericStep = 0.1f;
    std::string filterText; // runtime search filter
    uint64_t valueChangeRevision = 0;
    uint64_t inputSubmitRevision = 0;
    bool inputSubmitted = false; // frame pulse, never serialized
    bool valueChanged = false; // frame pulse, never serialized
    bool uiFocused = false;
    bool requestFocus = false;
    std::vector<int> visibleItemIndices; // retained scratch storage, never serialized
    std::vector<int> itemFirstChild;
    std::vector<int> itemNextSibling;
};

inline bool ClipsUIChildren(const UIElementComponent& ui) {
    return (ui.type == UIElementType::Canvas && ui.maskChildren) ||
           ui.clipChildren || ui.type == UIElementType::ScrollView;
}

struct Rigidbody2DComponent {
    bool enabled = true;
    bool useGravity = false;
    bool lockRotation = false;
    float gravityScale = 1.0f;
    float linearDamping = 0.0f;
    glm::vec2 velocity = glm::vec2(0.0f);
};

enum class Collider2DType {
    Box = 0,
    Polygon = 1,
    Edge = 2,
    Circle = 3,
    Line = 4
};

struct Collider2DComponent {
    bool enabled = true;
    bool isTrigger = false;
    Collider2DType type = Collider2DType::Box;
    glm::vec2 boxSize = glm::vec2(1.0f);
    glm::vec2 offset = glm::vec2(0.0f);
    std::vector<glm::vec2> points;
    bool closed = false;
    float edgeThickness = 0.05f;
    float radius = 0.5f;
    float outlineAlphaThreshold = 0.5f;
    float outlineTolerance = 1.5f;
    int outlineMaxVertices = 32;
    bool outlineClosed = true;
    std::string outlineSourcePath;
};

struct ParallaxLayer2DComponent {
    bool enabled = true;
    int order = 0;
    float factor = 1.0f; // 1 = world locked, 0 = camera locked
    bool repeatX = false;
    bool repeatY = false;
    bool disableCulling = false;
    glm::vec2 repeatSpacing = glm::vec2(0.0f);
};

struct CameraFollow2DComponent {
    bool enabled = true;
    int targetId = -1;
    glm::vec2 offset = glm::vec2(0.0f);
    float smoothTime = 0.0f; // seconds; 0 snaps to target
};

struct AudioSourceComponent {
    bool enabled = true;
    std::string clipPath;
    float volume = 1.0f;
    float pitch = 1.0f; // playback-rate multiplier, clamped to [0.05, 4] when applied
    bool loop = true;
    bool playOnStart = true;
    bool spatial = true;
    float spatialBlend = 1.0f; // 0 = fully 2D/centered, 1 = fully placed in world
    float minDistance = 1.0f;
    float maxDistance = 25.0f;
    AudioRolloffMode rolloffMode = AudioRolloffMode::Logarithmic;
    float rolloff = 1.0f;
    float customMidDistance = 0.5f;
    float customMidGain = 0.6f;
    float customEndGain = 0.0f;
    // Environmental Reverb Zones (non-legacy). Send level into the shared reverb bus of the
    // zone(s) the source is in; 0 = dry only. Legacy Reverb Zones ignore both fields.
    float reverbZoneMix = 1.0f;     // 0..1.1
    bool bypassReverbZones = false; // never feed environmental reverb (music, UI, VO, ...)
};

struct AudioFXComponent {
    bool enabled = true;
    bool global = false;
    AudioFXChain chain;
};

struct VideoPlayerComponent {
    bool enabled = true;
    std::string videoPath;
    bool playOnAwake = true;
    bool loop = true;
    bool flipX = false;
    bool flipY = false;
    float playbackSpeed = 1.0f;
    bool playAudioFromVideo = true;
    bool routeAudioToSource = false;
    int outputAudioSourceObjectId = -1;
    float videoAudioVolume = 1.0f;
    bool videoAudioMuted = false;
    bool syncAudioToVideo = true;
    float audioSyncTolerance = 0.05f;
};

struct ParticleSystem2DComponent {
    struct MinMaxFloat {
        float min = 1.0f;
        float max = 1.0f;
        bool random = false;

        bool operator==(const MinMaxFloat& other) const {
            return min == other.min && max == other.max && random == other.random;
        }

        bool operator!=(const MinMaxFloat& other) const {
            return !(*this == other);
        }
    };

    struct Particle {
        bool alive = false;
        float age = 0.0f;
        float lifetime = 1.0f;
        glm::vec3 position = glm::vec3(0.0f);
        glm::vec3 velocity = glm::vec3(0.0f);
        float size = 1.0f;
        float rotation = 0.0f;
        float angularVelocity = 0.0f;
        glm::vec4 startColor = glm::vec4(1.0f);
        uint32_t seed = 1u;
        int sheetFrameOffset = 0; // texture sheet start frame, rolled at emission
    };

    // Values of the int-backed settings below. Kept as ints so the scene format and the
    // Inspector combos stay plain; these name them for code.
    enum Shape { ShapePoint = 0, ShapeCircle = 1, ShapeBox = 2, ShapeCone = 3,
                 ShapeHemisphere = 4, ShapeEdge = 5 };
    enum SimulationSpace { SpaceLocal = 0, SpaceWorld = 1 };
    enum RenderAlignment { AlignBillboard = 0, AlignStretched = 1, AlignHorizontal = 2,
                           AlignVertical = 3, AlignLocal = 4 };
    enum BlendMode { BlendAlpha = 0, BlendAdditive = 1, BlendPremultiplied = 2, BlendMultiply = 3 };
    enum SheetMode { SheetGrid = 0, SheetSpriteClips = 1 };
    enum SheetTiming { SheetOverLifetime = 0, SheetFps = 1 };

    bool enabled = true;
    bool looping = true;
    bool prewarm = false;
    bool playOnAwake = true;
    bool playing = true;
    bool paused = false;
    bool autoRandomSeed = true;
    uint32_t randomSeed = 1u;
    float startDelay = 0.0f;
    MinMaxFloat startLifetime{5.0f, 5.0f, false};
    MinMaxFloat startSpeed{2.0f, 5.0f, true};
    MinMaxFloat startSize{0.18f, 0.35f, true};
    MinMaxFloat startRotation{0.0f, 360.0f, true};
    glm::vec4 startColor = glm::vec4(1.0f);
    float gravityModifier = 0.0f;
    float simulationSpeed = 1.0f;
    int maxParticles = 1000;
    float emissionRate = 20.0f;
    int burstCount = 0;
    float burstTime = 0.0f;
    bool burstLoop = false;
    int shape = 0;
    float shapeRadius = 0.5f;
    glm::vec3 shapeBox = glm::vec3(1.0f, 1.0f, 0.0f);
    bool emitIn3D = false;
    bool velocityOverLifetimeEnabled = false;
    glm::vec3 velocityOverLifetime = glm::vec3(0.0f);
    bool colorOverLifetimeEnabled = true;
    glm::vec4 colorOverLifetime = glm::vec4(1.0f, 1.0f, 1.0f, 0.0f);
    bool sizeOverLifetimeEnabled = true;
    float sizeOverLifetime = 0.0f;
    bool rotationOverLifetimeEnabled = false;
    float rotationOverLifetime = 0.0f;
    bool noiseEnabled = false;
    float noiseStrength = 0.0f;
    float noiseFrequency = 1.0f;
    std::string texturePath;
    std::string materialPath;
    bool receiveLighting2D = true;
    bool unlitLighting2D = false;
    float emissiveLighting2D = 0.0f;
    // World: particles keep the position they were born at when the emitter moves
    // (trails, smoke). Local: they ride along with the emitter.
    int simulationSpace = SpaceLocal;
    float shapeAngle = 25.0f;          // cone half-angle, degrees
    // How each particle's quad faces the camera in 3D views.
    int renderAlignment = AlignBillboard;
    float stretchLengthScale = 2.0f;   // stretched: length in multiples of size...
    float stretchSpeedScale = 0.1f;    // ...plus this much per unit of speed
    int blendMode = BlendAlpha;
    // Texture sheet animation: a grid of equal tiles, or the clips of the texture's
    // .spritesheet sidecar (the same clips a UI Image picks up from that texture).
    bool textureSheetEnabled = false;
    int textureSheetMode = SheetGrid;
    int textureSheetTilesX = 1;
    int textureSheetTilesY = 1;
    int textureSheetTiming = SheetOverLifetime;
    float textureSheetCycles = 1.0f;   // over lifetime: passes through the frames per life
    float textureSheetFps = 12.0f;
    bool textureSheetLoop = true;      // fps: wrap, or hold the last frame
    int textureSheetStartFrame = 0;
    int textureSheetFrameCount = 0;    // 0 = every frame from the start frame on
    bool textureSheetRandomStart = false;
    float runtimeAccumulator = 0.0f;
    float runtimeTime = 0.0f;
    double runtimeLastUpdateTime = 0.0;
    bool runtimeInitialized = false;
    std::vector<Particle> particles;
    // Resolved by Engine::updateParticleSystems so renderers never touch the disk. Not saved.
    std::string runtimeMaterialKey;           // materialPath these were read from
    std::string runtimeMaterialTexture;       // the material's albedo
    glm::vec4 runtimeMaterialTint = glm::vec4(1.0f);
    glm::vec3 runtimeMaterialEmission = glm::vec3(0.0f);
    int runtimeMaterialFilter = -1;           // -1: the object's own filter
    long long runtimeMaterialStamp = 0;
    std::string runtimeSheetKey;              // texture whose .spritesheet supplied the clips
    std::vector<glm::ivec4> runtimeSheetRects;
    long long runtimeSheetStamp = 0;
    double runtimeAssetCheckTime = -1.0;
    // Script requests (Particles.Emit / Particles.Play), consumed by the next simulation step.
    int runtimePendingEmit = 0;
    // Bumped on every scripted Play/Emit and mixed into the auto random seed, so replaying a
    // burst does not replay the exact same particles.
    uint32_t runtimeEmitSalt = 0;
};

struct ReverbZoneComponent {
    bool enabled = true;
    ReverbPreset preset = ReverbPreset::Room;
    ReverbZoneShape shape = ReverbZoneShape::Box;
    glm::vec3 boxSize = glm::vec3(6.0f);
    float radius = 6.0f;
    float blendDistance = 1.0f;
    float minDistance = 1.0f;
    float maxDistance = 15.0f;
    float room = -1000.0f;          // dB
    float roomHF = -100.0f;         // dB
    float roomLF = 0.0f;            // dB
    float decayTime = 1.49f;        // s
    float decayHFRatio = 0.83f;     // 0.1..2
    float reflections = -2602.0f;   // dB
    float reflectionsDelay = 0.007f; // s
    float reverb = 200.0f;          // dB
    float reverbDelay = 0.011f;     // s
    float hfReference = 5000.0f;    // Hz
    float lfReference = 250.0f;     // Hz
    float roomRolloffFactor = 0.0f;
    float diffusion = 100.0f;       // 0..100
    float density = 100.0f;         // 0..100

    // ---- Environmental reverb (shared auxiliary bus) ----------------------------------
    // Serialized as "reverbFormat". Files written before the environmental reverb existed
    // carry no such key; the scene loader treats that absence as version 0 and migrates the
    // zone with legacyMode = true so old scenes keep their original sound. Components made
    // in the editor start at the current version with legacyMode = false.
    enum { kFormatLegacyOnly = 0, kFormatEnvironmental = 2, kCurrentFormatVersion = kFormatEnvironmental };
    int formatVersion = kCurrentFormatVersion;
    // true  = original per-listener EAX-style reverb (room/roomHF/reflections/... above).
    // false = shared environmental reverb driven by `environment` below.
    bool legacyMode = false;
    ReverbEnvironmentPreset environmentPreset = ReverbEnvironmentPreset::MediumRoom;
    ReverbEnvironmentSettings environment;   // defaults match the Medium Room preset
    int priority = 0;                // higher wins where zones overlap; ties: smaller zone, then lower id
    float transitionTime = 0.6f;     // s, listener cross-fade time when entering / leaving
    float exteriorLevel = 0.0f;      // %, how much of the zone is heard / excited from outside it
    float exteriorDistance = 4.0f;   // m, distance outside the zone over which that bleed fades out
};

struct GroundBakedTypeComponent {
    bool enabled = true;
    bool includeInBake = true;
    float areaCost = 1.0f;
};

struct ObsticleObjectComponent {
    bool enabled = true;
    bool carve = true;
    float padding = 0.2f;
};

struct AIAgentComponent {
    bool enabled = true;
    bool useTargetObject = true;
    int targetId = -1;
    glm::vec3 destination = glm::vec3(0.0f);
    float speed = 2.5f;
    float stoppingDistance = 0.2f;
    float repathInterval = 0.5f;
    bool autoRepath = true;
    bool alignToPath = true;
    bool debugDrawPath = true;
    float turnSpeed = 540.0f;          // deg/sec when aligning to path; 0 = snap instantly.
    float avoidancePadding = 0.3f;     // extra clearance from obstacles/walls during pathing (world units).
};

struct OffMeshLinkComponent {
    bool enabled = true;
    glm::vec3 startPoint = glm::vec3(0.0f);
    glm::vec3 endPoint = glm::vec3(0.0f);
    bool bidirectional = true;
    float costOverride = 0.0f; // 0 = use planar distance
};

struct Rig25DRootComponent {
    bool enabled = true;
};

enum class MapTransitionKind {
    Door = 0,
    OpenPassage = 1,
    Elevator = 2,
    Ladder = 3,
    Teleport = 4,
    Loading = 5,
    Custom = 6
};

struct MapRootComponent {
    bool enabled = true;
    std::string mapId;
    std::string startSectorId;
    std::string activeSectorId;
    int sectorVisibilityMode = 0;
    std::string notes;
};

struct MapSectorComponent {
    bool enabled = true;
    std::string sectorId;
    glm::vec2 graphPosition = glm::vec2(0.0f);
    glm::vec3 color = glm::vec3(0.31f, 0.55f, 0.90f);
    bool useCustomBounds = false;
    glm::vec3 boundsCenter = glm::vec3(0.0f);
    glm::vec3 boundsSize = glm::vec3(8.0f, 4.0f, 8.0f);
    std::string streamingTag;
    std::string notes;
    float estimatedMemoryMB = 0.0f;
};

struct MapTransitionComponent {
    bool enabled = true;
    std::string transitionId;
    std::string sourceSectorId;
    std::string destinationSectorId;
    std::string sourcePortalId;
    std::string destinationPortalId;
    bool bidirectional = true;
    bool locked = false;
    std::string condition;
    MapTransitionKind kind = MapTransitionKind::Door;
    std::string editorLabel;
    bool hasEntryTransform = false;
    glm::vec3 entryPosition = glm::vec3(0.0f);
    float entryYawDeg = 0.0f;
};

struct MapPortalComponent {
    bool enabled = true;
    std::string portalId;
    std::string transitionId;
    std::string sectorId;
    glm::vec2 openingSize = glm::vec2(1.2f, 2.2f);
};

struct MapMeshComponent {
    bool enabled = true;
    float gridSize = 0.5f;
    bool snapToGrid = true;
    bool vertexSnapping = false;
    bool surfaceSnapping = false;
    bool autoCollision = true;
};

struct AssemblageComponent {
    bool enabled = true;
    std::string assemblageId;
    std::string assetPath;
    bool showGrid = true;
    bool snapToGrid = true;
    glm::vec4 gridColor = glm::vec4(1.0f, 1.0f, 1.0f, 0.12f);
};

struct AssemblageLayerComponent {
    bool enabled = true;
    int layerId = -1;
    int sortingOrder = 0;
    bool locked = false;
    float opacity = 1.0f;
    glm::vec4 tint = glm::vec4(1.0f);
    bool receiveLighting2D = true;
    bool unlitLighting2D = false;
    float emissiveLighting2D = 0.0f;
    bool collisionEnabled = true;
};

struct Rig25DNodeComponent {
    bool enabled = true;
    int nodeId = -1;
    std::string nodeName;
};

struct ModuObjInstanceRef {
    std::string assetId;
    std::string instanceId;
    std::string lastKnownPath;
    int sourceLocalId = -1;
    bool isRoot = false;
    bool sourceMissing = false;
};

enum class XRHand { Left = 0, Right = 1 };

enum class XRControllerPoseSource { Grip = 0, Aim = 1 };

struct XROriginComponent {
    bool enabled = true;
    enum class Mode { FollowProjectSettings = 0, Floor = 1, EyeLevel = 2 };
    Mode trackingOriginMode = Mode::FollowProjectSettings;
    float rigScale = 1.0f;
    float cameraYOffset = 0.0f;
};

struct XRCameraComponent {
    bool enabled = true;
    bool trackPosition = true;
    bool trackRotation = true;
    bool applyTracking = true;
};

struct XRControllerComponent {
    bool enabled = true;
    XRHand hand = XRHand::Left;
    XRControllerPoseSource poseSource = XRControllerPoseSource::Grip;
    bool trackPosition = true;
    bool trackRotation = true;
    bool hideWhenNotTracked = false;
};

struct XRActionBasedControllerComponent {
    bool enabled = true;
    XRHand hand = XRHand::Left;

    int selectButton = 0;
    int activateButton = 2;
    int uiPressButton = 0;

    bool enableHaptics = true;
    float hapticAmplitude = 0.5f;
    float hapticDuration = 0.1f;

    bool selectHeld = false;
    bool selectStarted = false;
    bool selectEnded = false;
    bool activateHeld = false;
    bool activateStarted = false;
    bool activateEnded = false;
    bool uiPressHeld = false;
};

struct XRRayInteractorComponent {
    bool enabled = true;
    enum class RayType { Straight = 0 };
    RayType rayType = RayType::Straight;
    float maxDistance = 20.0f;
    uint32_t interactionMask = 0xFFFFFFFFu;
    bool uiInteraction = true;
    bool showLineVisual = true;
    glm::vec4 lineColor = glm::vec4(0.35f, 0.75f, 1.0f, 0.85f);
    // Where the ray starts, in metres in the interactor's local space (direction unchanged).
    glm::vec3 originOffset = glm::vec3(0.0f);

    int hoveredObjectId = -1;
    int selectedObjectId = -1;
    glm::vec3 hitPoint = glm::vec3(0.0f);
    bool hasHit = false;
};

struct XRDirectInteractorComponent {
    bool enabled = true;
    float interactionRadius = 0.1f;
    uint32_t interactionMask = 0xFFFFFFFFu;
    // Poke world-space canvases: hover within interactionRadius of the surface,
    // press by touching it (or with the controller's UI Press action).
    bool uiInteraction = true;
    // Where the poke happens, in metres in the interactor's local space (e.g. forward
    // to the hand model's fingertip). UI only; grabbing still uses the object origin.
    glm::vec3 uiPokeOffset = glm::vec3(0.0f);

    // Runtime UI poke state (not serialized), drawn as the fingertip dot.
    bool uiHovering = false;
    bool uiTouching = false;
    glm::vec3 uiPokePoint = glm::vec3(0.0f);

    int hoveredObjectId = -1;
    int selectedObjectId = -1;
};

struct XRGrabInteractableComponent {
    bool enabled = true;
    enum class MovementType { Instant = 0, Kinematic = 1, VelocityTracking = 2 };
    MovementType movementType = MovementType::VelocityTracking;

    bool allowLeftHand = true;
    bool allowRightHand = true;
    int attachTransformId = -1;
    bool trackPosition = true;
    bool trackRotation = true;
    bool throwOnDetach = true;
    float throwVelocityScale = 1.0f;
    float throwAngularVelocityScale = 1.0f;

    int heldByObjectId = -1;
    int hoveredByObjectId = -1;
    bool wasKinematic = false;
    bool hadGravity = true;
    bool stateSaved = false;

    bool hoverEnteredThisFrame = false;
    bool hoverExitedThisFrame = false;
    bool selectEnteredThisFrame = false;
    bool selectExitedThisFrame = false;
    bool activatedThisFrame = false;
    bool deactivatedThisFrame = false;
};

struct NetworkIdentityComponent {
    bool enabled = true;
    std::string assetId;
    bool syncPosition = true;
    bool syncRotation = true;
    bool syncScale = false;
    bool syncVelocity = false;
    int syncMode = 1;
    int sendRateHz = 0;
    float interpolationDelay = 0.1f;
    float maxExtrapolation = 0.25f;
    bool ownerOnlyWrites = true;
    bool spawnerOwns = true;

    uint32_t runtimeNetworkId = 0;
    int runtimeOwner = 0;
    bool runtimeHasAuthority = false;
    bool runtimeSpawned = false;
};

// Runtime-only (never serialized): the spawn / despawn effect currently playing on an
// object. The engine drives it for networked objects; the renderer reads it per draw.
// visible runs 0 (hidden) .. 1 (fully shown); y0/y1 are the world heights the front sweeps.
struct SpawnEffectState {
    bool active = false;
    float visible = 1.0f;
    glm::vec3 color = glm::vec3(0.2f, 0.9f, 1.0f);
    float y0 = 0.0f;
    float y1 = 2.2f;
    float edge = 0.12f;
};

struct NetworkManagerComponent {
    bool enabled = true;
    std::string appId;
    std::string appVersion = "1.0";
    std::string region;
    std::string nickname = "Player";
    bool autoConnect = false;
    bool offlineMode = false;
    int maxPlayers = 0;
    bool autoJoinLobby = true;
    std::string defaultRoomName;
    int sendRateHz = 20;
    int serializationRateHz = 10;
    int maxOutboundBytesPerSecond = 0;
    // Spawn / despawn effect for networked objects. 0 = none, 1 = Digital Materialize
    // (a glowing scanline front sweeps up the object).
    int spawnEffect = 1;
    float spawnEffectDuration = 1.6f;
    float despawnEffectDuration = 1.2f;
    glm::vec3 spawnEffectColor = glm::vec3(0.2f, 0.9f, 1.0f);
    float spawnEffectHeight = 2.2f;
    float spawnEffectEdge = 0.12f;
    // Remove (with the despawn effect) everything a player owns when they leave the room.
    bool despawnOnOwnerLeave = true;
};

class SceneObject {
public:
    std::string name;
    ObjectType type;
    bool enabled = true;
    bool IsInvariable = false;
    // Derived each hierarchy update: true when all ancestors are locally enabled.
    bool hierarchyEnabled = true;
    // Derived each hierarchy update (not serialized): true when some ancestor can move this
    // object at runtime (rigidbody, player controller, scripts or animation). Such objects
    // are excluded from world-space static merging.
    bool hierarchyMovingAncestor = false;
    int layer = 0;
    std::string tag = "Untagged";
    glm::vec4 editorIconTint = glm::vec4(1.0f);
    std::string editorIconPath;
    bool editorIconShowInViewport = false;
    bool hasRenderer = false;
    RenderType renderType = RenderType::None;
    bool faceCamera = false;
    bool hasLight = false;
    bool hasLight2D = false;
    bool hasReflectionCast = false;
    bool hasCamera = false;
    bool hasPostFX = false;
    bool hasUI = false;
    bool hasShadowCaster2D = false;
    glm::vec3 position;
    glm::vec3 rotation;
    glm::vec3 scale;
    glm::vec3 localPosition;
    glm::vec3 localRotation;
    glm::vec3 localScale;
    bool localInitialized = false;
    int id;
    int parentId = -1;
    std::vector<int> childIds;
    bool hasModuObjInstance = false;
    ModuObjInstanceRef moduObjInstance;
    bool hasNetworkIdentity = false;
    NetworkIdentityComponent networkIdentity;
    bool hasNetworkManager = false;
    NetworkManagerComponent networkManager;
    SpawnEffectState spawnFx;
    bool isExpanded = true;
    std::string meshPath;  // Path to imported model file
    int meshId = -1;       // Index into loaded mesh caches (OBJLoader / ModelLoader)
    int meshSourceIndex = -1; // Source mesh index for multi-mesh models
    // Importers split a mesh into one source mesh per material. A renderer with several materials
    // lists them all here, in material slot order: slot 0 wears `material`, slot k wears
    // additionalMaterialPaths[k - 1]. Empty for an object that draws one source mesh.
    std::vector<int> meshParts;
    // Surface tag of each material slot; empty = the object's own tag. See SurfaceTagAtPoint.
    std::vector<std::string> materialTags;
    std::vector<BlendShapeWeight> blendShapes; // Non-zero blend shape weights of the renderer's mesh
    MaterialProperties material;
    std::string materialPath;       // Optional external material asset
    std::string albedoTexturePath;
    std::string overlayTexturePath;
    std::string normalMapPath;
    std::string shaderPackPath;
    std::string vertexShaderPath;
    std::string fragmentShaderPath;
    bool useOverlay = false;
    LightComponent light;  // Only used when type is a light
    ReflectionCastComponent reflectionCast;
    MirrorSettings mirror;  // Only used when renderType is Mirror
    Light2DComponent light2D;
    ShadowCaster2DComponent shadowCaster2D;
    CameraComponent camera; // Only used when type is camera
    PostFXSettings postFx;  // Only used when type is PostFXNode
    std::vector<ScriptComponent> scripts;
    std::vector<std::string> additionalMaterialPaths;
    bool hasRigidbody = false;
    RigidbodyComponent rigidbody;
    bool hasRigidbody2D = false;
    Rigidbody2DComponent rigidbody2D;
    bool hasCollider2D = false;
    Collider2DComponent collider2D;
    bool hasParallaxLayer2D = false;
    ParallaxLayer2DComponent parallaxLayer2D;
    bool hasCameraFollow2D = false;
    CameraFollow2DComponent cameraFollow2D;
    bool hasCollider = false;
    ColliderComponent collider;
    bool hasPlayerController = false;
    PlayerControllerComponent playerController;
    bool hasAudioSource = false;
    AudioSourceComponent audioSource;
    bool hasAudioFX = false;
    AudioFXComponent audioFX;
    bool hasVideoPlayer = false;
    VideoPlayerComponent videoPlayer;
    bool hasParticleSystem2D = false;
    ParticleSystem2DComponent particleSystem2D;
    bool hasReverbZone = false;
    ReverbZoneComponent reverbZone;
    bool hasInstancer = false;
    InstancerComponent instancer;
    bool hasTerrain = false;
    TerrainComponent terrain;
    bool hasWorld = false;
    WorldComponent world;
    bool hasXROrigin = false;
    XROriginComponent xrOrigin;
    bool hasXRCamera = false;
    XRCameraComponent xrCamera;
    bool hasXRController = false;
    XRControllerComponent xrController;
    bool hasXRActionBasedController = false;
    XRActionBasedControllerComponent xrActionBasedController;
    bool hasXRRayInteractor = false;
    XRRayInteractorComponent xrRayInteractor;
    bool hasXRDirectInteractor = false;
    XRDirectInteractorComponent xrDirectInteractor;
    bool hasXRGrabInteractable = false;
    XRGrabInteractableComponent xrGrabInteractable;
    bool hasGroundBakedType = false;
    GroundBakedTypeComponent groundBakedType;
    bool hasObsticleObject = false;
    ObsticleObjectComponent obsticleObject;
    bool hasAIAgent = false;
    AIAgentComponent aiAgent;
    bool hasOffMeshLink = false;
    OffMeshLinkComponent offMeshLink;
    bool hasAnimation = false;
    AnimationComponent animation;
    bool hasSkeletalAnimation = false;
    SkeletalAnimationComponent skeletal;
    bool hasRig25DRoot = false;
    Rig25DRootComponent rig25DRoot;
    bool hasRig25DNode = false;
    Rig25DNodeComponent rig25DNode;
    UIElementComponent ui;
    bool runtimeHasAlbedoTextureOverride = false;
    unsigned int runtimeAlbedoTextureOverrideId = 0;
    bool runtimeAlbedoTextureFlipX = false;
    bool runtimeAlbedoTextureFlipY = false;
    std::vector<std::string> inspectorComponentOrder;
    int nextInspectorScriptId = 1;
    bool hasMapRoot = false;
    MapRootComponent mapRoot;
    bool hasMapSector = false;
    MapSectorComponent mapSector;
    bool hasMapTransition = false;
    MapTransitionComponent mapTransition;
    bool hasMapPortal = false;
    MapPortalComponent mapPortal;
    bool hasMapMesh = false;
    MapMeshComponent mapMesh;
    bool editorSectorHidden = false;
    bool hasAssemblage = false;
    AssemblageComponent assemblage;
    bool hasAssemblageLayer = false;
    AssemblageLayerComponent assemblageLayer;
    PlayerViewMotionSettings playerViewMotion;
    PlayerControlFeelSettings playerControlFeel;
    PlayerMovementAudioSettings playerMovementAudio;
    std::string metallicRoughnessMapPath;
    std::string metallicMapPath;
    std::string roughnessMapPath;
    std::string opacityMapPath;
    std::string emissiveMapPath;
    std::string occlusionMapPath;
    std::string heightMapPath;
    bool hasBakeConfig = false;
    BakeConfigComponent bakeConfig;

    SceneObject(const std::string& name, ObjectType type, int id)
        : name(name),
          type(type),
          position(0.0f),
          rotation(0.0f),
          scale(1.0f),
          localPosition(0.0f),
          localRotation(0.0f),
          localScale(1.0f),
          localInitialized(true),
          id(id) {}
};

inline int CountNetworkManagers(const std::vector<SceneObject>& objects, int* outFirstId = nullptr) {
    int count = 0;
    for (const SceneObject& obj : objects) {
        if (!obj.hasNetworkManager || !obj.networkManager.enabled) continue;
        if (count == 0 && outFirstId) *outFirstId = obj.id;
        ++count;
    }
    return count;
}

inline int FindActiveNetworkManager(const std::vector<SceneObject>& objects) {
    int firstId = -1;
    return CountNetworkManagers(objects, &firstId) == 1 ? firstId : -1;
}

inline bool HasRendererComponent(const SceneObject& obj) {
    return obj.hasRenderer && obj.renderType != RenderType::None;
}

// One renderer drawing several source meshes, each with its own material slot.
inline bool IsMultiMaterialModel(const SceneObject& obj) {
    return obj.meshParts.size() > 1 && obj.renderType == RenderType::Model;
}

inline bool IsRawMeshPath(const fs::path& path) {
    std::string ext = path.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
    return ext == ".rmesh";
}

inline bool IsRawMeshPath(const std::string& path) {
    if (path.empty()) return false;
    return IsRawMeshPath(fs::path(path));
}

inline bool IsMMeshPath(const fs::path& path) {
    if (path.empty()) return false;
    std::string ext = path.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
    return ext == ".mmesh";
}

inline bool IsMeshEditablePath(const fs::path& path) {
    return IsRawMeshPath(path) || IsMMeshPath(path);
}

inline bool IsMeshEditablePath(const std::string& path) {
    if (path.empty()) return false;
    return IsMeshEditablePath(fs::path(path));
}

inline bool IsMMeshPath(const std::string& path) {
    if (path.empty()) return false;
    return IsMMeshPath(fs::path(path));
}

inline bool IsObjectEnabledInHierarchy(const SceneObject& obj) {
    return obj.enabled && obj.hierarchyEnabled && !obj.editorSectorHidden;
}

inline bool HasUIComponent(const SceneObject& obj) {
    return obj.hasUI && obj.ui.type != UIElementType::None;
}

inline bool UsesUIOnly2DPhysics(const SceneObject& obj) {
    return HasUIComponent(obj) && obj.type != ObjectType::Sprite25D;
}

inline bool HasRig25DRootComponent(const SceneObject& obj) {
    return obj.hasRig25DRoot;
}

inline bool HasRig25DNodeComponent(const SceneObject& obj) {
    return obj.hasRig25DNode;
}

inline bool IsRig25DObject(const SceneObject& obj) {
    return HasRig25DRootComponent(obj) || HasRig25DNodeComponent(obj);
}

inline bool IsRig25DNodeTargetable(const SceneObject& obj) {
    return HasRig25DNodeComponent(obj) && obj.rig25DNode.nodeId >= 0;
}

inline bool IsPipeline25DOnlyRigObject(const SceneObject& obj) {
    return IsRig25DObject(obj);
}

inline float GetAudioSpatialBlend(const AudioSourceComponent& src) {
    return std::clamp(src.spatial ? src.spatialBlend : 0.0f, 0.0f, 1.0f);
}

inline bool AudioSourceUsesSpatialization(const AudioSourceComponent& src) {
    return GetAudioSpatialBlend(src) > 0.001f;
}

inline std::string MakeInspectorScriptComponentKey(int inspectorId) {
    return "script:" + std::to_string(inspectorId);
}

inline bool IsInspectorScriptComponentKey(const std::string& key) {
    return key.rfind("script:", 0) == 0;
}

inline int ParseInspectorScriptComponentId(const std::string& key) {
    if (!IsInspectorScriptComponentKey(key)) return -1;
    try {
        return std::stoi(key.substr(7));
    } catch (...) {
        return -1;
    }
}

inline const std::vector<std::string>& GetDefaultInspectorComponentOrderTemplate() {
    static const std::vector<std::string> order = {
        "map_root",
        "map_sector",
        "map_transition",
        "map_portal",
        "map_mesh",
        "assemblage",
        "assemblage_layer",
        "ui",
        "collider",
        "player_controller",
        "rigidbody3d",
        "rigidbody2d",
        "collider2d",
        "parallax2d",
        "audio_source",
        "audio_fx",
        "video_player",
        "network_manager",
        "network_identity",
        "particle_system2d",
        "ground_baked",
        "obstacle",
        "ai_agent",
        "rig25d_root",
        "rig25d_node",
        "animation",
        "skeletal_animation",
        "reverb_zone",
        "instancer",
        "terrain",
        "xr_origin",
        "xr_camera",
        "xr_controller",
        "xr_action_controller",
        "xr_ray_interactor",
        "xr_direct_interactor",
        "xr_grab_interactable",
        "camera",
        "camera_follow2d",
        "post_fx",
        "reflection_cast",
        "bake_config",
        "script",
        "renderer",
        "light",
        "light2d",
        "shadow_caster2d"
    };
    return order;
}

inline int RuntimeUiSortOrderOf(const SceneObject& obj) {
    if (obj.hasAssemblageLayer) return obj.assemblageLayer.sortingOrder;
    return obj.hasUI ? obj.ui.sortingOrder : 0;
}

inline void EnsureInspectorComponentMetadata(SceneObject& obj) {
    int nextScriptId = std::max(1, obj.nextInspectorScriptId);
    std::unordered_set<int> usedScriptIds;
    for (ScriptComponent& script : obj.scripts) {
        if (script.inspectorId > 0 && usedScriptIds.insert(script.inspectorId).second) {
            nextScriptId = std::max(nextScriptId, script.inspectorId + 1);
            continue;
        }
        while (usedScriptIds.count(nextScriptId) > 0) {
            ++nextScriptId;
        }
        script.inspectorId = nextScriptId++;
        usedScriptIds.insert(script.inspectorId);
    }
    obj.nextInspectorScriptId = nextScriptId;

    std::vector<std::string> presentKeys;
    presentKeys.reserve(30 + obj.scripts.size());
    if (obj.hasMapRoot) presentKeys.push_back("map_root");
    if (obj.hasMapSector) presentKeys.push_back("map_sector");
    if (obj.hasMapTransition) presentKeys.push_back("map_transition");
    if (obj.hasMapPortal) presentKeys.push_back("map_portal");
    if (obj.hasMapMesh) presentKeys.push_back("map_mesh");
    if (obj.hasAssemblage) presentKeys.push_back("assemblage");
    if (obj.hasAssemblageLayer) presentKeys.push_back("assemblage_layer");
    if (HasUIComponent(obj)) presentKeys.push_back("ui");
    if (obj.hasCollider) presentKeys.push_back("collider");
    if (obj.hasPlayerController) presentKeys.push_back("player_controller");
    if (obj.hasRigidbody) presentKeys.push_back("rigidbody3d");
    if (obj.hasRigidbody2D) presentKeys.push_back("rigidbody2d");
    if (obj.hasCollider2D) presentKeys.push_back("collider2d");
    if (obj.hasParallaxLayer2D) presentKeys.push_back("parallax2d");
    if (obj.hasAudioSource) presentKeys.push_back("audio_source");
    if (obj.hasAudioFX) presentKeys.push_back("audio_fx");
    if (obj.hasVideoPlayer) presentKeys.push_back("video_player");
    if (obj.hasNetworkManager) presentKeys.push_back("network_manager");
    if (obj.hasNetworkIdentity) presentKeys.push_back("network_identity");
    if (obj.hasParticleSystem2D) presentKeys.push_back("particle_system2d");
    if (obj.hasGroundBakedType) presentKeys.push_back("ground_baked");
    if (obj.hasObsticleObject) presentKeys.push_back("obstacle");
    if (obj.hasAIAgent) presentKeys.push_back("ai_agent");
    if (obj.hasOffMeshLink) presentKeys.push_back("offmesh_link");
    if (obj.hasRig25DRoot) presentKeys.push_back("rig25d_root");
    if (obj.hasRig25DNode) presentKeys.push_back("rig25d_node");
    if (obj.hasAnimation) presentKeys.push_back("animation");
    if (obj.hasSkeletalAnimation) presentKeys.push_back("skeletal_animation");
    if (obj.hasReverbZone) presentKeys.push_back("reverb_zone");
    if (obj.hasInstancer) presentKeys.push_back("instancer");
    if (obj.hasTerrain) presentKeys.push_back("terrain");
    if (obj.hasWorld) presentKeys.push_back("world");
    if (obj.hasXROrigin) presentKeys.push_back("xr_origin");
    if (obj.hasXRCamera) presentKeys.push_back("xr_camera");
    if (obj.hasXRController) presentKeys.push_back("xr_controller");
    if (obj.hasXRActionBasedController) presentKeys.push_back("xr_action_controller");
    if (obj.hasXRRayInteractor) presentKeys.push_back("xr_ray_interactor");
    if (obj.hasXRDirectInteractor) presentKeys.push_back("xr_direct_interactor");
    if (obj.hasXRGrabInteractable) presentKeys.push_back("xr_grab_interactable");
    if (obj.hasCamera) presentKeys.push_back("camera");
    if (obj.hasCameraFollow2D) presentKeys.push_back("camera_follow2d");
    if (obj.hasPostFX) presentKeys.push_back("post_fx");
    if (obj.hasReflectionCast) presentKeys.push_back("reflection_cast");
    if (obj.hasBakeConfig) presentKeys.push_back("bake_config");
    if (obj.hasRenderer) presentKeys.push_back("renderer");
    if (obj.hasLight) presentKeys.push_back("light");
    if (obj.hasLight2D) presentKeys.push_back("light2d");
    if (obj.hasShadowCaster2D) presentKeys.push_back("shadow_caster2d");
    for (const ScriptComponent& script : obj.scripts) {
        presentKeys.push_back(MakeInspectorScriptComponentKey(script.inspectorId));
    }

    std::unordered_set<std::string> presentSet(presentKeys.begin(), presentKeys.end());
    std::vector<std::string> sanitizedOrder;
    sanitizedOrder.reserve(presentKeys.size());
    std::unordered_set<std::string> seenKeys;
    for (const std::string& key : obj.inspectorComponentOrder) {
        if (presentSet.count(key) == 0) continue;
        if (!seenKeys.insert(key).second) continue;
        sanitizedOrder.push_back(key);
    }

    const auto appendIfMissing = [&](const std::string& key) {
        if (presentSet.count(key) == 0) return;
        if (!seenKeys.insert(key).second) return;
        sanitizedOrder.push_back(key);
    };

    for (const std::string& templateKey : GetDefaultInspectorComponentOrderTemplate()) {
        if (templateKey == "script") {
            for (const ScriptComponent& script : obj.scripts) {
                appendIfMissing(MakeInspectorScriptComponentKey(script.inspectorId));
            }
            continue;
        }
        appendIfMissing(templateKey);
    }

    obj.inspectorComponentOrder = std::move(sanitizedOrder);
}
