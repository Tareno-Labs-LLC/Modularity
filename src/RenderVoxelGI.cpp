// Voxel cone traced global illumination, after jose-villegas/VCTRenderer
// ("Deferred Voxel Shading for Real-Time Global Illumination", MIT).
//
// Per update (at most once per frame, and only when something changed):
//   1. Voxelize   voxelize_{vert,geom,frag}.glsl - conservative raster of opaque meshes into
//                 albedo / normal / emission grids (atomic RGBA8 running averages). Static
//                 geometry is voxelized only when it changes and its voxels are flagged;
//                 moving objects are cleared (gi_clear_comp) and re-stamped on their own.
//   2. Inject     gi_inject_comp.glsl - direct light per voxel: shadow maps where a light
//                 has one, a voxel-grid march where it does not. Writes the radiance volume.
//   3. Mips       gi_mip_base_comp / gi_mip_volume_comp - six-direction anisotropic mips,
//                 packed side by side in one 3D texture.
//   4. Bounce     gi_bounce_comp.glsl - each voxel gathers the previous bounce from the
//                 mips (once per extra bounce), then the mips are rebuilt.
// frag.glsl then traces six cones per lit fragment for indirect diffuse + AO.
//
// What the previous implementation got wrong, and why this one is shaped as it is:
//   * It voxelized the per-view culled draw list, so the volume only held what the first
//     view of the frame could see, and it only rebuilt when an object moved - moving the
//     camera left a volume captured from somewhere else. Voxelization here walks the scene,
//     not a view.
//   * Its bounds were refitted from every object's position (the player included) each
//     rebuild, so walking around rescaled and re-centred the volume. Fit Scene now uses the
//     static objects' world bounds only, snapped to the voxel grid.
//   * Any motion re-rasterized the whole scene once per bounce; now motion costs a
//     dynamic re-stamp plus compute passes, throttled by giUpdateRate.

#include "Rendering.h"
#include "RenderVoxelGIInternal.h"
#include "RenderOptimizationInternal.h"
#include "Camera.h"
#include "Profiler.h"
#include "HardwareProfile.h"
#include "../include/Platform/AssetSource.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <sstream>

namespace {

constexpr const char* kGiClearPath = "Resources/Shaders/gi_clear_comp.glsl";
constexpr const char* kGiCompactPath = "Resources/Shaders/gi_compact_comp.glsl";
constexpr const char* kGiInjectPath = "Resources/Shaders/gi_inject_comp.glsl";
constexpr const char* kGiMipBasePath = "Resources/Shaders/gi_mip_base_comp.glsl";
constexpr const char* kGiMipVolumePath = "Resources/Shaders/gi_mip_volume_comp.glsl";
constexpr const char* kGiBouncePath = "Resources/Shaders/gi_bounce_comp.glsl";

constexpr int kRadianceUnit = 16;
constexpr int kAnisoUnit = 23;
// An object counts as moving for this many frames after its transform or material last
// changed. Long enough that a gizmo drag does not bounce between the static and dynamic
// sets every frame; each transition costs one static re-voxelization.
constexpr uint64_t kSettleFrames = 45;
constexpr uint64_t kMotionPruneFrames = 600;
constexpr int kBrickSize = 16;        // must match gi_inject_comp.glsl's brickSize uniform
constexpr int kMaxGiLights = 32;
constexpr GLuint kListGroupSize = 64;

// std430 mirror of gi_inject_comp.glsl's GiLight.
struct GpuGiLight {
    float posRange[4];
    float dirType[4];
    float colorIntensity[4];
    float params[4];
    int32_t shadow[4];
    float shadowMatrix[16];
};
static_assert(sizeof(GpuGiLight) == 144, "GpuGiLight must match the std430 layout");

#if !MODULARITY_OPENGL_ES
std::string ReadGiShaderText(const char* path) {
    std::vector<uint8_t> bytes = Modularity::Platform::GetAssetSource().ReadAll(path);
    if (!bytes.empty()) return std::string(bytes.begin(), bytes.end());
    std::ifstream file(path, std::ios::binary);
    if (!file) return std::string();
    std::stringstream stream;
    stream << file.rdbuf();
    return stream.str();
}

GLuint CompileGiComputeProgram(const char* path, std::string& error, const char* define = nullptr) {
    std::string source = ReadGiShaderText(path);
    if (source.empty()) {
        error = std::string(path) + " was not found";
        return 0;
    }
    if (define) {
        const size_t line = source.find("#version");
        const size_t end = line == std::string::npos ? std::string::npos : source.find('\n', line);
        if (end != std::string::npos) source.insert(end + 1, std::string("#define ") + define + " 1\n");
    }
    GLuint stage = glCreateShader(GL_COMPUTE_SHADER);
    const char* text = source.c_str();
    glShaderSource(stage, 1, &text, nullptr);
    glCompileShader(stage);
    GLint ok = 0;
    glGetShaderiv(stage, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[4096] = {};
        glGetShaderInfoLog(stage, sizeof(log), nullptr, log);
        error = std::string(path) + ": " + log;
        glDeleteShader(stage);
        return 0;
    }
    GLuint program = glCreateProgram();
    glAttachShader(program, stage);
    glLinkProgram(program);
    glDeleteShader(stage);
    glGetProgramiv(program, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[4096] = {};
        glGetProgramInfoLog(program, sizeof(log), nullptr, log);
        error = std::string(path) + " (link): " + log;
        glDeleteProgram(program);
        return 0;
    }
    return program;
}

inline void SetInt(GLuint program, const char* name, int value) {
    const GLint loc = glGetUniformLocation(program, name);
    if (loc >= 0) glUniform1i(loc, value);
}
inline void SetFloat(GLuint program, const char* name, float value) {
    const GLint loc = glGetUniformLocation(program, name);
    if (loc >= 0) glUniform1f(loc, value);
}
inline void SetVec3(GLuint program, const char* name, const glm::vec3& value) {
    const GLint loc = glGetUniformLocation(program, name);
    if (loc >= 0) glUniform3f(loc, value.x, value.y, value.z);
}
inline void SetMat4(GLuint program, const char* name, const glm::mat4& value) {
    const GLint loc = glGetUniformLocation(program, name);
    if (loc >= 0) glUniformMatrix4fv(loc, 1, GL_FALSE, &value[0][0]);
}

inline GLuint DispatchGroups(int size) {
    return static_cast<GLuint>(std::max(1, (size + 7) / 8));
}

// Multiples of 32: the atlas starts at res/2 and halves while that stays a whole
// number, so 32-multiples always give at least five mip levels with the six faces
// aligned at every one of them.
int NormalizeGiResolution(int value) {
    value = std::clamp(value, 32, 512);
    return std::clamp(((value + 16) / 32) * 32, 32, 512);
}

int AnisoLevelCount(int baseDim) {
    int levels = 1;
    while (baseDim > 1 && (baseDim % 2) == 0) {
        baseDim /= 2;
        ++levels;
    }
    return levels;
}

// Frustum planes (normalized, pointing inward) from a view-projection matrix.
void ExtractFrustumPlanes(const glm::mat4& m, glm::vec4 planes[6]) {
    const glm::vec4 row0(m[0][0], m[1][0], m[2][0], m[3][0]);
    const glm::vec4 row1(m[0][1], m[1][1], m[2][1], m[3][1]);
    const glm::vec4 row2(m[0][2], m[1][2], m[2][2], m[3][2]);
    const glm::vec4 row3(m[0][3], m[1][3], m[2][3], m[3][3]);
    planes[0] = row3 + row0;
    planes[1] = row3 - row0;
    planes[2] = row3 + row1;
    planes[3] = row3 - row1;
    planes[4] = row3 + row2;
    planes[5] = row3 - row2;
    for (int i = 0; i < 6; ++i) {
        const float len = glm::length(glm::vec3(planes[i]));
        if (len > 1e-6f) planes[i] /= len;
    }
}

bool AabbInFrustum(const glm::vec4 planes[6], const glm::vec3& lo, const glm::vec3& hi) {
    for (int i = 0; i < 6; ++i) {
        const glm::vec3 n(planes[i]);
        const glm::vec3 positive(n.x >= 0.0f ? hi.x : lo.x, n.y >= 0.0f ? hi.y : lo.y,
                                 n.z >= 0.0f ? hi.z : lo.z);
        if (glm::dot(n, positive) + planes[i].w < 0.0f) return false;
    }
    return true;
}

bool IsUnlitShaderPath(const std::string& path) {
    return path.find("unlit") != std::string::npos;
}
#endif

} // namespace

bool Renderer::voxelGIAnisotropicSupported() const {
#if MODULARITY_OPENGL_ES
    return false;
#else
    return Modularity::HardwareProfile::Static().maxTextureImageUnits > kAnisoUnit;
#endif
}

bool Renderer::ensureVoxelGIPrograms() {
#if MODULARITY_OPENGL_ES
    return false;
#else
    VoxelGIState& gi = voxelGI;
    if (gi.programsTried) {
        return gi.clearProgram && gi.compactProgram && gi.injectProgram && gi.mipBaseProgram &&
               gi.mipVolumeProgram && gi.bounceProgram;
    }
    gi.programsTried = true;
    std::string error;
    gi.clearProgram = CompileGiComputeProgram(kGiClearPath, error);
    if (gi.clearProgram) gi.compactProgram = CompileGiComputeProgram(kGiCompactPath, error);
    if (gi.compactProgram) gi.injectProgram = CompileGiComputeProgram(kGiInjectPath, error);
    if (gi.injectProgram) gi.mipBaseProgram = CompileGiComputeProgram(kGiMipBasePath, error);
    if (gi.mipBaseProgram) gi.mipVolumeProgram = CompileGiComputeProgram(kGiMipVolumePath, error);
    if (gi.mipVolumeProgram) gi.bounceProgram = CompileGiComputeProgram(kGiBouncePath, error);
    if (!gi.bounceProgram) {
        gi.programError = error;
        std::cerr << "Voxel GI shaders failed to build: " << error << "\n";
        return false;
    }
    return true;
#endif
}

size_t Renderer::estimateVoxelGIBytes(int resolution, bool withDirect) {
#if MODULARITY_OPENGL_ES
    (void)resolution; (void)withDirect;
    return 0;
#else
    const int res = NormalizeGiResolution(resolution);
    const size_t voxels = static_cast<size_t>(res) * res * res;
    size_t bytes = voxels * (4 * 3 + 1 + 8);          // albedo, normal, emission, flags, radiance
    if (withDirect) bytes += voxels * 8;
    const size_t half = static_cast<size_t>(res / 2);
    bytes += static_cast<size_t>(6 * half * half * half * 8 * 8 / 7);   // atlas + mips (x8/7)
    bytes += voxels / 4 * 4;                           // occupied-voxel list
    return bytes;
#endif
}

bool Renderer::ensureVoxelGI(int resolution, bool needDirect) {
#if MODULARITY_OPENGL_ES
    (void)resolution; (void)needDirect;
    return false;
#else
    VoxelGIState& gi = voxelGI;
    // Power of two: the anisotropic atlas halves exactly at every level, which is what keeps
    // its six faces aligned all the way down the chain.
    resolution = NormalizeGiResolution(resolution);
    const bool aniso = voxelGIAnisotropicSupported();
    if (gi.albedo != 0 && gi.resolution == resolution && gi.hasDirect == needDirect &&
        gi.hasAniso == aniso) {
        return true;
    }
    releaseVoxelGI();

    auto make3D = [](GLenum format, int w, int h, int d, int levels, bool filtered) -> GLuint {
        GLuint tex = 0;
        glGenTextures(1, &tex);
        glBindTexture(GL_TEXTURE_3D, tex);
        glTexStorage3D(GL_TEXTURE_3D, levels, format, w, h, d);
        const GLint minFilter = !filtered ? GL_NEAREST : (levels > 1 ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR);
        glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MIN_FILTER, minFilter);
        glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MAG_FILTER, filtered ? GL_LINEAR : GL_NEAREST);
        glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_R, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MAX_LEVEL, levels - 1);
        return tex;
    };

    int fullLevels = 1;
    for (int r = resolution; r > 1; r >>= 1) ++fullLevels;

    while (glGetError() != GL_NO_ERROR) {}
    gi.albedo = make3D(GL_R32UI, resolution, resolution, resolution, 1, false);
    gi.normal = make3D(GL_R32UI, resolution, resolution, resolution, 1, false);
    gi.emission = make3D(GL_R32UI, resolution, resolution, resolution, 1, false);
    gi.flags = make3D(GL_R8UI, resolution, resolution, resolution, 1, false);
    // Without the atlas the cones read the radiance volume's own (isotropic) mips.
    gi.radiance = make3D(GL_RGBA16F, resolution, resolution, resolution, aniso ? 1 : fullLevels, true);
    if (needDirect) {
        gi.direct = make3D(GL_RGBA16F, resolution, resolution, resolution, 1, true);
    }
    if (aniso) {
        const int dim = resolution / 2;
        const int levels = AnisoLevelCount(dim);
        gi.aniso = make3D(GL_RGBA16F, dim * 6, dim, dim, levels, true);
        gi.anisoLevels = levels;
    }
    gi.coarseResolution = (resolution + 3) / 4;
    gi.coarse = make3D(GL_R8UI, gi.coarseResolution, gi.coarseResolution, gi.coarseResolution, 1, false);
    gi.bricksPerAxis = (resolution + kBrickSize - 1) / kBrickSize;
    gi.brickLights = make3D(GL_R32UI, gi.bricksPerAxis, gi.bricksPerAxis, gi.bricksPerAxis, 1, false);
    glBindTexture(GL_TEXTURE_3D, 0);

    // Room for a quarter of the volume to be occupied, far more than real scenes reach
    // (they sit at a few percent); voxels past it are simply left unlit.
    const size_t voxelCount = static_cast<size_t>(resolution) * resolution * resolution;
    gi.listCapacity = static_cast<unsigned int>(voxelCount / 4 + 64);
    glGenBuffers(1, &gi.voxelList);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gi.voxelList);
    glBufferData(GL_SHADER_STORAGE_BUFFER,
                 static_cast<GLsizeiptr>(16 + static_cast<size_t>(gi.listCapacity) * 4), nullptr,
                 GL_DYNAMIC_COPY);
    // Moving objects are small next to the level; a 32nd of the volume is plenty.
    gi.dynamicCapacity = static_cast<unsigned int>(voxelCount / 32 + 4096);
    glGenBuffers(1, &gi.dynamicList);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gi.dynamicList);
    glBufferData(GL_SHADER_STORAGE_BUFFER,
                 static_cast<GLsizeiptr>(16 + static_cast<size_t>(gi.dynamicCapacity) * 4), nullptr,
                 GL_DYNAMIC_COPY);
    glGenBuffers(1, &gi.lightBuffer);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gi.lightBuffer);
    glBufferData(GL_SHADER_STORAGE_BUFFER, static_cast<GLsizeiptr>(sizeof(GpuGiLight) * kMaxGiLights),
                 nullptr, GL_DYNAMIC_DRAW);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    gi.brickScratch.assign(static_cast<size_t>(gi.bricksPerAxis) * gi.bricksPerAxis * gi.bricksPerAxis, 0u);

    glGenFramebuffers(1, &gi.fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, gi.fbo);
    glFramebufferParameteri(GL_FRAMEBUFFER, GL_FRAMEBUFFER_DEFAULT_WIDTH, resolution);
    glFramebufferParameteri(GL_FRAMEBUFFER, GL_FRAMEBUFFER_DEFAULT_HEIGHT, resolution);
    glFramebufferParameteri(GL_FRAMEBUFFER, GL_FRAMEBUFFER_DEFAULT_LAYERS, 1);
    glFramebufferParameteri(GL_FRAMEBUFFER, GL_FRAMEBUFFER_DEFAULT_SAMPLES, 0);
    glFramebufferParameteri(GL_FRAMEBUFFER, GL_FRAMEBUFFER_DEFAULT_FIXED_SAMPLE_LOCATIONS, GL_FALSE);
    const bool complete = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    const GLenum allocError = glGetError();

    if (!complete || allocError != GL_NO_ERROR || !gi.albedo || !gi.radiance || !gi.voxelList) {
        std::cerr << "Voxel GI volume setup failed at resolution " << resolution
                  << (allocError == GL_OUT_OF_MEMORY ? " (out of video memory)" : "") << "\n";
        releaseVoxelGI();
        return false;
    }

    gi.resolution = resolution;
    gi.vramBytes = estimateVoxelGIBytes(resolution, needDirect);
    gi.hasDirect = needDirect;
    gi.hasAniso = aniso;
    gi.hasData = false;
    gi.staticSignature = 0;
    gi.dynamicSignature = 0;
    gi.lightSignature = 0;
    return true;
#endif
}

void Renderer::releaseVoxelGI() {
    VoxelGIState& gi = voxelGI;
    for (unsigned int* tex : {&gi.albedo, &gi.normal, &gi.emission, &gi.flags, &gi.direct,
                              &gi.radiance, &gi.aniso, &gi.coarse, &gi.brickLights}) {
        if (*tex) glDeleteTextures(1, tex);
        *tex = 0;
    }
    gi.prevDynamicValid = false;
    for (unsigned int* buf : {&gi.voxelList, &gi.dynamicList, &gi.lightBuffer}) {
        if (*buf) glDeleteBuffers(1, buf);
        *buf = 0;
    }
    if (gi.timerQueries[0]) glDeleteQueries(4, gi.timerQueries);
    for (unsigned int& q : gi.timerQueries) q = 0;
    gi.timerPending[0] = gi.timerPending[1] = false;
    gi.listCapacity = 0;
    gi.coarseResolution = 0;
    gi.bricksPerAxis = 0;
    gi.vramBytes = 0;
    if (gi.fbo) glDeleteFramebuffers(1, &gi.fbo);
    gi.fbo = 0;
    gi.resolution = 0;
    gi.anisoLevels = 0;
    gi.hasDirect = false;
    gi.hasAniso = false;
    gi.hasData = false;
    gi.extent = 0.0f;
    gi.staticSignature = 0;
    gi.dynamicSignature = 0;
    gi.lightSignature = 0;
}

void Renderer::voxelizeGIDraws(const std::vector<VoxelGIDraw>& draws, bool staticPass) {
#if MODULARITY_OPENGL_ES
    (void)draws; (void)staticPass;
#else
    Shader* voxelize = voxelizeShader;
    if (!voxelize || draws.empty()) return;
    voxelize->setBool("staticPass", staticPass);
    for (const VoxelGIDraw& draw : draws) {
        if (!draw.obj || !draw.mesh) continue;
        const SceneObject& obj = *draw.obj;
        const MaterialProperties& material = obj.material;
        voxelize->setMat4("model", draw.model);
        voxelize->setMat3("normalMatrix", glm::transpose(glm::inverse(glm::mat3(draw.model))));
        voxelize->setVec4("uvRect", VoxelGIHelpers::SpriteUvRect(obj));
        voxelize->setVec4("uvTransform", VoxelGIHelpers::SurfaceUvTransform(&obj, material));
        voxelize->setVec3("materialColor", material.color);
        voxelize->setFloat("materialAlphaCutoff", material.alphaCutoff);
        voxelize->setVec3("emissionColor", material.emissionColor);
        voxelize->setFloat("emissionStrength", material.emissionStrength);
        voxelize->setBool("unlitSurface", IsUnlitShaderPath(obj.fragmentShaderPath));

        bool albedoUsed = false;
        if (!obj.albedoTexturePath.empty()) {
            if (Texture* t = getTexture(obj.albedoTexturePath, material.textureFilter)) {
                glActiveTexture(GL_TEXTURE0);
                glBindTexture(GL_TEXTURE_2D, t->GetID());
                albedoUsed = true;
            }
        }
        voxelize->setBool("hasAlbedoTex", albedoUsed);
        bool emissiveUsed = false;
        if (material.emissionStrength > 0.0f && !obj.emissiveMapPath.empty()) {
            if (Texture* t = getTexture(obj.emissiveMapPath, material.textureFilter)) {
                glActiveTexture(GL_TEXTURE1);
                glBindTexture(GL_TEXTURE_2D, t->GetID());
                emissiveUsed = true;
            }
        }
        voxelize->setBool("hasEmissiveMap", emissiveUsed);
        glActiveTexture(GL_TEXTURE0);

        recordMeshDraw();
        draw.mesh->draw();
    }
#endif
}

// Units 17-19: 3D bindings nothing else uses, so no 2D texture the renderer tracks is disturbed.
void Renderer::bindGIBakeOuter(unsigned int program) {
#if MODULARITY_OPENGL_ES
    (void)program;
#else
    const auto& outer = voxelGI.bake.outer;
    const GLuint textures[3] = {outer.albedo, outer.coarse, outer.aniso};
    for (int i = 0; i < 3; ++i) {
        glActiveTexture(GL_TEXTURE17 + i);
        glBindTexture(GL_TEXTURE_3D, textures[i]);
    }
    glActiveTexture(GL_TEXTURE0);
    SetInt(program, "outerAlbedo", 17);
    SetInt(program, "outerCoarse", 18);
    SetInt(program, "outerAniso", 19);
    SetVec3(program, "outerMin", outer.boundsMin);
    SetFloat(program, "outerExtent", outer.extent);
    SetInt(program, "outerResolution", outer.resolution);
    SetFloat(program, "outerAnisoMaxLevel", static_cast<float>(std::max(0, outer.anisoLevels - 1)));
#endif
}

bool Renderer::updateVoxelGI(const Camera& camera, const std::vector<SceneObject>& sceneObjects,
                             const SkyboxSettings& settings, int viewWidth, int viewHeight,
                             const glm::mat4& viewProj) {
#if MODULARITY_OPENGL_ES
    (void)camera; (void)sceneObjects; (void)settings; (void)viewWidth; (void)viewHeight; (void)viewProj;
    return false;
#else
    using namespace VoxelGIHelpers;
    VoxelGIState& gi = voxelGI;

    // Who may update the shared volume this pass (see GiViewScope in Rendering.h). A
    // pass whose camera is not its view's own camera is a mirror / probe capture.
    const bool viewsOwnCamera = !giViewScopeActive ||
                                glm::length(camera.position - giViewCameraPos) < 1e-4f;
    const bool isPrimary = giViewScopeActive && giPrimaryView && viewsOwnCamera;
    // Time, not frames: the editor viewport only redraws when something changes, and a
    // frame-count window let a preview camera (somewhere else entirely) take the volume
    // over every time the viewport idled - re-voxelizing it back and forth.
    const double nowSeconds = glfwGetTime();
    if (isPrimary) {
        gi.lastPrimaryTime = nowSeconds;
        gi.hasPrimaryFrame = true;
    }
    const bool primaryRecently = gi.hasPrimaryFrame && nowSeconds - gi.lastPrimaryTime < 1.5;
    // The GI bake (RenderGIBake.cpp) drives the volume directly, once per tile.
    const bool mayDrive = gi.bake.active || isPrimary || (viewsOwnCamera && !primaryRecently);
    (void)viewWidth; (void)viewHeight;

    auto bindForSurfaces = [&]() -> bool {
        if (!gi.hasData || gi.radiance == 0) return false;
        glActiveTexture(GL_TEXTURE0 + kRadianceUnit);
        glBindTexture(GL_TEXTURE_3D, gi.radiance);
        if (gi.hasAniso && gi.aniso != 0) {
            glActiveTexture(GL_TEXTURE0 + kAnisoUnit);
            glBindTexture(GL_TEXTURE_3D, gi.aniso);
        }
        glActiveTexture(GL_TEXTURE0);
        return true;
    };

    if (!mayDrive || (gi.updatedFrame == frameSerial && !gi.bake.active)) return bindForSurfaces();
    gi.updatedFrame = frameSerial;
    gi.focus = camera.position;

    if (!ensureVoxelGIPrograms()) return false;
    int bounces = std::clamp(settings.giBounces, 1, 4);
    if (!voxelGIAnisotropicSupported()) bounces = 1;   // the bounce pass gathers from the atlas
    if (!ensureVoxelGI(gi.bake.active ? gi.bake.resolution : settings.giResolution, bounces > 1)) return false;
    Shader* voxelize = getShader(voxelizeVertPath, voxelizeGeomPath, voxelizeFragPath);
    if (!voxelize || voxelize->ID == 0 || voxelize == defaultShader) return false;
    voxelizeShader = voxelize;

    // Off-screen update culling: changes outside the view (plus a margin) do not count
    // toward the dynamic / light signatures, so they never trigger an update on their own.
    glm::vec4 frustumPlanes[6];
    const bool cullOffscreen = settings.giCullOffscreen;
    const float cullMargin = std::max(0.0f, settings.giCullMargin);
    if (cullOffscreen) ExtractFrustumPlanes(viewProj, frustumPlanes);

    // --- Classify the scene into static and moving geometry -----------------------------
    gi.staticDraws.clear();
    gi.dynamicDraws.clear();
    uint64_t staticSig = 1469598103934665603ull;
    uint64_t dynamicSig = 1469598103934665603ull;
    glm::vec3 staticMin(FLT_MAX);
    glm::vec3 staticMax(-FLT_MAX);
    bool anyStaticBounds = false;
    glm::vec3 dynamicMin(FLT_MAX);
    glm::vec3 dynamicMax(-FLT_MAX);
    bool anyDynamicBounds = true;   // false once a dynamic object without bounds is seen
    if (gi.bake.active) {
        // The bake gathered its geometry once; a tile only needs what touches its volume.
        const glm::vec3 margin(gi.bake.extent * 0.5f + 2.0f * gi.bake.extent / static_cast<float>(gi.resolution));
        const glm::vec3 lo = gi.bake.center - margin;
        const glm::vec3 hi = gi.bake.center + margin;
        for (size_t i = 0; i < gi.bake.draws.size(); ++i) {
            if (glm::any(glm::lessThan(gi.bake.drawMax[i], lo)) ||
                glm::any(glm::greaterThan(gi.bake.drawMin[i], hi))) continue;
            gi.staticDraws.push_back(gi.bake.draws[i]);
        }
    }
    static const std::vector<SceneObject> kNoObjects;
    for (const SceneObject& obj : gi.bake.active ? kNoObjects : sceneObjects) {
        if (!IsObjectEnabledInHierarchy(obj) || !HasRendererComponent(obj)) continue;
        if (obj.hasTerrain || obj.hasInstancer) continue;
        if (obj.renderType == RenderType::Sprite || obj.renderType == RenderType::Mirror) continue;
        if (obj.hasUI && obj.ui.type == UIElementType::Canvas && obj.ui.renderIn3D) continue;
        // Mostly see-through surfaces neither block nor bounce much light.
        if (obj.material.alpha < 0.5f) continue;
        Mesh* mesh = OptimizationState::meshFor(*this, obj);
        if (!mesh) continue;

        glm::mat4 model(1.0f);
        glm::vec3 boundsMin(0.0f), boundsMax(0.0f);
        const bool hasBounds =
            ResolveObjectTransform(obj, camera.position, camera.up, model, boundsMin, boundsMax);

        uint64_t h = HashCombine(1469598103934665603ull, static_cast<uint64_t>(obj.id));
        for (int c = 0; c < 4; ++c) {
            for (int r = 0; r < 4; ++r) h = HashCombine(h, HashFloat(model[c][r]));
        }
        h = HashCombine(h, static_cast<uint64_t>(obj.renderType));
        h = HashCombine(h, static_cast<uint64_t>(static_cast<int64_t>(obj.meshId)));
        h = HashCombine(h, HashFloat(obj.material.color.r));
        h = HashCombine(h, HashFloat(obj.material.color.g));
        h = HashCombine(h, HashFloat(obj.material.color.b));
        h = HashCombine(h, HashFloat(obj.material.emissionColor.r));
        h = HashCombine(h, HashFloat(obj.material.emissionColor.g));
        h = HashCombine(h, HashFloat(obj.material.emissionColor.b));
        h = HashCombine(h, HashFloat(obj.material.emissionStrength));
        h = HashCombine(h, HashFloat(obj.material.alphaCutoff));
        h = HashCombine(h, HashString(obj.albedoTexturePath));
        h = HashCombine(h, HashString(obj.emissiveMapPath));
        h = HashCombine(h, HashString(obj.fragmentShaderPath));

        VoxelGIMotion& motion = gi.motion[obj.id];
        if (motion.lastSeenFrame == 0) {
            motion.hash = h;
            motion.lastChangeFrame = 0;
        } else if (motion.hash != h) {
            motion.hash = h;
            motion.lastChangeFrame = frameSerial;
        }
        motion.lastSeenFrame = std::max<uint64_t>(frameSerial, 1);

        const bool skinned = obj.hasSkeletalAnimation && obj.skeletal.enabled;
        const bool recentlyMoved = motion.lastChangeFrame != 0 &&
                                   frameSerial - motion.lastChangeFrame < kSettleFrames;
        const bool dynamic = skinned || recentlyMoved;
        if (dynamic && !settings.giDynamicObjects) continue;

        VoxelGIDraw draw;
        draw.obj = &obj;
        draw.mesh = mesh;
        draw.model = model;
        if (dynamic) {
            gi.dynamicDraws.push_back(draw);
            const bool inView = !cullOffscreen || !hasBounds ||
                AabbInFrustum(frustumPlanes, boundsMin - glm::vec3(cullMargin), boundsMax + glm::vec3(cullMargin));
            if (inView) dynamicSig = HashCombine(dynamicSig, h);
            if (hasBounds) {
                dynamicMin = glm::min(dynamicMin, boundsMin);
                dynamicMax = glm::max(dynamicMax, boundsMax);
            } else {
                anyDynamicBounds = false;
            }
        } else {
            gi.staticDraws.push_back(draw);
            staticSig = HashCombine(staticSig, h);
            if (hasBounds) {
                staticMin = glm::min(staticMin, boundsMin);
                staticMax = glm::max(staticMax, boundsMax);
                anyStaticBounds = true;
            }
        }
    }
    if (frameSerial % 300 == 0) {
        for (auto it = gi.motion.begin(); it != gi.motion.end();) {
            if (it->second.lastSeenFrame + kMotionPruneFrames < frameSerial) it = gi.motion.erase(it);
            else ++it;
        }
    }
    if (!gi.bake.active && gi.staticDraws.empty() && gi.dynamicDraws.empty()) {
        return bindForSurfaces();
    }

    // --- Place the volume ---------------------------------------------------------------
    const int res = gi.resolution;
    const float maxExtent = std::max(1.0f, settings.giMaxExtent);
    bool follow = !gi.bake.active && (settings.giVolumeMode == 1 || !anyStaticBounds);
    float extent = maxExtent;
    glm::vec3 center = gi.focus;
    if (!follow) {
        const glm::vec3 size = staticMax - staticMin;
        // Half a metre of slack, rounded up to half-metre steps, so a small edit to the
        // scene's edge does not resize every voxel.
        float fit = std::max(std::max(size.x, size.y), size.z) + 0.5f;
        fit = std::ceil(fit / 0.5f) * 0.5f;
        if (fit <= maxExtent) {
            extent = std::max(1.0f, fit);
            center = (staticMin + staticMax) * 0.5f;
        } else {
            follow = true;
        }
    }
    if (follow) {
        extent = maxExtent;
        const float snap = extent / 8.0f;
        glm::vec3 desired = glm::round(gi.focus / snap) * snap;
        // Hysteresis: stay put until the focus is well past the snap boundary, so a
        // camera parked on one does not rebuild the volume every frame.
        if (gi.hasData && std::abs(gi.extent - extent) < 1e-4f) {
            const glm::vec3 previousCenter = gi.boundsMin + glm::vec3(gi.extent * 0.5f);
            const glm::vec3 d = glm::abs(gi.focus - previousCenter);
            if (std::max(std::max(d.x, d.y), d.z) < snap * 0.75f) desired = previousCenter;
        }
        center = desired;
        if (settings.giVolumeMode != 1 && anyStaticBounds) {
            // Fit Scene outgrown: follow the camera, but never past the scene's edge.
            for (int a = 0; a < 3; ++a) {
                const float lo = staticMin[a] + extent * 0.5f;
                const float hi = staticMax[a] - extent * 0.5f;
                center[a] = (lo <= hi) ? std::clamp(center[a], lo, hi)
                                       : (staticMin[a] + staticMax[a]) * 0.5f;
            }
        }
    }
    if (gi.bake.active) {
        center = gi.bake.center;
        extent = std::max(0.01f, gi.bake.extent);
    }
    const float voxelSize = extent / static_cast<float>(res);
    const glm::vec3 boundsMin = glm::floor((center - glm::vec3(extent * 0.5f)) / voxelSize) * voxelSize;

    const bool boundsChanged = !gi.hasData || std::abs(extent - gi.extent) > 1e-4f ||
                               glm::length(boundsMin - gi.boundsMin) > 1e-4f;
    staticSig = HashCombine(staticSig, static_cast<uint64_t>(res));
    staticSig = HashCombine(staticSig, settings.giDynamicObjects ? 1u : 0u);

    uint64_t lightSig = 1469598103934665603ull;
    for (const VoxelGILight& l : gi.lights) {
        if (cullOffscreen && l.type != 0 && l.range > 0.0f) {
            const glm::vec3 reach(l.range + cullMargin);
            if (!AabbInFrustum(frustumPlanes, l.pos - reach, l.pos + reach)) continue;
        }
        lightSig = HashCombine(lightSig, static_cast<uint64_t>(l.type));
        for (float f : {l.dir.x, l.dir.y, l.dir.z, l.pos.x, l.pos.y, l.pos.z, l.color.r, l.color.g,
                        l.color.b, l.intensity, l.range, l.inner, l.outer}) {
            lightSig = HashCombine(lightSig, HashFloat(f));
        }
        // Shadow matrices are left out on purpose: directional cascades follow the camera,
        // and voxels outside the old cascade were voxel-marched anyway.
        lightSig = HashCombine(lightSig, static_cast<uint64_t>(l.shadowKind + 4 * (l.shadowMapIndex + 1)));
    }
    lightSig = HashCombine(lightSig, HashFloat(ambientColor.r));
    lightSig = HashCombine(lightSig, HashFloat(ambientColor.g));
    lightSig = HashCombine(lightSig, HashFloat(ambientColor.b));
    lightSig = HashCombine(lightSig, static_cast<uint64_t>(bounces));
    lightSig = HashCombine(lightSig, settings.giVoxelShadows ? 1u : 0u);

    // A bake tile always rebuilds from scratch (same signatures, different tile).
    const bool staticDirty = gi.bake.active || boundsChanged || staticSig != gi.staticSignature;
    const bool dynamicDirty = dynamicSig != gi.dynamicSignature;
    const bool lightDirty = lightSig != gi.lightSignature;
    if (!staticDirty && !dynamicDirty && !lightDirty) return bindForSurfaces();

    const double now = glfwGetTime();
    const double interval = settings.giUpdateRate > 0.0f ? 1.0 / settings.giUpdateRate : 0.0;
    if (!staticDirty && gi.hasData && interval > 0.0 && gi.lastLightingTime >= 0.0 &&
        now - gi.lastLightingTime < interval) {
        return bindForSurfaces();   // deferred; the signatures stay stale so it runs next time
    }

    MODU_PROFILE_SCOPE("Voxel GI Update", ProfilerSampleCategory::RenderDetail);
    {
        static const bool logRuns = std::getenv("MODU_GI_LOG") != nullptr;
        if (logRuns) {
            std::cerr << "[VoxelGI] run frame " << frameSerial << (staticDirty ? " static" : "")
                      << (dynamicDirty ? " dynamic" : "") << (lightDirty ? " lights" : "")
                      << (boundsChanged ? " bounds" : "") << " primary=" << (isPrimary ? 1 : 0)
                      << " static=" << gi.staticDraws.size() << " dyn=" << gi.dynamicDraws.size() << "\n";
        }
    }
    gi.extent = extent;
    gi.boundsMin = boundsMin;

    // GPU timing: timestamp pairs in two slots, read only once the GPU has finished them.
    if (gi.timerQueries[0] == 0) glGenQueries(4, gi.timerQueries);
    for (int slot = 0; slot < 2; ++slot) {
        if (!gi.timerPending[slot]) continue;
        GLint available = 0;
        glGetQueryObjectiv(gi.timerQueries[slot * 2 + 1], GL_QUERY_RESULT_AVAILABLE, &available);
        if (!available) continue;
        GLuint64 begin = 0, end = 0;
        glGetQueryObjectui64v(gi.timerQueries[slot * 2], GL_QUERY_RESULT, &begin);
        glGetQueryObjectui64v(gi.timerQueries[slot * 2 + 1], GL_QUERY_RESULT, &end);
        gi.lastGpuMs = end > begin ? static_cast<double>(end - begin) / 1.0e6 : 0.0;
        gi.timerPending[slot] = false;
        // MODU_GI_LOG=1 prints each measured update (the count readback stalls, so opt-in only).
        static const bool logUpdates = std::getenv("MODU_GI_LOG") != nullptr;
        if (logUpdates && gi.voxelList) {
            GLuint header[4] = {0, 0, 0, 0};
            glBindBuffer(GL_SHADER_STORAGE_BUFFER, gi.voxelList);
            glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(header), header);
            glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
            std::cerr << "[VoxelGI] update " << gi.lastGpuMs << " ms GPU, res " << gi.resolution
                      << ", occupied " << header[3] << " voxels, " << gi.lights.size() << " lights\n";
        }
    }
    const int timerSlot = gi.timerSlot;
    const bool timing = !gi.timerPending[timerSlot];
    if (timing) glQueryCounter(gi.timerQueries[timerSlot * 2], GL_TIMESTAMP);
    if (gi.rateWindowStart < 0.0 || now - gi.rateWindowStart >= 1.0) {
        gi.updatesPerSecond = gi.rateWindowStart < 0.0 ? 0 : gi.updatesInWindow;
        gi.updatesInWindow = 0;
        gi.rateWindowStart = now;
    }
    ++gi.updatesInWindow;

    GLint previousFramebuffer = 0;
    GLint previousViewport[4] = {0, 0, 0, 0};
    GLint previousProgram = 0;
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &previousFramebuffer);
    glGetIntegerv(GL_VIEWPORT, previousViewport);
    glGetIntegerv(GL_CURRENT_PROGRAM, &previousProgram);
    const GLboolean depthTestWas = glIsEnabled(GL_DEPTH_TEST);
    const GLboolean cullWas = glIsEnabled(GL_CULL_FACE);
    const GLboolean blendWas = glIsEnabled(GL_BLEND);
    GLboolean depthMaskWas = GL_TRUE;
    glGetBooleanv(GL_DEPTH_WRITEMASK, &depthMaskWas);

    const GLuint groups = DispatchGroups(res);
    auto bindVoxelImages = [&]() {
        glBindImageTexture(0, gi.albedo, 0, GL_TRUE, 0, GL_READ_WRITE, GL_R32UI);
        glBindImageTexture(1, gi.normal, 0, GL_TRUE, 0, GL_READ_WRITE, GL_R32UI);
        glBindImageTexture(2, gi.emission, 0, GL_TRUE, 0, GL_READ_WRITE, GL_R32UI);
        glBindImageTexture(3, gi.flags, 0, GL_TRUE, 0, GL_READ_WRITE, GL_R8UI);
    };
    const unsigned int directOrRadiance = gi.hasDirect ? gi.direct : gi.radiance;

    // Full update: static geometry, bounds or lights changed - everything is redone.
    // Dynamic-only update: just the box the moving objects occupied before and occupy
    // now is cleared, compacted, lit and re-mipped; static lighting is kept as it was.
    const bool fullUpdate = staticDirty || lightDirty || !gi.hasData;
    glm::ivec3 regionLo(0), regionHi(res - 1);
    bool regionValid = true;
    {
        glm::ivec3 newLo(res), newHi(-1);
        bool haveNew = false;
        if (!gi.dynamicDraws.empty() && anyDynamicBounds) {
            newLo = glm::ivec3(glm::floor((dynamicMin - boundsMin) / voxelSize)) - glm::ivec3(1);
            newHi = glm::ivec3(glm::floor((dynamicMax - boundsMin) / voxelSize)) + glm::ivec3(1);
            newLo = glm::clamp(newLo, glm::ivec3(0), glm::ivec3(res - 1));
            newHi = glm::clamp(newHi, glm::ivec3(0), glm::ivec3(res - 1));
            haveNew = glm::all(glm::lessThanEqual(newLo, newHi));
        }
        if (!fullUpdate) {
            if (!gi.dynamicDraws.empty() && !anyDynamicBounds) {
                regionValid = true;            // unbounded mover: whole volume
            } else if (haveNew && gi.prevDynamicValid) {
                regionLo = glm::min(newLo, gi.prevDynamicLo);
                regionHi = glm::max(newHi, gi.prevDynamicHi);
            } else if (haveNew) {
                regionLo = newLo; regionHi = newHi;
            } else if (gi.prevDynamicValid) {
                regionLo = gi.prevDynamicLo; regionHi = gi.prevDynamicHi;
            } else {
                regionValid = false;           // nothing moved inside the volume
            }
        }
        gi.prevDynamicValid = haveNew || (!gi.dynamicDraws.empty() && !anyDynamicBounds);
        gi.prevDynamicLo = haveNew ? newLo : glm::ivec3(0);
        gi.prevDynamicHi = haveNew ? newHi : glm::ivec3(res - 1);
    }
    const glm::ivec3 regionSize = regionHi - regionLo + glm::ivec3(1);
    auto setRegion = [](GLuint program, const glm::ivec3& lo, const glm::ivec3& size) {
        glUniform3i(glGetUniformLocation(program, "regionMin"), lo.x, lo.y, lo.z);
        glUniform3i(glGetUniformLocation(program, "regionSize"), size.x, size.y, size.z);
    };

    // 1. Clear + voxelize + compact.
    const bool revoxelize = staticDirty || (dynamicDirty && regionValid) || !gi.hasData;
    if (revoxelize) {
        bindVoxelImages();
        glBindImageTexture(4, gi.radiance, 0, GL_TRUE, 0, GL_WRITE_ONLY, GL_RGBA16F);
        glBindImageTexture(7, directOrRadiance, 0, GL_TRUE, 0, GL_WRITE_ONLY, GL_RGBA16F);
        glUseProgram(gi.clearProgram);
        SetInt(gi.clearProgram, "volumeResolution", res);
        SetInt(gi.clearProgram, "clearAll", staticDirty ? 1 : 0);
        const glm::ivec3 clearLo = staticDirty ? glm::ivec3(0) : regionLo;
        const glm::ivec3 clearSize = staticDirty ? glm::ivec3(res) : regionSize;
        setRegion(gi.clearProgram, clearLo, clearSize);
        glDispatchCompute(DispatchGroups(clearSize.x), DispatchGroups(clearSize.y), DispatchGroups(clearSize.z));
        glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT);

        glBindFramebuffer(GL_FRAMEBUFFER, gi.fbo);
        glViewport(0, 0, res, res);
        glDisable(GL_DEPTH_TEST);
        glDepthMask(GL_FALSE);
        glDisable(GL_CULL_FACE);
        glDisable(GL_BLEND);
        glEnable(GL_DEPTH_CLAMP);
        glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);

        voxelize->use();
        voxelize->setVec3("volumeMin", gi.boundsMin);
        voxelize->setFloat("volumeExtent", gi.extent);
        voxelize->setInt("volumeResolution", res);
        voxelize->setBool("conservative", true);
        voxelize->setInt("albedoTex", 0);
        voxelize->setInt("emissiveMap", 1);
        if (staticDirty) {
            MODU_PROFILE_SCOPE("Voxel GI Static Voxelize", ProfilerSampleCategory::RenderDetail);
            voxelizeGIDraws(gi.staticDraws, true);
            glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT);
        }
        voxelizeGIDraws(gi.dynamicDraws, false);
        glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT);

        glDisable(GL_DEPTH_CLAMP);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);

        MODU_PROFILE_SCOPE("Voxel GI Compact", ProfilerSampleCategory::RenderDetail);
        const GLuint cp = gi.compactProgram;
        glUseProgram(cp);
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, gi.voxelList);
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, gi.dynamicList);
        glBindImageTexture(0, gi.albedo, 0, GL_TRUE, 0, GL_READ_ONLY, GL_R32UI);
        glBindImageTexture(3, gi.flags, 0, GL_TRUE, 0, GL_READ_ONLY, GL_R8UI);
        glBindImageTexture(4, gi.radiance, 0, GL_TRUE, 0, GL_WRITE_ONLY, GL_RGBA16F);
        glBindImageTexture(5, gi.coarse, 0, GL_TRUE, 0, GL_READ_WRITE, GL_R8UI);
        glBindImageTexture(7, directOrRadiance, 0, GL_TRUE, 0, GL_WRITE_ONLY, GL_RGBA16F);
        SetInt(cp, "volumeResolution", res);
        SetInt(cp, "coarseResolution", gi.coarseResolution);
        glUniform1ui(glGetUniformLocation(cp, "staticCapacity"), gi.listCapacity);
        glUniform1ui(glGetUniformLocation(cp, "dynamicCapacity"), gi.dynamicCapacity);
        SetInt(cp, "collectStatic", staticDirty ? 1 : 0);
        SetInt(cp, "resetCoarse", staticDirty ? 1 : 0);
        SetInt(cp, "mode", 0);
        const GLuint coarseGroups = staticDirty ? DispatchGroups(gi.coarseResolution) : 1;
        glDispatchCompute(coarseGroups, coarseGroups, coarseGroups);
        glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_SHADER_STORAGE_BARRIER_BIT);
        SetInt(cp, "mode", 1);
        // A full rebuild compacts everything; otherwise only the dynamic box (static voxels
        // there are skipped - the static list still holds them).
        const glm::ivec3 compactLo = staticDirty ? glm::ivec3(0) : regionLo;
        const glm::ivec3 compactSize = staticDirty ? glm::ivec3(res) : regionSize;
        setRegion(cp, compactLo, compactSize);
        glDispatchCompute(DispatchGroups(compactSize.x), DispatchGroups(compactSize.y), DispatchGroups(compactSize.z));
        glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_SHADER_STORAGE_BARRIER_BIT);
        SetInt(cp, "mode", 2);
        glDispatchCompute(1, 1, 1);
        glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT | GL_COMMAND_BARRIER_BIT |
                        GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT);
    }
    (void)groups;

    // Light grouping: which lights can reach each 16^3 brick. Directional lights go in a
    // mask every voxel uses; bounded lights mark only the bricks their range box touches.
    uint32_t directionalMask = 0u;
    {
        std::fill(gi.brickScratch.begin(), gi.brickScratch.end(), 0u);
        GpuGiLight gpuLights[kMaxGiLights] = {};
        const int count = static_cast<int>(std::min<size_t>(gi.lights.size(), kMaxGiLights));
        const float brickWorld = voxelSize * static_cast<float>(kBrickSize);
        const int b = gi.bricksPerAxis;
        for (int i = 0; i < count; ++i) {
            const VoxelGILight& l = gi.lights[static_cast<size_t>(i)];
            GpuGiLight& g = gpuLights[i];
            g.posRange[0] = l.pos.x; g.posRange[1] = l.pos.y; g.posRange[2] = l.pos.z; g.posRange[3] = l.range;
            g.dirType[0] = l.dir.x; g.dirType[1] = l.dir.y; g.dirType[2] = l.dir.z;
            g.dirType[3] = static_cast<float>(l.type);
            g.colorIntensity[0] = l.color.r; g.colorIntensity[1] = l.color.g; g.colorIntensity[2] = l.color.b;
            g.colorIntensity[3] = l.intensity;
            g.params[0] = l.inner; g.params[1] = l.outer; g.params[2] = l.shadowBias; g.params[3] = l.shadowFar;
            g.shadow[0] = l.shadowMapIndex; g.shadow[1] = l.shadowKind;
            std::memcpy(g.shadowMatrix, &l.shadowMatrix[0][0], sizeof(g.shadowMatrix));
            if (l.intensity <= 0.0f) continue;
            const uint32_t bit = 1u << static_cast<uint32_t>(i);
            if (l.type == 0 || l.range <= 0.0f) {
                directionalMask |= bit;   // unbounded: reaches everything
                continue;
            }
            const glm::vec3 lo = (l.pos - glm::vec3(l.range) - gi.boundsMin) / brickWorld;
            const glm::vec3 hi = (l.pos + glm::vec3(l.range) - gi.boundsMin) / brickWorld;
            if (hi.x < 0.0f || hi.y < 0.0f || hi.z < 0.0f || lo.x >= b || lo.y >= b || lo.z >= b) continue;
            const glm::ivec3 b0 = glm::clamp(glm::ivec3(glm::floor(lo)), glm::ivec3(0), glm::ivec3(b - 1));
            const glm::ivec3 b1 = glm::clamp(glm::ivec3(glm::floor(hi)), glm::ivec3(0), glm::ivec3(b - 1));
            for (int z = b0.z; z <= b1.z; ++z) {
                for (int y = b0.y; y <= b1.y; ++y) {
                    for (int x = b0.x; x <= b1.x; ++x) {
                        gi.brickScratch[(static_cast<size_t>(z) * b + y) * b + x] |= bit;
                    }
                }
            }
        }
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, gi.lightBuffer);
        glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, static_cast<GLsizeiptr>(sizeof(gpuLights)), gpuLights);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);   // a stray PBO would turn the pointer into an offset
        glBindTexture(GL_TEXTURE_3D, gi.brickLights);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        glTexSubImage3D(GL_TEXTURE_3D, 0, 0, 0, 0, b, b, b, GL_RED_INTEGER, GL_UNSIGNED_INT,
                        gi.brickScratch.data());
        glBindTexture(GL_TEXTURE_3D, 0);
    }

    // 2. Inject direct light. A full update lights both lists; a dynamic one only the
    // dynamic list. With bounces it goes to the direct volume, otherwise straight into
    // what surfaces sample.
    const unsigned int injectTarget = directOrRadiance;
    auto injectList = [&](unsigned int listBuffer) {
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, listBuffer);
        glBindBuffer(GL_DISPATCH_INDIRECT_BUFFER, listBuffer);
        glDispatchComputeIndirect(0);
    };
    {
        MODU_PROFILE_SCOPE("Voxel GI Inject", ProfilerSampleCategory::RenderDetail);
        bindVoxelImages();
        glBindImageTexture(4, injectTarget, 0, GL_TRUE, 0, GL_WRITE_ONLY, GL_RGBA16F);
        glBindImageTexture(5, gi.coarse, 0, GL_TRUE, 0, GL_READ_ONLY, GL_R8UI);
        glBindImageTexture(6, gi.brickLights, 0, GL_TRUE, 0, GL_READ_ONLY, GL_R32UI);
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, gi.lightBuffer);
        const bool detail = gi.bake.active && gi.bake.outer.active;
        const GLuint p = detail ? gi.detailInjectProgram : gi.injectProgram;
        glUseProgram(p);
        if (detail) bindGIBakeOuter(p);
        SetVec3(p, "volumeMin", gi.boundsMin);
        SetFloat(p, "volumeExtent", gi.extent);
        SetInt(p, "volumeResolution", res);
        SetInt(p, "brickSize", kBrickSize);
        glUniform1ui(glGetUniformLocation(p, "directionalMask"), directionalMask);
        // The same 0.2 the default material's ambient strength uses.
        SetVec3(p, "ambientColor", ambientColor * 0.2f);
        SetInt(p, "voxelShadows", settings.giVoxelShadows ? 1 : 0);
        // Empty space is crossed a coarse cell at a time, so this bounds occupied steps.
        SetInt(p, "voxelShadowSteps", std::min(res, 384));
        // The shadow maps are bound to these units for the surface pass already.
        SetInt(p, "shadowCube0", 3);
        SetInt(p, "shadowCube1", 4);
        SetInt(p, "shadowCube2", 5);
        SetInt(p, "shadowCube3", 6);
        SetInt(p, "dirShadow0", 7);
        SetInt(p, "dirShadow1", 8);
        SetInt(p, "dirShadow2", 9);
        SetInt(p, "dirShadow3", 10);
        if (fullUpdate) injectList(gi.voxelList);
        if (fullUpdate || regionValid) injectList(gi.dynamicList);
        glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT);
    }

    // 3. Mips of `source` (atlas when supported, the volume's own chain otherwise),
    // limited to the dynamic box on a dynamic update.
    auto buildMips = [&](unsigned int source) {
        MODU_PROFILE_SCOPE("Voxel GI Mips", ProfilerSampleCategory::RenderDetail);
        if (!gi.hasAniso) {
            glActiveTexture(GL_TEXTURE0 + kRadianceUnit);
            glBindTexture(GL_TEXTURE_3D, source);
            glGenerateMipmap(GL_TEXTURE_3D);
            return;
        }
        const int baseDim = res / 2;
        glActiveTexture(GL_TEXTURE0 + kRadianceUnit);
        glBindTexture(GL_TEXTURE_3D, source);
        glActiveTexture(GL_TEXTURE0 + kAnisoUnit);
        glBindTexture(GL_TEXTURE_3D, gi.aniso);
        auto levelBox = [&](int level, glm::ivec3& lo, glm::ivec3& size) {
            const int dim = std::max(1, baseDim >> level);
            if (fullUpdate) {
                lo = glm::ivec3(0);
                size = glm::ivec3(dim);
                return;
            }
            lo = glm::clamp(regionLo >> (level + 1), glm::ivec3(0), glm::ivec3(dim - 1));
            const glm::ivec3 hi = glm::clamp(regionHi >> (level + 1), glm::ivec3(0), glm::ivec3(dim - 1));
            size = hi - lo + glm::ivec3(1);
        };

        glUseProgram(gi.mipBaseProgram);
        SetInt(gi.mipBaseProgram, "radianceBase", kRadianceUnit);
        SetInt(gi.mipBaseProgram, "mipDimension", baseDim);
        glm::ivec3 lo, size;
        levelBox(0, lo, size);
        setRegion(gi.mipBaseProgram, lo, size);
        glBindImageTexture(0, gi.aniso, 0, GL_TRUE, 0, GL_WRITE_ONLY, GL_RGBA16F);
        glDispatchCompute(DispatchGroups(size.x), DispatchGroups(size.y), DispatchGroups(size.z));
        glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT);

        glUseProgram(gi.mipVolumeProgram);
        SetInt(gi.mipVolumeProgram, "anisoAtlasSrc", kAnisoUnit);
        for (int level = 0; level + 1 < gi.anisoLevels; ++level) {
            const int dim = std::max(1, baseDim >> (level + 1));
            SetInt(gi.mipVolumeProgram, "mipDimension", dim);
            SetInt(gi.mipVolumeProgram, "srcLevel", level);
            levelBox(level + 1, lo, size);
            setRegion(gi.mipVolumeProgram, lo, size);
            glBindImageTexture(0, gi.aniso, level + 1, GL_TRUE, 0, GL_WRITE_ONLY, GL_RGBA16F);
            glDispatchCompute(DispatchGroups(size.x), DispatchGroups(size.y), DispatchGroups(size.z));
            glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT);
        }
    };
    const bool runBounces = gi.hasDirect && gi.hasAniso && bounces > 1;
    // A dynamic update with bounces skips the direct-light mips: the bounce gathers from
    // the existing mips and the region is re-mipped once from the result.
    if (fullUpdate || !runBounces) {
        if (fullUpdate || regionValid) buildMips(injectTarget);
    }

    // 4. Extra bounces, each gathering from the mips of the one before.
    if (runBounces && (fullUpdate || regionValid)) {
        const bool detail = gi.bake.active && gi.bake.outer.active;
        const GLuint p = detail ? gi.detailBounceProgram : gi.bounceProgram;
        const int passes = fullUpdate ? bounces - 1 : 1;
        for (int bounce = 0; bounce < passes; ++bounce) {
            bindVoxelImages();
            glBindImageTexture(4, gi.radiance, 0, GL_TRUE, 0, GL_WRITE_ONLY, GL_RGBA16F);
            glActiveTexture(GL_TEXTURE0 + kRadianceUnit);
            glBindTexture(GL_TEXTURE_3D, gi.direct);
            glActiveTexture(GL_TEXTURE0 + kAnisoUnit);
            glBindTexture(GL_TEXTURE_3D, gi.aniso);
            glUseProgram(p);
            if (detail) {
                bindGIBakeOuter(p);
                SetVec3(p, "volumeMin", gi.boundsMin);
                SetFloat(p, "volumeExtent", gi.extent);
                SetFloat(p, "coneReach", gi.bake.bounceReach);
            }
            SetInt(p, "directRadiance", kRadianceUnit);
            SetInt(p, "anisoAtlas", kAnisoUnit);
            SetInt(p, "volumeResolution", res);
            SetInt(p, "coneSteps", std::clamp(settings.giConeSteps, 4, 64));
            SetFloat(p, "maxTraceDistance", 1.0f);
            SetFloat(p, "anisoMaxLevel", static_cast<float>(gi.anisoLevels - 1));
            if (fullUpdate) injectList(gi.voxelList);
            injectList(gi.dynamicList);
            glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT);
            buildMips(gi.radiance);
        }
    }

    for (GLuint unit = 0; unit < 8; ++unit) {
        glBindImageTexture(unit, 0, 0, GL_FALSE, 0, GL_READ_ONLY, GL_R32UI);
    }
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, 0);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, 0);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, 0);
    glBindBuffer(GL_DISPATCH_INDIRECT_BUFFER, 0);
    if (timing) {
        glQueryCounter(gi.timerQueries[timerSlot * 2 + 1], GL_TIMESTAMP);
        gi.timerPending[timerSlot] = true;
        gi.timerSlot = 1 - timerSlot;
    }
    glUseProgram(static_cast<GLuint>(previousProgram));
    glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(previousFramebuffer));
    glViewport(previousViewport[0], previousViewport[1], previousViewport[2], previousViewport[3]);
    if (depthTestWas) glEnable(GL_DEPTH_TEST); else glDisable(GL_DEPTH_TEST);
    if (cullWas) glEnable(GL_CULL_FACE); else glDisable(GL_CULL_FACE);
    if (blendWas) glEnable(GL_BLEND); else glDisable(GL_BLEND);
    glDepthMask(depthMaskWas);
    glActiveTexture(GL_TEXTURE0);

    gi.hasData = true;
    gi.staticSignature = staticSig;
    gi.dynamicSignature = dynamicSig;
    gi.lightSignature = lightSig;
    gi.lastLightingTime = now;
    return bindForSurfaces();
#endif
}

bool Renderer::voxelGIScreenSupported() const {
#if MODULARITY_OPENGL_ES
    return false;
#else
    return Modularity::HardwareProfile::Static().maxTextureImageUnits > 25;
#endif
}

void Renderer::releaseGIScreenTargets() {
    if (giScreen.geomFbo) glDeleteFramebuffers(1, &giScreen.geomFbo);
    if (giScreen.giFbo) glDeleteFramebuffers(1, &giScreen.giFbo);
    if (giScreen.geomTex) glDeleteTextures(1, &giScreen.geomTex);
    if (giScreen.giTex) glDeleteTextures(1, &giScreen.giTex);
    if (giScreen.depthRbo) glDeleteRenderbuffers(1, &giScreen.depthRbo);
    giScreen = GIScreenState{};
}

bool Renderer::ensureGIScreenTargets(int width, int height) {
#if MODULARITY_OPENGL_ES
    (void)width; (void)height;
    return false;
#else
    width = std::max(1, width);
    height = std::max(1, height);
    if (giScreen.geomFbo && giScreen.width == width && giScreen.height == height) return true;
    releaseGIScreenTargets();

    auto makeTex = [&](GLenum filter) {
        GLuint tex = 0;
        glGenTextures(1, &tex);
        glBindTexture(GL_TEXTURE_2D, tex);
        glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA16F, width, height);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        return tex;
    };
    GLint previousFramebuffer = 0;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &previousFramebuffer);

    giScreen.geomTex = makeTex(GL_NEAREST);
    giScreen.giTex = makeTex(GL_NEAREST);
    glBindTexture(GL_TEXTURE_2D, 0);
    glGenRenderbuffers(1, &giScreen.depthRbo);
    glBindRenderbuffer(GL_RENDERBUFFER, giScreen.depthRbo);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, width, height);
    glBindRenderbuffer(GL_RENDERBUFFER, 0);

    glGenFramebuffers(1, &giScreen.geomFbo);
    glBindFramebuffer(GL_FRAMEBUFFER, giScreen.geomFbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, giScreen.geomTex, 0);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, giScreen.depthRbo);
    bool complete = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;

    glGenFramebuffers(1, &giScreen.giFbo);
    glBindFramebuffer(GL_FRAMEBUFFER, giScreen.giFbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, giScreen.giTex, 0);
    complete = complete && glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(previousFramebuffer));

    if (!complete) {
        std::cerr << "Screen-space GI targets failed at " << width << "x" << height << "\n";
        releaseGIScreenTargets();
        return false;
    }
    giScreen.width = width;
    giScreen.height = height;
    return true;
#endif
}

void Renderer::traceGIScreen(Shader* trace, const glm::mat4& viewProj, const glm::vec3& viewPos,
                             const glm::vec3& viewForward, const SkyboxSettings& settings) {
#if MODULARITY_OPENGL_ES
    (void)trace; (void)viewProj; (void)viewPos; (void)viewForward; (void)settings;
#else
    if (!trace || !giScreen.giFbo) return;
    glBindFramebuffer(GL_FRAMEBUFFER, giScreen.giFbo);
    glViewport(0, 0, giScreen.width, giScreen.height);
    glDisable(GL_DEPTH_TEST);
    glDepthMask(GL_FALSE);
    glDisable(GL_BLEND);
    glDisable(GL_CULL_FACE);

    glActiveTexture(GL_TEXTURE0 + 25);
    glBindTexture(GL_TEXTURE_2D, giScreen.geomTex);
    glActiveTexture(GL_TEXTURE0);

    trace->use();
    trace->setInt("geomTex", 25);
    trace->setInt("voxelVolume", kRadianceUnit);
    trace->setInt("voxelAniso", voxelGI.hasAniso ? kAnisoUnit : kRadianceUnit);
    trace->setMat4("invViewProj", glm::inverse(viewProj));
    trace->setVec3("viewPos", viewPos);
    trace->setVec3("viewForward", viewForward);
    trace->setBool("giAnisotropic", voxelGI.hasAniso);
    trace->setVec3("giVolumeMin", voxelGI.boundsMin);
    trace->setFloat("giVolumeExtent", voxelGI.extent);
    trace->setFloat("giVolumeResolution", static_cast<float>(voxelGI.resolution));
    trace->setInt("giConeSteps", std::clamp(settings.giConeSteps, 4, 64));
    trace->setFloat("giAoStrength", std::max(0.0f, settings.giAoStrength));
    trace->setFloat("giAnisoMaxLevel", static_cast<float>(std::max(0, voxelGI.anisoLevels - 1)));
    trace->setInt("giDiffuseCones", settings.giDiffuseCones <= 4 ? 4 : 6);
    drawFullscreenQuad();
#endif
}

void Renderer::gpuSpanBegin(GpuSpan& span) {
#if MODULARITY_OPENGL_ES
    (void)span;
#else
    if (span.queries[0][0] == 0) glGenQueries(6, &span.queries[0][0]);
    for (int slot = 0; slot < 3; ++slot) {
        if (!span.pending[slot]) continue;
        GLint available = 0;
        glGetQueryObjectiv(span.queries[slot][1], GL_QUERY_RESULT_AVAILABLE, &available);
        if (!available) continue;
        GLuint64 begin = 0, end = 0;
        glGetQueryObjectui64v(span.queries[slot][0], GL_QUERY_RESULT, &begin);
        glGetQueryObjectui64v(span.queries[slot][1], GL_QUERY_RESULT, &end);
        span.ms = end > begin ? static_cast<double>(end - begin) / 1.0e6 : 0.0;
        span.pending[slot] = false;
    }
    span.open = !span.pending[span.writeSlot];
    if (span.open) glQueryCounter(span.queries[span.writeSlot][0], GL_TIMESTAMP);
#endif
}

void Renderer::gpuSpanEnd(GpuSpan& span) {
#if MODULARITY_OPENGL_ES
    (void)span;
#else
    if (!span.open) return;
    glQueryCounter(span.queries[span.writeSlot][1], GL_TIMESTAMP);
    span.pending[span.writeSlot] = true;
    span.writeSlot = (span.writeSlot + 1) % 3;
    span.open = false;
#endif
}

void Renderer::gpuSpanRelease(GpuSpan& span) {
#if !MODULARITY_OPENGL_ES
    if (span.queries[0][0]) glDeleteQueries(6, &span.queries[0][0]);
#endif
    span = GpuSpan{};
}

namespace VoxelGIHelpers {
unsigned int CompileComputeProgram(const char* path, std::string& error, const char* define) {
#if MODULARITY_OPENGL_ES
    (void)path; (void)define;
    error = "compute shaders are not available on GLES";
    return 0;
#else
    return CompileGiComputeProgram(path, error, define);
#endif
}
} // namespace VoxelGIHelpers
