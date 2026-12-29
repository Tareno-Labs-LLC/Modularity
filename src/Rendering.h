#pragma once

#include "Common.h"
#include "SceneObject.h"
#include "RenderableList.h"
#include "RendererResizePolicy.h"
#include "../include/Shaders/Shader.h"
#include "../include/Textures/Texture.h"
#include "../include/Textures/TexturePrefetch.h"
#include "../include/Skybox/Skybox.h"
#include "GIBakeFile.h"
#include "World/OceanTypes.h"
#include "World/BillboardTypes.h"
#include <array>
#include <functional>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <cstdint>
#include <limits>

// Cube vertex data (position + normal + texcoord)
extern float vertices[288];
extern float mirrorPlaneVertices[48];

constexpr int kRendererMaxRealtimeLights = 32;

enum class SceneRenderMode { Normal = 0, ShadedWireframe = 1, Wireframe = 2 };

// Minimum far plane applied to every projection the renderer builds while a streamed world is active.
extern float gModuWorldFarPlane;

enum class RendererColorPrecision { Auto = 0, SDR8 = 1, HDR16F = 2 };

// Primitive generation functions
std::vector<float> generateSphere(int segments = 32, int rings = 16);
std::vector<float> generateCapsule(int segments = 16, int rings = 8);
std::vector<float> generateCapsuleShape(float radius, float cylinderHalfHeight,
                                        int segments = 16, int rings = 8);
std::vector<float> generateTorus(int segments = 32, int sides = 16);

class Mesh {
private:
    unsigned int VAO, VBO;
    unsigned int boneVBO = 0;
    int vertexCount;
    int strideFloats = 8;
    bool dynamic = false;
    bool hasBones = false;
    // Unique per constructed mesh and never reused, so a cache keyed on a mesh
    // can tell a re-imported mesh from the one it replaced, even at the same address.
    uint64_t serial = 0;

public:
    Mesh(const float* vertexData, size_t dataSizeBytes);
    Mesh(const float* vertexData, size_t dataSizeBytes, bool dynamicUsage,
         const void* boneData, size_t boneDataBytes);
    // A dynamic copy of `source` with its own positions/normals/uvs and the same bone and
    // extra streams, for objects that deform their mesh (blend shapes).
    Mesh(const Mesh& source, const float* vertexData);
    ~Mesh();

    void draw() const;
    void drawInstanced(unsigned int matrixBuffer, int count) const;
    void updateVertices(const float* vertexData, size_t dataSizeBytes);
    int getVertexCount() const { return vertexCount; }
    bool isDynamic() const { return dynamic; }
    bool usesBones() const { return hasBones; }
    unsigned int getVertexBuffer() const { return VBO; }
    uint64_t getSerial() const { return serial; }
    // The vertices now describe a different shape: takes a new serial, so shadow maps and
    // other caches keyed on the mesh refresh.
    void markContentChanged();

    // Optional per-vertex streams for foliage (auxiliary), in their own buffer on the
    // same VAO so the 8-float main stream - which the MDI arena, CPU skinning and
    // static merge all copy as 32-byte vertices - never changes. Arrays a mesh
    // lacks stay disabled and read the GL default (0,0,0,1): AO 1, no motion.
    static constexpr unsigned int kAttribColor = 9;  // vec4 vertex color
    static constexpr unsigned int kAttribUV1 = 10;   // vec2 TEXCOORD1
    static constexpr unsigned int kAttribUV2 = 11;   // vec2/vec3 TEXCOORD2
    // Any pointer may be null. uv2 holds uv2Components (2 or 3) floats per vertex;
    // vertexCount must equal getVertexCount().
    void setExtraAttributes(const float* color4, const float* uv1, const float* uv2,
                            int uv2Components, size_t vertexCount);
    bool hasExtraAttributes() const { return extraVBO != 0; }
    bool hasVertexColors() const { return extraHasColor; }
    bool hasAuxiliaryStreams() const { return extraHasColor && extraHasUV1 && extraUV2Components >= 2; }
    int getUV2Components() const { return extraUV2Components; }

private:
    unsigned int extraVBO = 0;
    bool extraHasColor = false;
    bool extraHasUV1 = false;
    int extraUV2Components = 0;
};

class OBJLoader {
public:
    struct LoadedMesh {
        struct SubMesh {
            std::unique_ptr<Mesh> mesh;
            int materialIndex = 0;
            int vertexCount = 0;
            int faceCount = 0;
        };

        std::string path;
        std::unique_ptr<Mesh> mesh;
        std::string name;
        int vertexCount = 0;
        int faceCount = 0;
        bool hasNormals = false;
        bool hasTexCoords = false;
        glm::vec3 boundsMin = glm::vec3(FLT_MAX);
        glm::vec3 boundsMax = glm::vec3(-FLT_MAX);
        std::vector<glm::vec3> triangleVertices; // positions duplicated per-triangle for picking
        std::vector<glm::vec3> positions; // unique vertex positions for physics
        std::vector<uint32_t> triangleIndices; // triangle indices into positions
        bool isSkinned = false;
        std::vector<std::string> boneNames;
        std::vector<std::string> boneNodePaths;
        // Root node of the armature that owns each bone. Models may contain several separate
        // armatures whose bones share names ("Bone", "Bone.001", ...); the armature path keeps
        // binding inside the right one instead of matching the first same-named node.
        std::vector<std::string> boneArmaturePaths;
        std::vector<glm::mat4> inverseBindMatrices;
        std::vector<glm::ivec4> boneIds;
        std::vector<glm::vec4> boneWeights;
        std::vector<float> baseVertices;
        std::vector<SubMesh> subMeshes;
        std::vector<std::string> materialSlots;
        // Blend shapes, indexed like `positions` and sparse: only vertices a shape moves.
        struct BlendShape {
            struct Delta {
                uint32_t vertex = 0;
                glm::vec3 position{0.0f};
                glm::vec3 normal{0.0f};
            };
            std::string name;
            std::vector<Delta> deltas;
            glm::vec3 deltaMin{0.0f}; // extent of the position deltas at full weight
            glm::vec3 deltaMax{0.0f};
        };
        std::vector<BlendShape> blendShapes;
        // Importers split one mesh into a part per material. Parts of the same mesh share this
        // id (-1 = not split) and must keep equal weights or the surface tears where they meet.
        int blendShapeGroup = -1;
        // Grows a mesh-local box so it encloses the mesh with these weights applied.
        void expandBoundsForBlendShapes(const std::vector<BlendShapeWeight>& weights,
                                        glm::vec3& lo, glm::vec3& hi) const;
        // Set on a combined mesh (ModelLoader::resolveMeshId with several parts): the loaded mesh
        // behind each material slot (-1 = no longer in the file), and per slot the index in this
        // mesh's bone list of every bone the part knows. A combined mesh has no GPU buffers of
        // its own; it is what bounds, picking, physics and bone binding see.
        std::vector<int> partMeshIds;
        std::vector<std::vector<int>> partBones;
        // Extra streams uploaded through Mesh::setExtraAttributes (informational).
        bool hasVertexColors = false;
        bool hasUV1 = false;
        int uv2Components = 0;
    };

private:
    std::vector<LoadedMesh> loadedMeshes;

public:
    int loadOBJ(const std::string& filepath, std::string& errorMsg);
    Mesh* getMesh(int index);
    const LoadedMesh* getMeshInfo(int index) const;
    const std::vector<LoadedMesh>& getAllMeshes() const { return loadedMeshes; }
    void clear() { std::vector<LoadedMesh>().swap(loadedMeshes); }
    size_t getMeshCount() const { return loadedMeshes.size(); }
};

class Camera;

glm::mat4 BuildCameraProjection(const Camera& camera, int width, int height,
                                float fovDeg, float nearPlane, float farPlane);

const std::vector<float>* GetObjectTriangleVertexStream(const SceneObject& obj);

// Project Settings > Graphics Manager > Optimization. Everything defaults to off, and
// with nothing enabled renderSceneInternal takes the path it always took, so a project
// can A/B these against the renderer it shipped with.
enum class RenderOptimizationStrategy { Manual = 0, Automatic = 1 };

struct RenderOptimizationSettings {
    bool cpuFrustumCulling = false;
    bool multiDrawIndirect = false;
    bool gpuDrivenCulling = false;
    bool lodOptimization = false;
    bool hiZOcclusionCulling = false;
    bool materialSorting = false;
    bool staticObjectCaching = false;
    // Manual runs exactly the flags above. Automatic treats them as the allowed set
    // and picks which to run from the scene's size and measured cost.
    RenderOptimizationStrategy strategy = RenderOptimizationStrategy::Manual;
    // LOD: objects whose bounding sphere projects smaller than this are skipped.
    float lodMinScreenSizePx = 1.5f;
};

// What the current GL context can run. A reason is empty when the feature is supported.
struct RenderOptimizationSupport {
    bool multiDrawIndirect = false;
    bool computeCulling = false;
    bool indirectCount = false;
    bool hiZ = false;
    std::string multiDrawIndirectReason;
    std::string computeCullingReason;
    std::string hiZReason;
};

// RenderStats::optimizationFeatures: which optimizations actually ran in a pass.
enum RenderOptimizationFeature : uint32_t {
    kRenderOptCpuCulling = 1u << 0,
    kRenderOptStaticCache = 1u << 1,
    kRenderOptSorting = 1u << 2,
    kRenderOptLod = 1u << 3,
    kRenderOptMultiDraw = 1u << 4,
    kRenderOptGpuCulling = 1u << 5,
    kRenderOptHiZ = 1u << 6,
};

// Foliage wind for one frame (see Renderer::setSceneWind).
struct SceneWindState {
    glm::vec3 direction = glm::vec3(0.0f, 0.0f, 1.0f); // world, normalized, blowing toward
    float strength = 0.0f;   // auxiliary _CTI_SRP_Wind.w
    float turbulence = 0.0f; // auxiliary _CTI_SRP_Turbulence
    float time = 0.0f;       // seconds; auxiliary _Time.y
};

class Renderer {
public:
    struct RenderStats {
        int drawCalls = 0;
        int meshDraws = 0;
        int fullscreenDraws = 0;
        long long triangles = 0;
        // Filled by the optimized path. The legacy path only fills visibleRenderables.
        int objectsSubmitted = 0;    // renderables that reached culling
        int objectsCulled = 0;       // rejected by the CPU frustum test
        int objectsLodCulled = 0;    // rejected by LOD screen size on the CPU
        int visibleRenderables = 0;  // drawn per object or as a CPU-visible MDI command
        int mdiObjects = 0;          // objects owned by multi-draw batches
        int mdiBatches = 0;
        int multiDrawCalls = 0;
        int instancedDrawCalls = 0;
        int instancedObjects = 0;
        int shadowMapUpdates = 0;
        int shadowMapReuses = 0;
        int indirectDrawCommands = 0;
        float cpuCullingMs = 0.0f;
        float queueBuildMs = 0.0f;
        float sortingMs = 0.0f;
        // GPU culling results come back asynchronously, a few frames old, and are
        // -1 until the first one lands. Nothing waits on the GPU for them.
        float gpuCullingMs = -1.0f;
        int gpuVisible = -1;
        uint32_t optimizationFeatures = 0;  // RenderOptimizationFeature bits
        bool optimizationAutomatic = false;
    };
    struct StaticMergeBatch {
        std::unique_ptr<Mesh> mesh;
        std::string vertPath;
        std::string fragPath;
        MaterialProperties material;
        std::string materialPath;
        std::string albedoTexturePath;
        std::string overlayTexturePath;
        std::string normalMapPath;
        std::string metallicRoughnessMapPath;
        std::string metallicMapPath;
        std::string roughnessMapPath;
        std::string opacityMapPath;
        std::string emissiveMapPath;
        std::string occlusionMapPath;
        std::string heightMapPath;
        bool useOverlay = false;
        bool unlit = false;
        bool doubleSided = false;
        glm::vec3 boundsCenter = glm::vec3(0.0f);
        float boundsRadius = 0.0f;
        int bakeArea = -1;
        bool bakeDetail = false;
    };

    struct PostProcessStats {
        float totalMs = 0.0f;
        float resolveMs = 0.0f;
        float bloomExtractMs = 0.0f;
        float bloomBlurMs = 0.0f;
        float compositeMs = 0.0f;
        // GPU time from timestamp queries, a few frames old; -1 where timers are
        // unavailable (GLES) or nothing has resolved yet. The *Ms fields above are
        // CPU submission time only.
        float gpuTotalMs = -1.0f;
        float gpuBloomMs = -1.0f;
        float gpuCompositeMs = -1.0f;
        int bloomMipCount = 0;
        int activeVolumeCount = 0;
        int resolvedVolumeId = -1;
        std::string resolvedVolumeName;
        float resolvedBlend = 0.0f;
        int activeEffectCount = 0;
        bool hdrEnabled = false;
        bool bloomUsed = false;
        bool motionBlurUsed = false;
        bool executionBegan = false;
        bool compositeExecuted = false;
        bool finalTextureDiffersFromSource = false;
        unsigned int sourceTextureId = 0;
        unsigned int sourceFramebufferId = 0;
        unsigned int bloomExtractDestinationTextureId = 0;
        unsigned int bloomExtractDestinationFramebufferId = 0;
        unsigned int bloomBlurTextureId = 0;
        unsigned int bloomBlurFramebufferId = 0;
        unsigned int compositeDestinationTextureId = 0;
        unsigned int compositeDestinationFramebufferId = 0;
        unsigned int finalPresentedTextureId = 0;
        unsigned int finalPresentedFramebufferId = 0;
        std::string skipReason;
    };

    struct UiTargetInfo {
        unsigned int fbo = 0;
        unsigned int texture = 0;
        int width = 0;
        int height = 0;
        int framebufferWidth = 0;
        int framebufferHeight = 0;
        int x = 0;
        int y = 0;
        int clearX = 0;
        int clearY = 0;
        int clearWidth = 0;
        int clearHeight = 0;
        glm::vec4 uvTransform = glm::vec4(1.0f, 1.0f, 0.0f, 0.0f);
        bool usesAtlas = false;
        bool invalidated = false;
        uint64_t atlasKey = 0;
    };

private:
    unsigned int framebuffer = 0, viewportTexture = 0;
    unsigned int sceneDepthTexture = 0;
    unsigned int sceneDepthTextureForPass = 0;
    unsigned int sceneColorTextureForPass = 0;
    int currentWidth = 800, currentHeight = 600;
    bool resizeInProgress = false;
    bool rendererShuttingDown = false;
    struct RenderTarget {
        unsigned int fbo = 0;
        unsigned int texture = 0;
        unsigned int rbo = 0;
        unsigned int depthTexture = 0;
        int width = 0;
        int height = 0;
        bool hasAlpha = false;
        bool hdr = false;
        bool hasDepth = true;
        bool depthSampleable = false;
        bool rg16f = false;
        MaterialProperties::TextureFilter textureFilter = MaterialProperties::TextureFilter::Bilinear;
    };
    struct RenderTargetOptions {
        bool alpha = false;
        bool hdr = false;
        bool depth = true;
        bool depthSampleable = false;
        bool rg16f = false;
    };
    struct ResolvedPostFX {
        PostFXSettings settings;
        PostFXSettings polarizationSettings;
        bool hasPolarizationLayer = false;
        int activeVolumeCount = 0;
        int resolvedVolumeId = -1;
        std::string resolvedVolumeName;
        float resolvedBlend = 0.0f;
    };
    RenderTarget previewTarget;
    RenderTarget externalSceneTarget;
    std::unordered_map<int, RenderTarget> extraPreviewTargets;
    std::unordered_map<int, uint64_t> extraPreviewTargetLastUsed;
    RenderTarget postTarget;
    RenderTarget previewPostTarget;
    // renderSceneToTarget's own post-FX output (the headset eyes). Sharing previewPostTarget
    // made every eye overwrite the texture a cached scene preview (View Output) still shows.
    RenderTarget externalPostTarget;
    bool postFxUseExternalTarget = false;
    RenderTarget polarizationTarget;
    RenderTarget overlayCaptureTarget;
    RenderTarget bandLayerTarget;
    RenderTarget bandCaptureTarget;
    int bandRegionX = 0;
    int bandRegionY = 0;
    int bandRegionWidth = 0;
    int bandRegionHeight = 0;
    int bandPreviousFramebuffer = 0;
    bool bandRegionActive = false;
    // AO stores visibility + linear eye depth, independent of scene color precision.
    RenderTarget aoTarget;
    RenderTarget aoBlurTarget;
    struct MotionHistory {
        glm::mat4 viewProjection{1.0f};
        glm::mat4 projection{1.0f};
        glm::vec3 position{0.0f};
        glm::vec3 forward{0.0f, 0.0f, -1.0f};
        double time = 0.0;
        int width = 0, height = 0;
        bool valid = false;
    };
    MotionHistory viewportMotionHistory;
    std::array<MotionHistory, 4> xrMotionHistory{};
    std::unordered_map<int, MotionHistory> previewMotionHistory;
    unsigned int shadowCompareSampler = 0;   // hardware-filtered depth tests on the cube shadow maps
    RenderTarget volumetricTarget;
    RenderTarget volumetricBlurTarget;
    RenderTarget ssrTarget;
    struct SurfaceBufferTarget {
        unsigned int fbo = 0;
        unsigned int texture = 0;
        unsigned int attachedDepth = 0;
        int width = 0;
        int height = 0;
    };
    SurfaceBufferTarget surfaceTarget;
    // Voxel cone traced GI (RenderVoxelGI.cpp), after jose-villegas/VCTRenderer.
    struct VoxelGILight {
        int type = 0;
        glm::vec3 dir = glm::vec3(0.0f, -1.0f, 0.0f);
        glm::vec3 pos = glm::vec3(0.0f);
        glm::vec3 color = glm::vec3(1.0f);
        float intensity = 0.0f;
        float range = 0.0f;
        float inner = 0.0f;
        float outer = 0.0f;
        int shadowMapIndex = -1;
        int shadowKind = 0;
        float shadowBias = 0.0f;
        float shadowFar = 0.0f;
        glm::mat4 shadowMatrix = glm::mat4(1.0f);
    };
    struct VoxelGIDraw {
        const SceneObject* obj = nullptr;
        Mesh* mesh = nullptr;
        glm::mat4 model = glm::mat4(1.0f);
    };
    struct VoxelGIMotion {
        uint64_t hash = 0;
        uint64_t lastChangeFrame = 0;
        uint64_t lastSeenFrame = 0;
    };
    struct VoxelGIState {
        unsigned int albedo = 0;     // r32ui, packed RGBA8 running average (gamma albedo)
        unsigned int normal = 0;     // r32ui, packed RGBA8 running average (encoded normal)
        unsigned int emission = 0;   // r32ui, packed RGBA8 running average (sqrt-encoded)
        unsigned int flags = 0;      // r8ui, 1 = written by the static pass
        unsigned int direct = 0;     // rgba16f, injected direct light (only with bounces)
        unsigned int radiance = 0;   // rgba16f, what surfaces gather (unit 16)
        unsigned int aniso = 0;      // rgba16f atlas of six-direction mips (unit 23)
        unsigned int fbo = 0;        // attachment-less, for the voxelization raster
        unsigned int coarse = 0;     // r8ui, res/4: any voxel occupied in that 4^3 cell
        unsigned int brickLights = 0;// r32ui, res/16: bit i = light i can reach that brick
        unsigned int voxelList = 0;  // SSBO: indirect dispatch args, count, packed occupied voxels
        unsigned int lightBuffer = 0;// SSBO: GiLight[32]
        unsigned int listCapacity = 0;
        unsigned int dynamicList = 0;   // SSBO like voxelList, moving objects' voxels only
        unsigned int dynamicCapacity = 0;
        // Voxel box the moving objects occupied at the last update; a dynamic update
        // clears and rebuilds the union of that and their new box.
        glm::ivec3 prevDynamicLo = glm::ivec3(0);
        glm::ivec3 prevDynamicHi = glm::ivec3(0);
        bool prevDynamicValid = false;
        int coarseResolution = 0;
        int bricksPerAxis = 0;
        int resolution = 0;
        int anisoLevels = 0;
        size_t vramBytes = 0;
        std::vector<uint32_t> brickScratch;
        // GPU time of an update, read back two updates later so it never stalls.
        unsigned int timerQueries[4] = {0, 0, 0, 0};
        bool timerPending[2] = {false, false};
        int timerSlot = 0;
        double lastGpuMs = -1.0;
        int updatesInWindow = 0;
        int updatesPerSecond = 0;
        double rateWindowStart = -1.0;
        bool hasDirect = false;
        bool hasAniso = false;
        glm::vec3 boundsMin = glm::vec3(0.0f);
        float extent = 0.0f;
        bool hasData = false;
        uint64_t staticSignature = 0;
        uint64_t dynamicSignature = 0;
        uint64_t lightSignature = 0;
        bool lightingPending = false;
        uint64_t updatedFrame = ~0ull;
        double lastPrimaryTime = 0.0;
        bool hasPrimaryFrame = false;
        double lastLightingTime = -1.0;
        glm::vec3 focus = glm::vec3(0.0f);   // camera of the view that drives the volume
        std::unordered_map<int, VoxelGIMotion> motion;
        std::vector<VoxelGIDraw> staticDraws;
        std::vector<VoxelGIDraw> dynamicDraws;
        std::vector<VoxelGILight> lights;
        unsigned int clearProgram = 0;
        unsigned int compactProgram = 0;
        unsigned int injectProgram = 0;
        unsigned int mipBaseProgram = 0;
        unsigned int mipVolumeProgram = 0;
        unsigned int bounceProgram = 0;
        bool programsTried = false;
        std::string programError;
        // Set by the GI bake while it drives the volume: invariable objects only, all static,
        // placed at center/extent at the given resolution, always a full rebuild.
        struct BakeOverride {
            bool active = false;
            glm::vec3 center = glm::vec3(0.0f);
            float extent = 0.0f;
            int resolution = 0;
            // Everything the bake voxelizes, gathered once; tiles pick what touches them.
            std::vector<VoxelGIDraw> draws;
            std::vector<glm::vec3> drawMin, drawMax;
            // Detail pass: the finished coarse volume around this one. Rays and cones that leave
            // the detail volume carry on in it.
            struct Outer {
                bool active = false;
                unsigned int albedo = 0, coarse = 0, aniso = 0;
                glm::vec3 boundsMin = glm::vec3(0.0f);
                float extent = 0.0f;
                int resolution = 0;
                int anisoLevels = 0;
            } outer;
            float reach = 0.0f;         // metres a gather cone covers, as in the coarse volume
            float bounceReach = 0.0f;
        } bake;
        unsigned int probeBakeProgram = 0;
        unsigned int detailInjectProgram = 0;   // the same shaders built with MODU_BAKE_DETAIL
        unsigned int detailBounceProgram = 0;
        unsigned int detailProbeProgram = 0;
        bool detailTried = false;
        bool probeBakeTried = false;
    };
    VoxelGIState voxelGI;
    // Baked GI (probe grid + baked reflection captures, see GIBakeFile.h). Runtime-safe:
    // sampled by frag.glsl on desktop GL and GLES alike; produced by RenderGIBake.cpp.
    struct BakedGIState {
        unsigned int gridTex = 0;       // RGBA16F 3D: (dims.x, dims.y, dims.z * slabs)
        glm::vec3 origin = glm::vec3(0.0f);
        float spacing = 0.5f;
        glm::ivec3 dims = glm::ivec3(0);
        bool hasDirect = false;
        bool valid = false;
        std::string loadedPath;         // giBakePath the texture came from ("" = installed in memory)
        std::string failedPath;         // last path that failed to load (not retried)
        bool installedFromMemory = false;
        uint64_t inputHash = 0;
        std::vector<GIBakeReflection> reflections;
        uint64_t reflectionRevision = 0; // bumped when reflections change, so targets re-upload
        size_t gpuBytes = 0;
        std::vector<int32_t> bakedLightIds;
        // Surface detail of Baked lights (GIBakeDetail); 0 when the bake has none.
        unsigned int detailIndexTex = 0, detailColorTex = 0, detailDirectionTex = 0;
        glm::vec3 detailOrigin = glm::vec3(0.0f);
        float detailTexel = 0.0f;
        glm::ivec3 detailGridDims = glm::ivec3(0);
        glm::ivec3 detailAtlasBricks = glm::ivec3(0);
    };
    BakedGIState bakedGI;
    std::string bakedGIError;
    void ensureBakedGI(const SkyboxSettings& settings);
    void releaseBakedGI();
    bool uploadBakedGI(const GIBakeData& data);
    bool beginBakedGrid(BakedGIState& state, const GIBakeData& data);   // storage + parameters
    // Uploads about `maxBytes` from slice `first` on and returns the next one: the probe grid's z
    // slices, then the surface detail's index and atlas slices. Done at bakedSliceCount().
    int uploadBakedSlices(BakedGIState& state, const GIBakeData& data, int first, size_t maxBytes);
    static int bakedSliceCount(const BakedGIState& state);
    static void deleteBakedTextures(BakedGIState& state);
    void releaseBakedState(BakedGIState& state);
    const GIBakeReflection* findBakedReflection(int objectId, int resolution) const;
    // Bake areas (BakeConfig components, RenderBakedGI.cpp): one probe grid per area and variant.
    // Each draw samples exactly one grid, so areas cost a texture bind, never extra shading.
    struct BakeAreaVariant {
        std::string path;
        int conditionObjectId = -1;
        size_t conditionIndex = 0;      // where that object was at the last scan
        BakedGIState state;
    };
    struct BakeArea {
        int configId = -1;
        bool keepVariantsLoaded = true;
        int wanted = -1;                // variant whose condition holds now
        int shown = -1;                 // variant being sampled; stays until `wanted` has loaded
        std::vector<BakeAreaVariant> variants;
    };
    struct BakeAreaLoad;                // one background read + sliced upload at a time
    std::vector<BakeArea> bakeAreas;
    std::shared_ptr<BakeAreaLoad> bakeAreaLoad;
    std::unordered_map<int, int> bakeAreaOwner;     // object id -> configId of its nearest BakeConfig parent
    std::unordered_set<int> bakeAreaLights;         // Baked lights stored in a shown area
    bool bakeAreasReady = false;
    int bakeAreaScanCountdown = 0;
    size_t bakeAreaScanSize = 0;
    const std::unordered_set<int>* bakeCaptureMembers = nullptr;    // probes being re-captured by an area bake
    void scanBakeAreas(const std::vector<SceneObject>& sceneObjects);
    void showBakeAreaVariant(BakeArea& area, int variant);
    void bindGIBakeOuter(unsigned int program);
    void refreshBakeAreaState();
    void stepBakeAreaLoad(bool finishNow);
    int bakeAreaAt(const glm::vec3& position) const;
    // configId of the area this object is lit by, -1 for the scene bake. Draws are only merged
    // when it matches.
    int bakeAreaFor(const SceneObject& obj) const;
    // Whether the object was a receiver of the surface detail layer. Everything else, moving
    // things included, takes Baked lights from the probe grid.
    bool usesBakedDetail(const SceneObject& obj) const { return bakedDetailLoaded && isBakedDetailReceiver(obj); }
    static bool isBakedDetailReceiver(const SceneObject& obj);
    void refreshBakedDetailLoaded();
    // Draws may only be merged when they sample the bake the same way.
    uint64_t bakeBatchKey(const SceneObject& obj) const {
        return static_cast<uint64_t>(bakeAreaFor(obj) + 1) * 2u + (usesBakedDetail(obj) ? 1u : 0u);
    }
    bool bakedDetailLoaded = false;                 // any shown bake has a detail layer
    const BakedGIState* bakedStateFor(int areaId) const;
    // Screen-space GI targets (RenderVoxelGI.cpp): pre-pass normal/depth and the traced
    // indirect light, both at the GI resolution of the view being rendered.
    struct GIScreenState {
        unsigned int geomFbo = 0;
        unsigned int geomTex = 0;     // rgba16f: normal xyz, linear depth w
        unsigned int depthRbo = 0;
        unsigned int giFbo = 0;
        unsigned int giTex = 0;       // rgba16f: indirect rgb, cone AO a
        int width = 0;
        int height = 0;
    };
    GIScreenState giScreen;
    // Non-blocking GPU timestamp span: three slots in flight, each read once the GPU
    // has finished it, so measuring never stalls the frame.
    struct GpuSpan {
        unsigned int queries[3][2] = {{0, 0}, {0, 0}, {0, 0}};
        bool pending[3] = {false, false, false};
        int writeSlot = 0;
        bool open = false;
        double ms = -1.0;
    };
    GpuSpan giPrepassSpan;
    GpuSpan giTraceSpan;
    GpuSpan primaryViewSpan;
    void gpuSpanBegin(GpuSpan& span);
    void gpuSpanEnd(GpuSpan& span);
    void gpuSpanRelease(GpuSpan& span);
    bool giScreenActiveThisPass = false;
    glm::vec4 giScreenViewport = glm::vec4(0.0f);
    glm::vec3 giScreenForward = glm::vec3(0.0f, 0.0f, -1.0f);
    std::string giPrepassVertPath = "Resources/Shaders/gi_prepass_vert.glsl";
    std::string giPrepassFragPath = "Resources/Shaders/gi_prepass_frag.glsl";
    std::string giScreenFragPath = "Resources/Shaders/gi_screen_frag.glsl";
    // Which view is rendering, for the GI: only the top-level camera of a primary view
    // (editor viewport, player, XR) updates the shared volume; previews sample it, and
    // drive it only when no primary view has rendered for a couple of frames. Mirror and
    // probe captures inside a view have other cameras and never drive it.
    bool giViewScopeActive = false;
    bool giPrimaryView = false;
    glm::vec3 giViewCameraPos = glm::vec3(0.0f);
    struct GiViewScope {
        Renderer& renderer;
        bool prevActive, prevPrimary;
        glm::vec3 prevPos;
        GiViewScope(Renderer& r, bool primary, const glm::vec3& cameraPos)
            : renderer(r), prevActive(r.giViewScopeActive), prevPrimary(r.giPrimaryView),
              prevPos(r.giViewCameraPos) {
            r.giViewScopeActive = true;
            r.giPrimaryView = primary;
            r.giViewCameraPos = cameraPos;
            r.beginMaterialSlotView();
        }
        ~GiViewScope() {
            renderer.giViewScopeActive = prevActive;
            renderer.giPrimaryView = prevPrimary;
            renderer.giViewCameraPos = prevPos;
        }
    };
    struct XREyePreview {
        RenderTarget target;
        unsigned int startQuery[2] = {0, 0};
        unsigned int endQuery[2] = {0, 0};
        bool pending[2] = {false, false};
        int writeSlot = 0;
        double lastGpuMs = -1.0;
    };
    XREyePreview xrEyePreview[2];
    // Bloom runs on a mip chain starting at half the post size: down[0..n) are the
    // filtered downsamples, up[i] combines down[i] with everything below it, and
    // up[0] (down[0] when n == 1) is what the composite samples. The viewport and
    // the other post callers keep separate chains so their sizes don't reallocate
    // each other every frame.
    static constexpr int kMaxBloomMips = 6;
    struct BloomChain {
        RenderTarget down[kMaxBloomMips];
        RenderTarget up[kMaxBloomMips];
    };
    BloomChain viewportBloomChain;
    BloomChain auxBloomChain;
    // GPU time of the post chain via glQueryCounter timestamps (GL_TIME_ELAPSED
    // can't nest inside the profiler's whole-frame query). Each slot holds the
    // start / after-bloom / end stamps of one applyPostProcessing call.
    struct PostGpuTimer {
        static constexpr int kSlots = 3;
        unsigned int queries[kSlots][3] = {};
        bool pending[kSlots] = {};
        int writeSlot = 0;
        bool recording = false;
        float totalMs = -1.0f;
        float bloomMs = -1.0f;
        float compositeMs = -1.0f;
    };
    PostGpuTimer viewportPostGpuTimer;
    PostGpuTimer auxPostGpuTimer;
    bool postFxSettingsOverrideActive = false;
    PostFXSettings postFxSettingsOverride;
    RenderTarget* postFxTargetOverride = nullptr;
    RenderTarget selectionMaskTarget;
    static constexpr int kMaxShadowMaps = 4;
    struct ShadowCubeMap {
        unsigned int fbo = 0;
        unsigned int depthCube = 0;
        int resolution = 0;
        uint64_t renderedFrame = UINT64_MAX, contentKey = 0;
        // Hash of everything the last render drew (light, casters, matrices, alpha inputs).
        // Only trusted while casterSignatureValid; re-creating the map clears it.
        uint64_t casterSignature = 0;
        bool casterSignatureValid = false;
        // Last frame any view used this map. Side views that skip shadows (mirrors,
        // texel-splat sprites) must not free maps the main view still needs.
        uint64_t lastUsedFrame = 0;
    };
    struct ShadowDirectionalMap {
        unsigned int fbo = 0;
        unsigned int depthTexture = 0;
        int resolution = 0;
        uint64_t renderedFrame = UINT64_MAX, contentKey = 0;
        uint64_t casterSignature = 0;
        bool casterSignatureValid = false;
        uint64_t lastUsedFrame = 0;
    };
    // One light's casters, gathered once so the signature and every cube face share the walk.
    struct ShadowCasterRef {
        uint32_t index = 0;
        Mesh* mesh = nullptr;
        glm::mat4 model{1.0f};
        // Cube faces whose frustum the caster's bounding sphere touches (bit per face).
        uint8_t faceMask = 0x3F;
        bool hasBounds = false;
        glm::vec3 boundsCenter{0.0f};
        float boundsRadius = 0.0f;
    };
    // Mirror reflections (MirrorV2 port, see updateMirrorTargets). Textures are pooled per
    // view: every mirror visible in the tree gets its own entry for the length of one view,
    // and entries of other sizes stay allocated for the other views drawn this frame.
    struct MirrorPoolEntry {
        RenderTarget target;
        RenderTarget post;         // post FX output, only allocated for mirrors that use it
        bool inUse = false;
        uint64_t lastUsedSerial = 0;
    };
    // What a mirror draws with in the current pass: per eye (0 = mono/left, 1 = right).
    struct MirrorBinding {
        unsigned int texture[2] = {0, 0};
        float blend[2] = {0.0f, 0.0f};
    };
    struct MirrorView;
    struct MirrorTreeContext;
    struct ReflectionCastTarget {
        unsigned int fbo = 0;
        unsigned int cube = 0;
        unsigned int depth = 0;
        int resolution = 0;
        bool hasCapture = false;
        // Highest mip level of cube (0 when it has no mip chain). Roughness picks
        // a level from this in frag.glsl.
        float maxLod = 0.0f;
        // Box projection (parallax-corrected lookups), refreshed every frame from the
        // component: world-space probe origin and axis-aligned influence box.
        glm::vec3 probePos = glm::vec3(0.0f);
        glm::vec3 boxMin = glm::vec3(0.0f);
        glm::vec3 boxMax = glm::vec3(0.0f);
        bool boxProjection = false;
        // Filled from the baked GI file instead of a live capture.
        bool fromBake = false;
        uint64_t bakeRevision = 0;
        // Frame of the last live capture. An EveryFrame probe is captured once per frame,
        // not once per view (editor scene view, game view, previews and mirrors).
        uint64_t capturedFrame = UINT64_MAX;
    };
    bool uploadBakedReflection(ReflectionCastTarget& target, const GIBakeReflection& baked);
    struct SkyboxReflectionTarget {
        unsigned int fbo = 0;
        unsigned int cube = 0;
        unsigned int depth = 0;
        int resolution = 0;
        float maxLod = 0.0f;
        uint64_t signature = 0;
        bool hasCapture = false;
        double lastCaptureSec = -1.0;
    };
    struct MaskDrawItem {
        const SceneObject* obj = nullptr;
        Mesh* mesh = nullptr;
        bool wantsGpuSkinning = false;
        bool doubleSided = false;
    };
    // One draw in renderSceneInternal. It used to be local to that function; it lives
    // here so the optimized path can keep its item buffers between frames.
    struct SceneRenderItem {
        const SceneObject* obj = nullptr;
        const StaticMergeBatch* staticBatch = nullptr;
        Mesh* mesh = nullptr;
        glm::mat4 model = glm::mat4(1.0f);
        glm::vec3 sortCenter = glm::vec3(0.0f);
        glm::vec3 depthSortCenter = glm::vec3(0.0f);
        const std::string* vertPath = nullptr;
        const std::string* fragPath = nullptr;
        MaterialProperties material = MaterialProperties{};
        const std::string* materialPath = nullptr;
        const std::string* albedoTexturePath = nullptr;
        const std::string* overlayTexturePath = nullptr;
        const std::string* normalMapPath = nullptr;
        const std::string* metallicRoughnessMapPath = nullptr;
        const std::string* metallicMapPath = nullptr;
        const std::string* roughnessMapPath = nullptr;
        const std::string* opacityMapPath = nullptr;
        const std::string* emissiveMapPath = nullptr;
        const std::string* occlusionMapPath = nullptr;
        const std::string* heightMapPath = nullptr;
        bool useOverlay = false;
        int boneLimit = 0;
        int availableBones = 0;
        bool wantsGpuSkinning = false;
        bool isUiCanvas3D = false;
        int uiSortingOrder = 0;
        bool requiresBlending = false;
        bool sortOpaque = false;
        bool unlit = false;
        bool doubleSided = false;
        // auxiliary foliage program this item draws with (0 = Standard, else the Rendering.cpp
        // ProjectModel value). vertPath/fragPath already point at that program's stages.
        uint8_t projectModel = 0;
        float cameraDepth = 0.0f;
        float cameraDistanceSq = 0.0f;
        uint64_t opaqueSortKey = 0;
        // Set only by the optimized path; the legacy path leaves the defaults.
        Shader* shader = nullptr;         // resolved once per shader pair per pass
        int instanceGroup = -1;
        bool instanceFollower = false;
        int multiDrawBatch = -1;          // >= 0: this item draws a whole multi-draw batch
        int bakeArea = -1;                // bakeAreaFor() of the object, -1 = scene bake
        bool bakeDetail = false;          // usesBakedDetail() of the object
        bool reflectionResolved = false;  // reflectionCube/Intensity already looked up
        unsigned int reflectionCube = 0;
        float reflectionIntensity = 0.0f;
        // >= 0: a leader item for an Instancer part. Its matrices live in
        // instancerState->viewBatches[instancerBatch]; the object is a (usually disabled) template.
        int instancerBatch = -1;
        // >= 0: a leader item for a Terrain object. Its chunk meshes live in
        // terrainState->viewPool/viewBatches[terrainBatch] and are drawn one by one.
        int terrainBatch = -1;
        // >= 0: a leader item that draws the grass / pond water of terrainState->viewBatches[n]
        // (RenderGrass.cpp). Generated entirely in the vertex shader; no mesh is drawn.
        int grassBatch = -1;
        int waterBatch = -1;
        int billboardBatch = -1;  // leader item for the impostor trees of terrainState->viewBatches[n] (RenderBillboards.cpp)
        bool oceanItem = false;   // leader item for the infinite ocean (RenderOcean.cpp)
    };
    // Everything behind Project Settings > Optimization: per-object caches, pass
    // buffers, multi-draw and GPU culling resources. RenderOptimizationInternal.h.
    struct InstancerState;
    std::unique_ptr<InstancerState> instancerState;   // Instancer component caches (lazy)
    struct TerrainState;                              // RenderTerrainInternal.h / RenderTerrain.cpp
    std::unique_ptr<TerrainState> terrainState;       // Terrain component GPU state (lazy)
    float worldFarPlane = 0.0f;
    World::OceanParams oceanParams;
    World::BillboardParams billboardParams;
    const std::vector<SceneObject>* streamedTerrain = nullptr;   // World::Streamer tiles (not part of the scene)
    struct InstanceState;
    std::unique_ptr<InstanceState> instanceState;
    struct StereoState;
    std::unique_ptr<StereoState> stereoState;
    void uploadStereoUniforms(Shader* program);
    struct OptimizationState;
    std::unique_ptr<OptimizationState> optState;
    RenderOptimizationSettings optimizationSettings;
    struct UiAtlasSlot {
        int contentWidth = 0;
        int contentHeight = 0;
        int x = 0;
        int y = 0;
        int clearX = 0;
        int clearY = 0;
        int clearWidth = 0;
        int clearHeight = 0;
    };
    struct UiAtlasTarget {
        RenderTarget target;
        int size = 0;
        int cursorX = 0;
        int cursorY = 0;
        int rowHeight = 0;
        std::unordered_map<int, UiAtlasSlot> slots;
    };
    Shader* shader = nullptr;
    Shader* defaultShader = nullptr;
    Shader* postShader = nullptr;
    Shader* aoShader = nullptr;
    Shader* aoBlurShader = nullptr;
    Shader* compositeShader = nullptr;
    Shader* bloomDownShader = nullptr;
    Shader* bloomUpShader = nullptr;
    Shader* volumetricShader = nullptr;
    Shader* ssrShader = nullptr;
    Shader* gbufferShader = nullptr;
    Shader* voxelizeShader = nullptr;
    Shader* shadowDepthShader = nullptr;
    Shader* directionalShadowDepthShader = nullptr;
    Texture* texture1 = nullptr;
    Texture* texture2 = nullptr;
    unsigned int debugWhiteTexture = 0;
    unsigned int missingMaterialFallbackTexture = 0;
    struct CachedTextureEntry {
        std::unique_ptr<Texture> texture;
        size_t approxBytes = 0;
        double lastUsedTime = 0.0;
        uint64_t lastUsedFrame = 0;
    };
    std::unordered_map<std::string, CachedTextureEntry> textureCacheBilinear;
    std::unordered_map<std::string, CachedTextureEntry> textureCachePoint;
    // Normal vectors need full channel precision. Keep their uploads separate
    // so a colour/preview request for the same file cannot reuse RGB565 data.
    std::unordered_map<std::string, CachedTextureEntry> normalTextureCacheBilinear;
    std::unordered_map<std::string, CachedTextureEntry> normalTextureCachePoint;
    std::unordered_map<std::string, double> missingTextureRetryAfter;
    // The first texture a view is missing starts decoding every other one it needs in parallel
    // (Textures/TexturePrefetch.h). Set while a view renders; null outside.
    struct TexturePrefetchView {
        const RenderableList* sceneObjects = nullptr;
        glm::mat4 viewProjection{1.0f};
        glm::vec3 cameraPosition{0.0f};
        glm::vec3 cameraUp{0.0f, 1.0f, 0.0f};
        bool queued = false;
    };
    TexturePrefetchView* texturePrefetchView = nullptr;
    std::unique_ptr<TexturePrefetcher> texturePrefetcher;
    uint64_t texturePrefetchFrame = 0;
    void queueVisibleTextures(TexturePrefetchView& view);
    std::unordered_map<std::string, std::string> textureLoadErrors;
    // GL_TEXTURE_2D_ARRAY textures for the auxiliary Bark Array model, keyed by the Unity
    // Texture2DArray .asset path. Evicted least-recently-used once over budget, but
    // never an array handed out this frame.
    struct CachedTextureArrayEntry {
        unsigned int id = 0;
        size_t approxBytes = 0;
        uint64_t lastUsedFrame = 0;
    };
    std::unordered_map<std::string, CachedTextureArrayEntry> textureArrayCache;
    std::unordered_map<std::string, double> textureArrayRetryAfter;
    size_t textureArrayUsageBytes = 0;
    static constexpr size_t kTextureArrayBudgetBytes = 192ull * 1024ull * 1024ull;
    // Returns the GL texture of the array at `path`, loading it on first use; 0 when it
    // cannot be loaded (retried after a delay, like getTexture).
    unsigned int getTextureArray(const std::string& path);
    void releaseTextureArrays();
    std::unordered_map<std::string, TextureFormatPolicy> textureFormatOverrides;
    std::string textureKeyRoot;
    struct ShaderEntry {
        std::unique_ptr<Shader> shader;
        fs::file_time_type vertTime;
        fs::file_time_type fragTime;
        fs::file_time_type geomTime;
        std::string vertPath;
        std::string fragPath;
        std::string geomPath;
        double nextReloadCheckTime = 0.0;
    };
    std::unordered_map<std::string, ShaderEntry> shaderCache;
    std::string defaultVertPath = "Resources/Shaders/vert.glsl";
    std::string skinnedVertPath = "Resources/Shaders/skinned_vert.glsl";
    std::string defaultFragPath = "Resources/Shaders/frag.glsl";
    std::string postVertPath = "Resources/Shaders/postfx_vert.glsl";
    std::string postFragPath = "Resources/Shaders/postfx_frag.glsl";
    std::string postCompositeFragPath = "Resources/Shaders/postfx_composite_frag.glsl";
    std::string postBloomDownFragPath = "Resources/Shaders/postfx_bloom_down_frag.glsl";
    std::string postBloomUpFragPath = "Resources/Shaders/postfx_bloom_up_frag.glsl";
    std::string selectionMaskVertPath = "Resources/Shaders/selection_mask_vert.glsl";
    std::string selectionMaskFragPath = "Resources/Shaders/selection_mask_frag.glsl";
    std::string wireframeFragPath = "Resources/Shaders/wireframe_frag.glsl";
    std::string selectionOutlineFragPath = "Resources/Shaders/selection_outline_frag.glsl";
    std::string shadowDepthVertPath = "Resources/Shaders/shadow_depth_vert.glsl";
    std::string shadowDepthFragPath = "Resources/Shaders/shadow_depth_frag.glsl";
    std::string directionalShadowDepthVertPath = "Resources/Shaders/shadow_directional_depth_vert.glsl";
    std::string directionalShadowDepthFragPath = "Resources/Shaders/shadow_directional_depth_frag.glsl";
    std::string volumetricFragPath = "Resources/Shaders/volumetric_frag.glsl";
    std::string volumetricBlurFragPath = "Resources/Shaders/volumetric_blur_frag.glsl";
    std::string ssrFragPath = "Resources/Shaders/ssr_frag.glsl";
    std::string gbufferFragPath = "Resources/Shaders/gbuffer_frag.glsl";
    std::string voxelizeVertPath = "Resources/Shaders/voxelize_vert.glsl";
    std::string voxelizeGeomPath = "Resources/Shaders/voxelize_geom.glsl";
    std::string voxelizeFragPath = "Resources/Shaders/voxelize_frag.glsl";
    bool autoReloadShaders = true;
    int maxRealtimeLights = 10;
    int shadowMapResolution = 512;
    glm::vec3 ambientColor = glm::vec3(0.2f, 0.2f, 0.2f);
    // 0 = flat ambient (legacy). 1 = sky-tinted hemisphere ambient when no environment cube is captured.
    float ambientHemisphere = 0.0f;
    int sceneLightBudget = 20;
    int directionalLightAllowance = 1;
    bool mainLightEnabled = true;
    bool mainLightShadows = true;
    bool additionalLightsEnabled = true;
    bool additionalLightsShadows = true;
    bool specularEnabled = true;
    bool missingMaterialPlaceholder = false;   // project Graphics > Missing Material Placeholder
    bool softShadowsAllowed = true;
    float shadowMaxDistance = 0.0f;
    RendererColorPrecision colorPrecision = RendererColorPrecision::Auto;
    TextureFormatPolicy defaultTextureFormatPolicy = TextureFormatPolicy::Auto;
    // Meshes deformed by blend shapes, one per object that has a non-zero weight. Rebuilt only
    // when the weights change; an ordinary mesh to every pass and shader.
    struct BlendShapeMesh {
        std::unique_ptr<Mesh> mesh;
        std::vector<float> vertices;             // deformed, before skinning
        std::vector<BlendShapeWeight> weights;   // what `vertices` was built from
        uint64_t sourceSerial = 0;
        uint64_t lastUsedFrame = 0;
        bool cpuSkinned = false;                 // the GPU copy holds a CPU-skinned pose
    };
    std::unordered_map<int, BlendShapeMesh> blendShapeMeshes;
    // Replaced mid-frame, when a draw list may still point at them; freed on the next frame.
    std::vector<std::unique_ptr<Mesh>> retiredBlendShapeMeshes;
    // The mesh a RenderType::Model object draws: the shared one, or its deformed copy.
    Mesh* modelMeshFor(const SceneObject& obj);
    void applyModelCpuSkinning(const SceneObject& obj);
    void collectBlendShapeMeshes();
    Mesh* cubeMesh = nullptr;
    Mesh* sphereMesh = nullptr;
    Mesh* capsuleMesh = nullptr;
    std::unordered_map<int, Mesh*> capsuleColliderMeshes;
    Mesh* capsuleColliderMesh(float radius, float cylinderHalfHeight);
    Mesh* planeMesh = nullptr;
    Mesh* torusMesh = nullptr;
    Skybox* skybox = nullptr;
    glm::vec2 sunScreenUv = glm::vec2(0.5f);
    bool sunOnScreen = false;
    unsigned int quadVAO = 0;
    unsigned int quadVBO = 0;
    // Particle System quads (RenderParticles.cpp): rebuilt each frame on the CPU and
    // streamed through one buffer; the index buffer only ever grows.
    // 2.5D Camera (RenderTexelSplat.cpp). Layers 0-5 and 6-11 are the two grid probes (current
    // and previous, swapped when the origin snaps), layers 12-17 the eye probe; each probe is
    // six cubemap faces holding colour and depth.
    struct TexelSplatState {
        unsigned int colorArray = 0;
        unsigned int depthArray = 0;
        unsigned int fbo = 0;
        unsigned int vao = 0;
        int resolution = 0;
        bool hdr = false;
        int gridSlot = 0;
        bool gridValid = false;
        bool previousValid = false;
        glm::vec3 gridOrigin = glm::vec3(0.0f);
        glm::vec3 previousOrigin = glm::vec3(0.0f);
        float gridSize = 0.0f;
        float transition = 1.0f; // 0 = all previous probe, 1 = all current probe
        double lastTime = -1.0;
        uint32_t framesSinceGridRender = 0;
        // Bit (probe * 6 + face) is set while that face holds a capture taken from the probe's
        // current origin. Only faces the camera can see are captured, so a face that turns into
        // view is captured on the spot instead of being drawn stale.
        uint32_t faceValid = 0;
    };
    TexelSplatState texelSplatState;
    // Which objects the current renderSceneInternal call draws while a 2.5D Camera isolates
    // 2.5D objects: the cubemap capture leaves them out, the final pass draws only them.
    enum class TexelSplatPass : uint8_t { None, Capture, Sprites };
    TexelSplatPass texelSplatPass = TexelSplatPass::None;
    bool texelSplatIsolating = false; // set for the whole 2.5D Camera frame; disables multi-draw batching
    bool texelSplatAllowsObject(const SceneObject& obj) const;
    unsigned int particleVAO = 0;
    unsigned int particleVBO = 0;
    unsigned int particleEBO = 0;
    size_t particleIndexQuads = 0;
    std::vector<float> particleVertexScratch;
    std::vector<uint32_t> particleOrderScratch;
    std::vector<float> particleDepthScratch;
    unsigned int displayTexture = 0;
    size_t textureCacheBudgetBytes = 384ull * 1024ull * 1024ull;
    size_t textureCacheUsageBytes = 0;
    // Bumped whenever a texture is loaded, fails, or leaves the cache, so answers
    // derived from texture contents (alpha blending) can be cached until it moves.
    uint64_t textureCacheGeneration = 0;
    WeatherDrive weatherDrive;
    float weatherTime = 0.0f;

    // -- 3D rain (RenderRain.cpp) --
    // Streaks and splashes are generated entirely in the vertex shaders from
    // gl_InstanceID/gl_VertexID, the camera position and a clock, so nothing is
    // uploaded per frame. The occlusion map is an orthographic depth render of
    // the scene from straight above the camera, refreshed only when the camera
    // has moved or a few frames have passed.
    static constexpr int kRainMaxLights = 8;
    struct RainState {
        unsigned int vao = 0;
        unsigned int occlusionFbo = 0;
        unsigned int occlusionDepth = 0;
        int occlusionResolution = 0;
        bool occlusionValid = false;
        glm::vec3 occlusionCenter = glm::vec3(0.0f);
        glm::mat4 occlusionMatrix = glm::mat4(1.0f);
        int occlusionAge = 0;
        const void* occlusionSceneData = nullptr;
        size_t occlusionSceneCount = 0;
        uint64_t clockFrame = ~0ull;
        double lastWallTime = -1.0;
        double clock = 0.0;
        glm::vec3 lastCameraPos = glm::vec3(0.0f);
        glm::vec3 cameraVelocity = glm::vec3(0.0f);
        bool haveLastCamera = false;
        // Filled by renderSceneInternal from its light list right before the pass.
        int lightCount = 0;
        glm::vec4 lightPosRange[kRainMaxLights];   // xyz position, w range (0 = infinite)
        glm::vec4 lightColorType[kRainMaxLights];  // rgb colour * intensity, w type (1 point, 2 spot)
        glm::vec4 lightDirCone[kRainMaxLights];    // xyz spot direction, w inner cos
        float lightOuterCos[kRainMaxLights] = {};
        glm::vec3 sunDirection = glm::vec3(0.0f, -1.0f, 0.0f); // direction light travels
        glm::vec3 sunColor = glm::vec3(0.0f);
    };
    RainState rainState;
    // Resolves an object to the mesh, model matrix and cull sphere the main pass would use;
    // supplied by renderSceneInternal (its helpers are local to Rendering.cpp).
    using RainMeshResolver = Mesh* (*)(void* context, const SceneObject& obj, glm::mat4& outModel,
                                       glm::vec3& outCenter, float& outRadius);
    // Rain-driven wetness, integrated once per frame in updateSurfaceWetness.
    float weatherWetness = 0.0f;
    float surfaceWetness = 0.0f;
    double surfaceWetnessLastSec = -1.0;
    void updateSurfaceWetness();
    SceneWindState sceneWind;

    bool warnedTextureCacheThrashing = false;
    bool warnedTextureCacheOverCommitted = false;

    unsigned int luminancePbo[2] = {0, 0};
    int luminancePboWriteIndex = 0;
    bool luminancePboPrimed = false;
    float adaptedLuminance = -1.0f;
    double lastAdaptationTime = 0.0;

    int shadowFilterQuality = 2;
    float shadowLodDistance = 30.0f;
    bool shadowContactHardening = true;
    uint64_t staticMergeSceneSignature = 0;
    uint64_t frameSerial = 0;
    uint64_t previewTargetUseSerial = 0;
    uint64_t lastStaticMergeCheckFrameSerial = std::numeric_limits<uint64_t>::max();
    std::unordered_map<int, ShadowCubeMap> shadowCubeMaps;
    std::unordered_map<int, ShadowDirectionalMap> shadowDirectionalMaps;
    // Per-light scratch lists, kept between frames so the shadow pass does not allocate.
    std::vector<ShadowCasterRef> shadowCasterScratch;
    std::vector<std::pair<uint32_t, Mesh*>> shadowCasterOptScratch;
    std::vector<MirrorPoolEntry> mirrorTexturePool;
    std::unordered_map<int, MirrorBinding> mirrorBindings;
    uint64_t mirrorUpdateSerial = 0;
    int mirrorBindingEye = 0;        // binding slot mono passes read
    int mirrorPassSkipId = -1;       // the mirror a reflection pass is looking through
    bool invertFrontFace = false;    // reflection passes flip triangle winding
    // Environment effects a mirror lets into its reflection (reflection passes skip them
    // otherwise). Only meaningful while active, i.e. inside renderMirrorLevel's scene draw.
    struct MirrorPassEnvironment {
        bool active = false;
        bool fog = true;
        bool particles = false;
        bool rain = false;
        bool volumetrics = false;
        bool gi = false;
    };
    MirrorPassEnvironment mirrorPassEnv;
    RenderTarget mirrorVolumetricTarget;      // mirrors' own, so the view's are not resized
    RenderTarget mirrorVolumetricBlurTarget;
    BloomChain mirrorBloomChain;
    BloomChain* postFxBloomChainOverride = nullptr;
    std::unordered_map<int, ReflectionCastTarget> reflectionCastTargets;
    SkyboxReflectionTarget skyboxReflectionTarget;
    std::unordered_map<int, RenderTarget> uiTargets;
    std::unordered_map<int, UiTargetInfo> uiTargetViews;
    std::unordered_map<uint64_t, UiAtlasTarget> uiTargetAtlases;
    int uiAtlasMaxSize = 4096;
    std::vector<std::array<glm::vec4, 6>> capturedSceneFrustums;
    // Parallel to capturedSceneFrustums: the camera and pixel size of each view.
    struct CapturedSceneView {
        glm::mat4 view{1.0f};
        glm::mat4 proj{1.0f};
        int width = 0;
        int height = 0;
    };
    std::vector<CapturedSceneView> capturedSceneViews;
    std::vector<StaticMergeBatch> staticMergeBatches;
    std::unordered_set<int> staticMergeSourceIds;
    RenderStats viewportStats;
    RenderStats previewStats;
    PostProcessStats viewportPostStats;
    PostProcessStats previewPostStats;
    bool reflectionCapturePass = false;
    const glm::mat4* sceneProjectionOverride = nullptr;
    const glm::mat4* sceneViewOverride = nullptr;
    const glm::mat4* skyProjectionOverride = nullptr; // un-clipped projection for the sky ray rebuild
    RenderStats* activeStats = nullptr;
    float selectionOutlineBlend = 0.0f;
    double selectionOutlineLastUpdateSec = 0.0;
    std::vector<int> selectionOutlineVisualIds;
    std::vector<int> selectionOutlinePrevIds;
    std::vector<int> selectionOutlineSourceScratch;
    std::vector<int> selectionOutlineInputScratch;
    std::unordered_set<int> selectionOutlineSelectedScratch;
    std::vector<MaskDrawItem> selectionOutlineCurrentDrawScratch;
    std::vector<MaskDrawItem> selectionOutlinePreviousDrawScratch;
    float selectionOutlineSwapBlend = 1.0f;

    void setupFBO();
    void ensureRenderTarget(RenderTarget& target, int w, int h);
    void ensureRenderTarget(RenderTarget& target, int w, int h, bool alpha);
    void ensureRenderTarget(RenderTarget& target, int w, int h, bool alpha, bool hdr);
    void ensureRenderTarget(RenderTarget& target, int w, int h, bool alpha, bool hdr, bool depth);
    void ensureRenderTarget(RenderTarget& target, int w, int h, const RenderTargetOptions& options);
    void releaseRenderTarget(RenderTarget& target);
    void ensureSurfaceTarget(int w, int h, unsigned int depthTexture);
    void releaseSurfaceTarget();
    bool ensureVoxelGI(int resolution, bool needDirect);
    void releaseVoxelGI();
    bool ensureVoxelGIPrograms();
    // Brings the GI volume up to date (at most once per frame) and binds it to
    // units 16 / 23. Returns whether surfaces should sample it this pass.
    bool updateVoxelGI(const Camera& camera, const RenderableList& sceneObjects,
                       const SkyboxSettings& settings, int viewWidth, int viewHeight,
                       const glm::mat4& viewProj);
    bool ensureGIScreenTargets(int width, int height);
    void releaseGIScreenTargets();
    bool voxelGIScreenSupported() const;
    // Traces the screen-space GI from the pre-pass in giScreen.geomTex into giScreen.giTex.
    void traceGIScreen(Shader* traceShader, const glm::mat4& viewProj, const glm::vec3& viewPos,
                       const glm::vec3& viewForward, const SkyboxSettings& settings);
    void voxelizeGIDraws(const std::vector<VoxelGIDraw>& draws, bool staticPass);
    bool voxelGIAnisotropicSupported() const;
public:
    struct VoxelGIStats {
        double gpuMs = -1.0;        // last measured update, -1 before the first
        int updatesPerSecond = 0;
        int resolution = 0;
        size_t vramBytes = 0;
        double prepassMs = -1.0;     // screen-space pre-pass, last primary view
        double traceMs = -1.0;       // screen-space cone trace
        double viewMs = -1.0;        // whole primary view (everything renderScene draws)
    };
    VoxelGIStats voxelGIStats() const {
        VoxelGIStats s;
        s.gpuMs = voxelGI.lastGpuMs;
        s.updatesPerSecond = voxelGI.updatesPerSecond;
        s.resolution = voxelGI.resolution;
        s.vramBytes = voxelGI.vramBytes;
        s.prepassMs = giPrepassSpan.ms;
        s.traceMs = giTraceSpan.ms;
        s.viewMs = primaryViewSpan.ms;
        return s;
    }
    bool voxelGIScreenSupportedPublic() const { return voxelGIScreenSupported(); }
    // Estimated video memory of the GI volume at a resolution, for the editor.
    static size_t estimateVoxelGIBytes(int resolution, bool withDirect);
private:
    void releaseReflectionCastTarget(ReflectionCastTarget& target);
    void releaseSkyboxReflectionTarget(SkyboxReflectionTarget& target);
    // Renders every mirror visible from the view (and, up to each mirror's recursion count,
    // the mirrors visible in those) and leaves mirrorBindings ready for the view's own pass.
    // eyeCount 2 prepares both eyes of a multiview pass (cameras/projections are arrays).
    void updateMirrorTargets(const Camera* cameras, const glm::mat4* projections, int eyeCount,
                             const std::vector<SceneObject>& sceneObjects, int width, int height,
                             float nearPlane, float farPlane);
    void updateMirrorTargets(const Camera& camera, const std::vector<SceneObject>& sceneObjects, int width, int height, float fovDeg, float nearPlane, float farPlane);
    void renderMirrorLevel(MirrorTreeContext& ctx, const MirrorView& view, int depth, int rootRecursions, int parentId);
    void releaseMirrorTargets();
    void applyFrontFace(bool ccw) const;
    void updateReflectionCastTargets(const std::vector<SceneObject>& sceneObjects, float nearPlane, float farPlane);
    void updateSkyboxReflectionTarget();
    void ensureQuad();
    void drawFullscreenQuad();
public:
    // Editor Play without a headset: draw ray lines and poke dots from the objects as placed.
    bool xrDesktopPreview = false;
private:
    // Every Particle System as camera-facing quads in the 3D scene: depth-tested against what
    // is already drawn, drawn after the scene's transparent surfaces. RenderParticles.cpp.
    void renderXRRayVisuals(const Camera& camera, const std::vector<SceneObject>& sceneObjects,
                            const glm::mat4& view, const glm::mat4& projection);
    void renderParticleSystems(const std::vector<SceneObject>& sceneObjects,
                               const glm::mat4& view, const glm::mat4& proj);
    void releaseParticleBuffers();
    // World-space rain and splashes for this view (RenderRain.cpp). No-op unless the
    // weather is raining and SkyboxSettings::weather.rain3D is on.
    void renderWeatherRain(const Camera& camera, const RenderableList& sceneObjects,
                           const glm::mat4& view, const glm::mat4& proj, int width, int height,
                           RainMeshResolver resolveMesh, void* resolveContext);
    void updateRainOcclusion(const glm::vec3& cameraPos, const RenderableList& sceneObjects,
                             RainMeshResolver resolveMesh, void* resolveContext);
    void releaseRainResources();
    void refreshTextureCacheBudget(bool force = false);
    void purgeTextureCacheIfNeeded();
    float updateEyeAdaptation(unsigned int sourceTexture, int width, int height,
                              const PostFXSettings& settings);
    void purgePreviewTargetsIfNeeded(int keepSlot);
    void rebuildStaticMergeBatches(const RenderableList& sceneObjects);
    // Models with several material slots, drawn as one object per slot (RenderMaterialSlots.cpp).
    // `refresh` re-reads the scene even when this view already did.
    struct MaterialSlotState;
    mutable std::shared_ptr<MaterialSlotState> materialSlotState;   // shared: complete only in its own file
    std::function<bool(const std::string&, SceneObject&)> materialSlotLoader;
    RenderableList renderables(const std::vector<SceneObject>& objects, bool refresh = false) const;
    void beginMaterialSlotView();
    void collectMaterialSlots();
    void resetStats(RenderStats& stats);
    void recordDrawCall();
    void recordMeshDraw();
    void recordFullscreenDraw();
    void clearHistory();
    void clearTarget(RenderTarget& target);
    void renderSceneInternal(const Camera& camera, const std::vector<SceneObject>& sceneObjects, int width, int height, bool unbindFramebuffer, float fovDeg, float nearPlane, float farPlane, bool drawMirrorObjects, bool drawSkybox);
    // renderSceneInternal, or the 2.5D Camera texel-splat path when the camera asks for it.
    void renderSceneView(const Camera& camera, const std::vector<SceneObject>& sceneObjects, int width, int height, bool unbindFramebuffer, float fovDeg, float nearPlane, float farPlane, bool drawMirrorObjects, bool drawSkybox);
    bool renderTexelSplatScene(const Camera& camera, const std::vector<SceneObject>& sceneObjects, int width, int height, bool unbindFramebuffer, float fovDeg, float nearPlane, float farPlane);
    bool ensureTexelSplatTargets(int resolution);
    void releaseTexelSplat();
    void renderWireframeOverlay(const Camera& camera,
                                const std::vector<SceneObject>& sceneObjects,
                                float fovDeg, float nearPlane, float farPlane,
                                bool shadedSurface);
    unsigned int applyPostProcessing(const Camera& camera, const std::vector<SceneObject>& sceneObjects, unsigned int sourceTexture, int width, int height, bool allowHistory,
                                     unsigned int depthTexture = 0, const glm::mat4* projection = nullptr,
                                     MotionHistory* motionHistory = nullptr);
    bool postFxPreserveAlpha = false;
    ResolvedPostFX gatherPostFX(const Camera& camera, const std::vector<SceneObject>& sceneObjects) const;
    unsigned int findFramebufferForTexture(unsigned int texture) const;
    void logPostFxDebug(const PostProcessStats& stats, bool allowHistory) const;
    unsigned int renderAmbientOcclusion(unsigned int depthTexture, int width, int height,
                                         const glm::mat4& projection, float radius);
    int ensureBloomChain(BloomChain& chain, int width, int height);
    unsigned int renderBloom(BloomChain& chain, unsigned int sourceTexture, int width, int height,
                             const PostFXSettings& settings, PostProcessStats& postStats);
    void releaseBloomChain(BloomChain& chain);
    int beginPostGpuTimer(PostGpuTimer& timer);
    void stampPostGpuTimer(PostGpuTimer& timer, int slot, int stamp);
    void releasePostGpuTimer(PostGpuTimer& timer);

public:
    // Out of line: optState's type is only complete in the renderer's own sources.
    Renderer();
    ~Renderer();

    void initialize();
    void releaseProjectResources();
    // Normal-map callers require full channel precision, regardless of colour
    // compression settings. Data and colour uploads have separate cache entries.
    Texture* getTexture(const std::string& path,
                        MaterialProperties::TextureFilter filter = MaterialProperties::TextureFilter::Bilinear,
                        bool preserveDataPrecision = false);
    unsigned int getDebugWhiteTextureId() const { return debugWhiteTexture; }
    void invalidateTexture(const std::string& path);
    std::string getTextureLoadError(const std::string& path) const;

    void setTextureFormatOverride(const std::string& path, TextureFormatPolicy policy);
    TextureFormatPolicy getTextureFormatOverride(const std::string& path) const;
    const std::unordered_map<std::string, TextureFormatPolicy>& getTextureFormatOverrides() const { return textureFormatOverrides; }
    void clearTextureFormatOverrides() { textureFormatOverrides.clear(); }
    void setTextureKeyRoot(const std::string& root) { textureKeyRoot = root; }
    std::string normalizeTextureKey(const std::string& path) const;
    Shader* getShader(const std::string& vert, const std::string& frag);
    Shader* getShader(const std::string& vert, const std::string& geom, const std::string& frag);
    bool forceReloadShader(const std::string& vert, const std::string& frag);
    void setAmbientColor(const glm::vec3& color) { ambientColor = color; }
    glm::vec3 getAmbientColor() const { return ambientColor; }
    void setAmbientHemisphere(float amount) { ambientHemisphere = std::clamp(amount, 0.0f, 1.0f); }
    float getAmbientHemisphere() const { return ambientHemisphere; }
    void setShadowMapResolution(int resolution) { shadowMapResolution = std::clamp(resolution, 128, 4096); }
    int getShadowMapResolution() const { return shadowMapResolution; }
    void setMaxRealtimeLights(int count) { maxRealtimeLights = std::clamp(count, 1, kRendererMaxRealtimeLights); }
    int getMaxRealtimeLights() const { return maxRealtimeLights; }
    void setSceneLightBudget(int budget, int directionalAllowance) {
        sceneLightBudget = std::max(1, budget);
        directionalLightAllowance = std::clamp(directionalAllowance, 1, 4);
    }
    int getSceneLightBudget() const { return sceneLightBudget; }
    int getDirectionalLightAllowance() const { return directionalLightAllowance; }
    void setMainLightEnabled(bool enabled) { mainLightEnabled = enabled; }
    bool isMainLightEnabled() const { return mainLightEnabled; }
    void setMainLightShadows(bool enabled) { mainLightShadows = enabled; }
    bool areMainLightShadowsEnabled() const { return mainLightShadows; }
    void setAdditionalLightsEnabled(bool enabled) { additionalLightsEnabled = enabled; }
    bool areAdditionalLightsEnabled() const { return additionalLightsEnabled; }
    void setAdditionalLightsShadows(bool enabled) { additionalLightsShadows = enabled; }
    bool areAdditionalLightShadowsEnabled() const { return additionalLightsShadows; }
    void setSpecularEnabled(bool enabled) { specularEnabled = enabled; }
    void setMissingMaterialPlaceholder(bool enabled) { missingMaterialPlaceholder = enabled; }
    bool isSpecularEnabled() const { return specularEnabled; }
    void setSoftShadowsAllowed(bool allowed) { softShadowsAllowed = allowed; }
    bool areSoftShadowsAllowed() const { return softShadowsAllowed; }
    void setShadowMaxDistance(float distance) { shadowMaxDistance = std::max(0.0f, distance); }
    float getShadowMaxDistance() const { return shadowMaxDistance; }
    void setColorPrecision(RendererColorPrecision precision);
    RendererColorPrecision getColorPrecision() const { return colorPrecision; }
    void setDefaultTextureFormatPolicy(TextureFormatPolicy policy);
    TextureFormatPolicy getDefaultTextureFormatPolicy() const { return defaultTextureFormatPolicy; }
    void setMaxTextureDimension(int maxDimension);
    // One source of truth for anything that reacts to rain (3D rain, surface wetness):
    // 0..1, already scaled by the weather mode and intensity; 0 when weather is off.
    float getRainIntensity() const { return weatherDrive.active ? weatherDrive.rainAmount : 0.0f; }
    // The weather clock (seconds, advanced by weather wind speed) the post rain uses.
    float getWeatherTime() const { return weatherTime; }
    const WeatherDrive& getWeatherDrive() const { return weatherDrive; }
    // True when rain is drawn in world space this frame (the screen-space streaks are skipped).
    bool isRain3DActive() const;
    void setWeatherDrive(const WeatherDrive& drive, float weatherTimeSeconds) {
        weatherDrive = drive;
        weatherTime = weatherTimeSeconds;
        updateSurfaceWetness();
    }
    // Wetness the lit shaders apply this frame: the scene override when set,
    // otherwise the level the weather has ramped surfaces to.
    float getSurfaceWetness() const { return surfaceWetness; }
    // Foliage wind, resolved once per frame by the engine before any view renders,
    // so every view, XR eye and shadow pass animates from the same time and value.
    void setSceneWind(const SceneWindState& wind) { sceneWind = wind; }
    const SceneWindState& getSceneWind() const { return sceneWind; }
    void setShadowQuality(int filterQuality, float lodDistance, bool contactHardening);
    void setShaderAutoReload(bool enabled) { autoReloadShaders = enabled; }
    bool isShaderAutoReloadEnabled() const { return autoReloadShaders; }
    void setOptimizationSettings(const RenderOptimizationSettings& settings);
    const RenderOptimizationSettings& getOptimizationSettings() const { return optimizationSettings; }
    RenderOptimizationSupport getOptimizationSupport() const;
    // Terrain tiles owned by the world streamer; drawn exactly like scene Terrain objects. nullptr = none.
    void setStreamedTerrain(const std::vector<SceneObject>* tiles) { streamedTerrain = tiles; }
    // Minimum far plane while a streamed world is active (the world draws out to its view distance).
    void setWorldFarPlane(float farPlane) { worldFarPlane = farPlane; gModuWorldFarPlane = farPlane; }
    void setOcean(const World::OceanParams& params) { oceanParams = params; }
    void setBillboards(const World::BillboardParams& params) { billboardParams = params; }
    float getWorldFarPlane() const { return worldFarPlane; }
    void resize(int w, int h);
    int getWidth() const { return currentWidth; }
    int getHeight() const { return currentHeight; }
    void setFrameSerial(uint64_t serial) {
        frameSerial = serial;
        collectBlendShapeMeshes();
        collectMaterialSlots();
        // Whatever the views did not ask for by now is not needed (a map its shader ignores).
        if (texturePrefetchFrame != 0 && serial > texturePrefetchFrame + 2) {
            texturePrefetchFrame = 0;
            texturePrefetcher->Clear();
        }
        refreshTextureCacheBudget();
        capturedSceneFrustums.clear();
        capturedSceneViews.clear();
    }
    // Reads a .mat into an object's material fields, for material slots after the first.
    void setMaterialSlotLoader(std::function<bool(const std::string&, SceneObject&)> loader) {
        materialSlotLoader = std::move(loader);
    }
    // Offers every slot material in use to `update` (path, look); true = it changed.
    void updateSlotMaterials(const std::function<bool(const std::string&, SceneObject&)>& update);
    void reloadSlotMaterials();
    bool hasCapturedSceneFrustums() const { return !capturedSceneFrustums.empty(); }
    bool isObjectVisibleInCapturedFrustums(const SceneObject& obj, float radiusMargin = 1.0f) const;
    // Largest face-on size, in pixels, of a sprite-quad object across this
    // frame's scene views (oblique views over-estimate, never under). False when
    // no view saw it. outUnbounded when a view sits too close to measure.
    bool measureObjectScreenSizePx(const SceneObject& obj, glm::vec2& outSizePx,
                                   bool& outUnbounded) const;

    void beginRender(const glm::mat4& view, const glm::mat4& proj, const glm::vec3& cameraPos);
    void renderSkybox(const glm::mat4& view, const glm::mat4& proj);
    void renderObject(const SceneObject& obj);
    void renderScene(const Camera& camera, const std::vector<SceneObject>& sceneObjects, int selectedId = -1, float fovDeg = FOV, float nearPlane = NEAR_PLANE, float farPlane = FAR_PLANE, bool drawColliders = false, const std::vector<int>* selectedIds = nullptr, SceneRenderMode renderMode = SceneRenderMode::Normal, bool applyPostFX = true);
    void renderSelectionOutline(const Camera& camera, const std::vector<SceneObject>& sceneObjects, const std::vector<int>& selectedIds, float fovDeg, float nearPlane, float farPlane);
    static bool getObjectLocalBounds(const SceneObject& object, glm::vec3& center, glm::vec3& extents);
    // colorOverride: null keeps the editor's selection colour (ModuNet tints collaborators' selections).
    void renderSelectionOutlinePass(const Camera& camera, const std::vector<SceneObject>& objects,
        const std::vector<int>& ids, const glm::mat4& projection, unsigned int targetFramebuffer,
        int width, int height, float nearPlane, float radiusPx, float opacity, bool animateSelection,
        unsigned int depthFramebuffer, const glm::vec3* colorOverride = nullptr);
#if !MODULARITY_RUNTIME_ONLY
    void renderSelectionOutlineToTarget(const Camera& camera, const std::vector<SceneObject>& objects,
        const std::vector<int>& ids, const glm::mat4& projection, unsigned int targetFramebuffer,
        int width, int height, float nearPlane, float radiusPx = 2.7f,
        float opacity = .95f, bool animateSelection = true);
#endif
    unsigned int renderScenePreview(const Camera& camera, const std::vector<SceneObject>& sceneObjects, int width, int height, float fovDeg, float nearPlane, float farPlane, bool applyPostFX = false, int previewSlot = 0, bool transparentBackground = false);
    // The image the last renderScenePreview left in this slot, 0 when there is none of this size.
    // Lets a panel show a view again without rendering it.
    unsigned int reusePreview(int previewSlot, int width, int height);
    void renderSceneToTarget(const Camera& camera,
                             const std::vector<SceneObject>& sceneObjects,
                             unsigned int targetFramebuffer,
                             int width, int height,
                             const glm::mat4& projection,
                             float nearPlane, float farPlane,
                             bool clearTarget = true);
    void renderSceneToTarget(const Camera& camera,
                             const std::vector<SceneObject>& sceneObjects,
                             unsigned int targetFramebuffer,
                             int width, int height,
                             const glm::mat4& projection,
                             float nearPlane, float farPlane,
                             bool clearTarget, bool applyPostFX, int temporalView = -1);
    void renderCollisionOverlay(const Camera& camera, const std::vector<SceneObject>& sceneObjects, int width, int height, float fovDeg, float nearPlane, float farPlane, const std::vector<int>* previewIds = nullptr);
#if !MODULARITY_RUNTIME_ONLY
    // ModuNet collaborator avatars. The editor fills this right before rendering the scene
    // view and clears it straight after, so the game view and the player never draw them.
    struct PresenceAvatarDraw {
        glm::mat4 model = glm::mat4(1.0f);
        glm::vec3 color = glm::vec3(1.0f);
        const std::vector<int>* meshIndices = nullptr;  // ModelLoader meshes; owned by the editor
    };
    std::vector<PresenceAvatarDraw> presenceAvatars;
    // Collaborators' selections, outlined in their colour. Same lifetime as presenceAvatars.
    struct PresenceSelectionDraw {
        std::vector<int> ids;
        glm::vec3 color = glm::vec3(1.0f);
    };
    std::vector<PresenceSelectionDraw> presenceSelections;
    size_t presenceSelectionCount = 0;  // entries of presenceSelections in use (keeps their buffers)
    void renderPresenceAvatars(const Camera& camera, int width, int height, float fovDeg, float nearPlane, float farPlane);
#endif
    void endRender();
    // Both cameras use their runtime's asymmetric projection. Returns false when
    // multiview is unavailable, so the caller can render the same targets per eye.
    bool renderStereoSceneToTargets(const Camera* eyes,
                                   const std::vector<SceneObject>& sceneObjects,
                                   const unsigned int* targetFramebuffers,
                                   int width, int height, const glm::mat4* projections,
                                   float nearPlane, float farPlane);
    PostFXSettings resolvePostFXSettings(const Camera& camera, const std::vector<SceneObject>& sceneObjects) const;
    unsigned int postProcessTexture(const Camera& camera, const std::vector<SceneObject>& sceneObjects, unsigned int sourceTexture, int width, int height, bool allowHistory = false);
    bool postProcessFramebufferRegion(const Camera& camera,
                                      const std::vector<SceneObject>& sceneObjects,
                                      int x, int y, int width, int height,
                                      bool allowHistory = false);

    struct PostFX2DScope {
        bool active = false;
        PostFX2DScopeMode mode = PostFX2DScopeMode::AtOrBelow;
        int minOrder = 0;
        int maxOrder = 0;
    };
    PostFX2DScope resolvePostFX2DScope(const Camera& camera,
                                       const std::vector<SceneObject>& sceneObjects) const;

    bool beginBandPostFxRegion(int x, int y, int width, int height,
                               int framebufferWidth, int framebufferHeight);
    bool endBandPostFxRegion(const Camera& camera,
                             const std::vector<SceneObject>& sceneObjects,
                             bool allowHistory = false);
    bool isBandPostFxRegionActive() const { return bandRegionActive; }

    Skybox* getSkybox() { return skybox; }
    unsigned int getViewportTexture() const { return displayTexture ? displayTexture : viewportTexture; }
    unsigned int getSceneDepthTexture() const { return sceneDepthTexture; }
    bool giSupported() const;
    // Baked GI: the Environment panel's Bake button. Slice C consumes the flag at a safe point
    // at the start of the next frame's scene render. giBakeStatusText is shown in the panel.
    void requestGIBake() { giBakeRequested = true; }
    bool giBakeRequested = false;
    bool giBakeRunning = false;     // set by the bake while it drives the voxel volume
    std::string giBakeStatusText;
    // True when the material pass samples the baked probe grid instead of the live voxel GI.
    bool bakedGIActive(const SkyboxSettings& settings) const {
        return settings.giBakedEnabled && ((bakedGI.valid && bakedGI.gridTex != 0) || bakeAreasReady);
    }
    // Install freshly baked data (editor bake) without a file round trip; it stays active
    // until giBakePath changes.
    bool installBakedGI(const GIBakeData& data, const std::string& path);
    // Once per frame, before rendering: follows the scene's BakeConfig components, picks each
    // area's variant from what is enabled and streams grids in.
    void updateBakeAreas(const std::vector<SceneObject>& sceneObjects);
    // Re-reads the scene's areas and returns the objects owned by `configId` (editor bake).
    std::unordered_set<int> bakeAreaMembers(const std::vector<SceneObject>& sceneObjects, int configId);
    void rescanBakeAreas() { bakeAreaScanCountdown = 0; }
    size_t bakeAreaCount() const { return bakeAreas.size(); }
    bool installBakeArea(int configId, int variant, const GIBakeData& data, const std::string& path);
    struct BakeAreaInfo { bool valid = false; bool shown = false; bool failed = false;
                          glm::ivec3 dims = glm::ivec3(0); float spacing = 0.0f; size_t gpuBytes = 0;
                          uint64_t inputHash = 0; };
    BakeAreaInfo bakeAreaInfo(int configId, int variant) const;
    // Editor bake (RenderGIBake.cpp, desktop GL 4.3 only): fills the probe grid of `out` from the
    // invariable objects, using the voxel cone tracer. Returns false with `status` explaining.
    struct GIBakeScope {
        int configId = -1;                              // BakeConfig object, -1 = whole scene
        const std::unordered_set<int>* members = nullptr; // objects of the area, null = whole scene
        bool includeSurroundings = true;                // others still block, bounce and emit light
        // Called between tiles with 0..1; return false to cancel the bake.
        std::function<bool(float)> progress;
    };
    bool bakeGI(const std::vector<SceneObject>& sceneObjects, const SkyboxSettings& settings,
                GIBakeData& out, std::string& status, const GIBakeScope* scope = nullptr);
    // Recaptures every enabled ReflectionCast with the installed bake active and reads the
    // cubes back into `out`.
    // Hash of everything the bake depends on (invariable geometry, Mixed/Baked lights, bake
    // settings); a loaded bake whose stored hash differs is stale. Editor only.
    uint64_t giBakeInputHash(const std::vector<SceneObject>& sceneObjects, const SkyboxSettings& settings,
                             const GIBakeScope* scope = nullptr) const;
    bool bakeGIReflections(const std::vector<SceneObject>& sceneObjects, float nearPlane, float farPlane,
                           std::vector<GIBakeReflection>& out, std::string& status,
                           const std::unordered_set<int>* members = nullptr);
    struct BakedGIInfo { bool valid = false; glm::ivec3 dims = glm::ivec3(0); float spacing = 0.0f;
                         bool hasDirect = false; size_t gpuBytes = 0; size_t reflections = 0;
                         uint64_t inputHash = 0; std::string error; };
    BakedGIInfo bakedGIInfo() const;
    std::string giUnsupportedReason() const;
    unsigned int getRawViewportTexture() const { return viewportTexture; }
    const RenderStats& getLastViewportStats() const { return viewportStats; }
    const RenderStats& getLastPreviewStats() const { return previewStats; }
    const PostProcessStats& getLastViewportPostStats() const { return viewportPostStats; }
    const PostProcessStats& getLastPreviewPostStats() const { return previewPostStats; }
    uint64_t getTextureCacheUsageBytes() const { return static_cast<uint64_t>(textureCacheUsageBytes); }
    uint64_t getTextureCacheBudgetBytes() const { return static_cast<uint64_t>(textureCacheBudgetBytes); }
    size_t getTextureCacheCount() const {
        return textureCacheBilinear.size() + textureCachePoint.size() +
               normalTextureCacheBilinear.size() + normalTextureCachePoint.size();
    }
    size_t getShaderCacheCount() const { return shaderCache.size(); }
    size_t getExtraPreviewTargetCount() const { return extraPreviewTargets.size(); }
    size_t getReflectionCastTargetCount() const { return reflectionCastTargets.size(); }

    struct XREyePreviewResult {
        unsigned int texture = 0;
        double gpuMs = -1.0;
        RenderStats stats;
    };
    XREyePreviewResult renderXREyePreview(const Camera& camera,
                                          const std::vector<SceneObject>& sceneObjects,
                                          int eyeIndex, int width, int height,
                                          const glm::mat4& projection,
                                          float nearPlane, float farPlane);
    void releaseXREyePreviews();

    UiTargetInfo ensureUiTarget(int id,
                                int width,
                                int height,
                                int layer,
                                MaterialProperties::TextureFilter filter,
                                bool allowAtlas);
    UiTargetInfo getUiTargetInfo(int id) const;
    void markUiTargetRendered(int id);
    void cleanupUiTargets(const std::unordered_set<int>& active);
};
