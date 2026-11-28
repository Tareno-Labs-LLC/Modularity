// 2.5D Camera: perspective-stable pixel art by texel splatting, after dylanebert/texel-splatting
// (MIT, https://github.com/dylanebert/texel-splatting).
//
// Instead of rasterizing the scene straight to the screen, the scene is captured into cubemaps
// from fixed probe origins and every cubemap texel is drawn to the screen as a world-space quad
// (Resources/Shaders/texel_splat_vert.glsl rebuilds the quad from the texel's stored depth, so no
// vertex buffers exist). Cubemaps index by direction, so the texels do not move when the camera
// rotates; the grid probe origin is the camera position snapped to a world grid, so they do not
// move when the camera translates either.
//
// Three probes are kept:
//   * grid probe     - camera position snapped to `gridSize`. Stable; drawn on top.
//   * previous probe - the grid probe from before the last snap. Frozen, only used to dither-
//                      crossfade into the new grid probe so the snap does not pop.
//   * eye probe      - at the camera. Not stable, but sees what the grid probe cannot, so it
//                      fills the holes. Pushed slightly behind the grid probe so the stable
//                      texels win wherever both see the same surface.
//
// Each probe face is an ordinary renderSceneInternal pass (90 degrees, 1:1) into one layer of a
// colour and a depth 2D array texture, so lighting, shadows and materials are exactly the
// engine's. Known limits: mirrors are skipped in the capture, transparent surfaces are baked
// into the face colour without depth, and screen-space effects inside renderSceneInternal
// (SSR, volumetrics) only exist per face; post FX on the final image work as usual.

#include "Rendering.h"
#include "Camera.h"
#include "Profiler.h"

#include <algorithm>
#include <chrono>
#include <cmath>

namespace {

constexpr int kFacesPerProbe = 6;
constexpr int kProbeCount = 3;          // grid slot 0, grid slot 1, eye
constexpr int kEyeProbe = 2;
constexpr int kMinResolution = 32;
constexpr int kMaxResolution = 1024;

// Must match kForward / kUp in texel_splat_vert.glsl. Right is cross(forward, up), which is
// what glm::lookAt uses for a face camera.
const glm::vec3 kFaceForward[kFacesPerProbe] = {
    glm::vec3(1, 0, 0), glm::vec3(-1, 0, 0), glm::vec3(0, 1, 0),
    glm::vec3(0, -1, 0), glm::vec3(0, 0, 1), glm::vec3(0, 0, -1)};
const glm::vec3 kFaceUp[kFacesPerProbe] = {
    glm::vec3(0, 1, 0), glm::vec3(0, 1, 0), glm::vec3(0, 0, -1),
    glm::vec3(0, 0, 1), glm::vec3(0, 1, 0), glm::vec3(0, 1, 0)};

// Round the camera position to the grid. Once an origin exists an axis only moves after the
// camera is clearly past the cell boundary, so hovering on a boundary does not flip every frame.
glm::vec3 SnapProbeOrigin(const glm::vec3& cameraPos, const glm::vec3& currentOrigin,
                          float cell, bool haveCurrent) {
    const glm::vec3 snapped = glm::round(cameraPos / cell) * cell;
    if (!haveCurrent) return snapped;
    glm::vec3 origin = currentOrigin;
    for (int axis = 0; axis < 3; ++axis) {
        if (std::fabs(cameraPos[axis] - currentOrigin[axis]) > cell * 0.55f) {
            origin[axis] = snapped[axis];
        }
    }
    return origin;
}

} // namespace

bool Renderer::ensureTexelSplatTargets(int resolution) {
    TexelSplatState& st = texelSplatState;
    const bool hdr = colorPrecision != RendererColorPrecision::SDR8;
    if (st.fbo != 0 && st.colorArray != 0 && st.depthArray != 0 && st.vao != 0 &&
        st.resolution == resolution && st.hdr == hdr) {
        return true;
    }

    GLint previousFramebuffer = 0;
    GLint previousArray = 0;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &previousFramebuffer);
    glGetIntegerv(GL_TEXTURE_BINDING_2D_ARRAY, &previousArray);

    if (st.fbo == 0) glGenFramebuffers(1, &st.fbo);
    if (st.colorArray == 0) glGenTextures(1, &st.colorArray);
    if (st.depthArray == 0) glGenTextures(1, &st.depthArray);
    if (st.vao == 0) glGenVertexArrays(1, &st.vao);

    const int layers = kFacesPerProbe * kProbeCount;
    auto setSampling = []() {
        glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    };
    glBindTexture(GL_TEXTURE_2D_ARRAY, st.colorArray);
    glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, hdr ? GL_RGBA16F : GL_RGBA8, resolution, resolution,
                 layers, 0, GL_RGBA, hdr ? GL_FLOAT : GL_UNSIGNED_BYTE, nullptr);
    setSampling();
    glBindTexture(GL_TEXTURE_2D_ARRAY, st.depthArray);
    glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_DEPTH24_STENCIL8, resolution, resolution, layers, 0,
                 GL_DEPTH_STENCIL, GL_UNSIGNED_INT_24_8, nullptr);
    setSampling();
    glBindTexture(GL_TEXTURE_2D_ARRAY, static_cast<GLuint>(previousArray));

    st.resolution = resolution;
    st.hdr = hdr;
    st.gridValid = false;
    st.previousValid = false;
    st.transition = 1.0f;

    glBindFramebuffer(GL_FRAMEBUFFER, st.fbo);
    glFramebufferTextureLayer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, st.colorArray, 0, 0);
    glFramebufferTextureLayer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, st.depthArray, 0, 0);
    const bool complete = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(previousFramebuffer));
    if (!complete) {
        std::cerr << "2.5D Camera: probe framebuffer is incomplete, falling back to normal rendering.\n";
        releaseTexelSplat();
        return false;
    }
    return true;
}

void Renderer::releaseTexelSplat() {
    TexelSplatState& st = texelSplatState;
    if (st.fbo) glDeleteFramebuffers(1, &st.fbo);
    if (st.colorArray) glDeleteTextures(1, &st.colorArray);
    if (st.depthArray) glDeleteTextures(1, &st.depthArray);
    if (st.vao) glDeleteVertexArrays(1, &st.vao);
    texelSplatState = TexelSplatState{};
}

bool Renderer::renderTexelSplatScene(const Camera& camera,
                                     const std::vector<SceneObject>& sceneObjects,
                                     int width, int height, bool unbindFramebuffer,
                                     float fovDeg, float nearPlane, float farPlane) {
    if (!defaultShader || width <= 0 || height <= 0) return false;
    MODU_PROFILE_SCOPE("Texel Splat", ProfilerSampleCategory::RenderDetail);

    const TexelSplatSettings& cfg = camera.texelSplat;
    const int resolution = std::clamp(cfg.resolution, kMinResolution, kMaxResolution);
    const float cell = std::max(cfg.gridSize, 0.01f);

    static const std::string splatVert = "Resources/Shaders/texel_splat_vert.glsl";
    static const std::string splatFrag = "Resources/Shaders/texel_splat_frag.glsl";
    Shader* splatShader = getShader(splatVert, splatFrag);
    if (!splatShader || splatShader == defaultShader || splatShader->ID == 0) return false;
    if (!ensureTexelSplatTargets(resolution)) return false;
    TexelSplatState& st = texelSplatState;

    GLint destFramebuffer = 0;
    GLint destViewport[4] = {0, 0, width, height};
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &destFramebuffer);
    glGetIntegerv(GL_VIEWPORT, destViewport);
    const GLboolean scissorWas = glIsEnabled(GL_SCISSOR_TEST);
    const GLboolean blendWas = glIsEnabled(GL_BLEND);
    const GLboolean depthTestWas = glIsEnabled(GL_DEPTH_TEST);
    const GLboolean cullWas = glIsEnabled(GL_CULL_FACE);
    GLboolean depthMaskWas = GL_TRUE;
    glGetBooleanv(GL_DEPTH_WRITEMASK, &depthMaskWas);
    GLint depthFuncWas = GL_LESS;
    glGetIntegerv(GL_DEPTH_FUNC, &depthFuncWas);
    GLint programWas = 0;
    GLint vaoWas = 0;
    GLint activeTextureWas = GL_TEXTURE0;
    glGetIntegerv(GL_CURRENT_PROGRAM, &programWas);
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &vaoWas);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &activeTextureWas);

    // The caller points these at the main view's depth/colour for screen-space effects. The
    // capture faces and the sprite pass have their own targets, and those effects would
    // otherwise sample (and draw over) the wrong image.
    struct PassStateRestore {
        Renderer* renderer = nullptr;
        unsigned int depthTexture = 0;
        unsigned int colorTexture = 0;
        ~PassStateRestore() {
            renderer->sceneDepthTextureForPass = depthTexture;
            renderer->sceneColorTextureForPass = colorTexture;
            renderer->texelSplatPass = TexelSplatPass::None;
            renderer->texelSplatIsolating = false;
        }
    } passRestore{this, sceneDepthTextureForPass, sceneColorTextureForPass};
    sceneDepthTextureForPass = 0;
    sceneColorTextureForPass = 0;
    texelSplatIsolating = cfg.excludeSprites;

    // --- Probe bookkeeping -------------------------------------------------------------
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    const double nowSec = std::chrono::duration<double>(now).count();
    const float dt = st.lastTime < 0.0
        ? 0.0f : static_cast<float>(std::clamp(nowSec - st.lastTime, 0.0, 0.25));
    st.lastTime = nowSec;

    if (st.previousValid) {
        st.transition += dt / std::max(cfg.transitionSeconds, 0.001f);
        if (st.transition >= 1.0f) {
            st.transition = 1.0f;
            st.previousValid = false;
        }
    }

    bool renderGrid = false;
    if (!st.gridValid || st.gridSize != cell) {
        st.gridOrigin = SnapProbeOrigin(camera.position, st.gridOrigin, cell, false);
        st.gridSize = cell;
        st.gridValid = true;
        st.previousValid = false;
        st.transition = 1.0f;
        renderGrid = true;
    } else {
        const glm::vec3 wanted = SnapProbeOrigin(camera.position, st.gridOrigin, cell, true);
        if (wanted != st.gridOrigin) {
            if (cfg.transitionSeconds > 0.001f) {
                // The old grid probe stays frozen in its slot while the new one fades in.
                st.previousOrigin = st.gridOrigin;
                st.previousValid = true;
                st.gridSlot = 1 - st.gridSlot;
                st.transition = 0.0f;
            }
            st.gridOrigin = wanted;
            renderGrid = true;
        } else if (++st.framesSinceGridRender >= static_cast<uint32_t>(std::max(cfg.updateInterval, 1))) {
            renderGrid = true;
        }
    }
    if (renderGrid) st.framesSinceGridRender = 0;

    const bool drawEye = cfg.eyeProbe &&
        (st.previousValid || glm::length(camera.position - st.gridOrigin) > 1e-3f);

    // --- Capture -----------------------------------------------------------------------
    auto renderProbe = [&](int probe, const glm::vec3& origin) {
        glBindFramebuffer(GL_FRAMEBUFFER, st.fbo);
        glViewport(0, 0, resolution, resolution);
        glDisable(GL_SCISSOR_TEST);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glDepthMask(GL_TRUE);
        for (int face = 0; face < kFacesPerProbe; ++face) {
            const int layer = probe * kFacesPerProbe + face;
            glBindFramebuffer(GL_FRAMEBUFFER, st.fbo);
            glFramebufferTextureLayer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, st.colorArray, 0, layer);
            glFramebufferTextureLayer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, st.depthArray, 0, layer);
            glViewport(0, 0, resolution, resolution);
            if (camera.solidBackground) {
                glClearColor(camera.backgroundColor.r, camera.backgroundColor.g,
                             camera.backgroundColor.b, 1.0f);
            } else {
                glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
            }
            glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

            Camera faceCamera = camera;
            faceCamera.texelSplat.enabled = false;
            faceCamera.orthographic = false;
            faceCamera.position = origin;
            faceCamera.front = kFaceForward[face];
            faceCamera.up = kFaceUp[face];
            texelSplatPass = cfg.excludeSprites ? TexelSplatPass::Capture : TexelSplatPass::None;
            renderSceneInternal(faceCamera, sceneObjects, resolution, resolution, false,
                                90.0f, nearPlane, farPlane, false, true);
        }
        texelSplatPass = TexelSplatPass::None;
    };
    if (renderGrid) renderProbe(st.gridSlot, st.gridOrigin);
    if (drawEye) renderProbe(kEyeProbe, camera.position);

    // --- Splat -------------------------------------------------------------------------
    glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(destFramebuffer));
    glViewport(destViewport[0], destViewport[1], destViewport[2], destViewport[3]);
    glDisable(GL_SCISSOR_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    if (camera.solidBackground) {
        // Holes the probes could not fill show the camera's background colour.
        glDepthMask(GL_TRUE);
        glClearColor(camera.backgroundColor.r, camera.backgroundColor.g,
                     camera.backgroundColor.b, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
    }
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LEQUAL);
    glDepthMask(GL_TRUE);
    glDisable(GL_BLEND);
    glDisable(GL_CULL_FACE);

    const glm::mat4 view = camera.getViewMatrix();
    const glm::mat4 projection = BuildCameraProjection(camera, width, height, fovDeg, nearPlane, farPlane);

    splatShader->use();
    splatShader->setMat4("uViewProj", projection * view);
    splatShader->setVec3("uCameraPos", camera.position);
    splatShader->setInt("uRes", resolution);
    splatShader->setFloat("uNear", nearPlane);
    splatShader->setFloat("uFar", farPlane);
    splatShader->setFloat("uPosterBands", static_cast<float>(std::max(cfg.posterizeBands, 0)));
    splatShader->setFloat("uOutline", std::clamp(cfg.outlineStrength, 0.0f, 1.0f));
    splatShader->setFloat("uCrease", std::clamp(cfg.creaseStrength, 0.0f, 1.0f));
    // Without an eye probe the grid probe covers what an eye shift uncovers. A snap can leave
    // the eye up to the hysteresis distance (0.55 cell) from the probe.
    splatShader->setFloat("uBleed", drawEye ? 0.0f : std::max(cfg.gridSize, 0.01f) * 0.6f);
    const float blockDepth = std::clamp(cfg.blockDepth, 0.0f, 4.0f);
    splatShader->setFloat("uBlockDepth", blockDepth);
    splatShader->setFloat("uBlockShade", blockDepth > 0.0f ? std::clamp(cfg.blockShade, 0.0f, 1.0f) : 0.0f);
    splatShader->setInt("uColor", 0);
    splatShader->setInt("uDepth", 1);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D_ARRAY, st.colorArray);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D_ARRAY, st.depthArray);
    glBindVertexArray(st.vao);

    const GLsizei instances = static_cast<GLsizei>(kFacesPerProbe * resolution * resolution);
    auto drawProbe = [&](int probe, const glm::vec3& origin, int role, float depthBias) {
        splatShader->setVec3("uOrigin", origin);
        splatShader->setInt("uLayerBase", probe * kFacesPerProbe);
        splatShader->setFloat("uDepthBias", depthBias);
        splatShader->setInt("uRole", role);
        splatShader->setFloat("uBlend", st.transition);
        glDrawArraysInstanced(GL_TRIANGLE_STRIP, 0, blockDepth > 0.0f ? 14 : 4, instances);
        recordDrawCall();
    };
    // Eye first and furthest back, then the fading-out probe, then the current grid probe.
    if (drawEye) drawProbe(kEyeProbe, camera.position, 0, std::max(cfg.eyeProbeBias, 0.0f));
    if (st.previousValid) drawProbe(1 - st.gridSlot, st.previousOrigin, 2, 0.0f);
    drawProbe(st.gridSlot, st.gridOrigin, st.previousValid ? 1 : 0, 0.0f);

    // --- 2.5D objects ------------------------------------------------------------------
    // Sprites were left out of the capture; draw them now at full resolution. The main view's
    // depth already holds the splatted scene, so they sort against it correctly. Their
    // materials are unlit, so no shadow maps are needed for this pass.
    if (cfg.excludeSprites) {
        Camera spriteCamera = camera;
        spriteCamera.texelSplat.enabled = false;
        spriteCamera.renderShadows = false;
        glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(destFramebuffer));
        glViewport(destViewport[0], destViewport[1], destViewport[2], destViewport[3]);
        texelSplatPass = TexelSplatPass::Sprites;
        renderSceneInternal(spriteCamera, sceneObjects, width, height, false,
                            fovDeg, nearPlane, farPlane, false, false);
        texelSplatPass = TexelSplatPass::None;
    }

    // --- Restore -----------------------------------------------------------------------
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D_ARRAY, 0);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D_ARRAY, 0);
    glActiveTexture(static_cast<GLenum>(activeTextureWas));
    glBindVertexArray(static_cast<GLuint>(vaoWas));
    glUseProgram(static_cast<GLuint>(programWas));
    if (blendWas) glEnable(GL_BLEND); else glDisable(GL_BLEND);
    if (depthTestWas) glEnable(GL_DEPTH_TEST); else glDisable(GL_DEPTH_TEST);
    if (cullWas) glEnable(GL_CULL_FACE); else glDisable(GL_CULL_FACE);
    if (scissorWas) glEnable(GL_SCISSOR_TEST); else glDisable(GL_SCISSOR_TEST);
    glDepthFunc(static_cast<GLenum>(depthFuncWas));
    glDepthMask(depthMaskWas);
    glBindFramebuffer(GL_FRAMEBUFFER, unbindFramebuffer ? 0 : static_cast<GLuint>(destFramebuffer));
    return true;
}
