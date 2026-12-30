#include "MaterialShaderProfile.h"
#include "Rendering.h"
#include "RenderVoxelGIInternal.h"
#include "RenderOptimizationInternal.h"
#include "RenderTerrainInternal.h"
#include "TerrainRuntime.h"
#include "Profiler.h"
#include "InstancerRuntime.h"
#include "ShaderFileWatcher.h"
#include "Modu2DStats.h"
#include "Camera.h"
#include "XR/XRInput.h"
#include "XR/XRSwapchainGL.h"
#if MODULARITY_OPENGL_ES
#include <EGL/egl.h>
#endif
#include "ModelLoader.h"
#include "MaterialSlots.h"
#include "UnityAssetImport.h"
#include "../include/Platform/AssetSource.h"
#include "HardwareProfile.h"
#include "../include/Textures/TextureTranscode.h"
#include <algorithm>
#include <cstdlib>
#include <array>
#include <atomic>
#include <cstring>
#include <future>
#include <optional>
#include <limits>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#define TINYOBJLOADER_IMPLEMENTATION
#include "../include/ThirdParty/tiny_obj_loader.h"


extern float vertices[288];
extern float mirrorPlaneVertices[48];

namespace {
struct Runtime2DRenderCounters {
    uint64_t textureBindCount = 0;
    uint64_t stateBindCount = 0;
};

Runtime2DRenderCounters gRuntime2DRenderCounters;

inline void Runtime2DCountTextureBind() {
    ++gRuntime2DRenderCounters.textureBindCount;
}

inline void Runtime2DCountStateBind() {
    ++gRuntime2DRenderCounters.stateBindCount;
}

constexpr int kUiAtlasPadding = 2;

uint64_t BuildUiAtlasKey(int layer, MaterialProperties::TextureFilter filter) {
    const uint64_t layerBits = static_cast<uint64_t>(static_cast<uint32_t>(layer));
    const uint64_t filterBits = static_cast<uint64_t>(filter == MaterialProperties::TextureFilter::Point ? 1u : 0u);
    return (layerBits << 32) | filterBits;
}

GLint ToGLTextureFilter(MaterialProperties::TextureFilter filter) {
    return filter == MaterialProperties::TextureFilter::Point ? GL_NEAREST : GL_LINEAR;
}

int NextPowerOfTwoAtLeast(int value) {
    int result = 1;
    while (result < value && result < 16384) {
        result <<= 1;
    }
    return result;
}

glm::vec4 BuildUiTargetUvTransform(int x, int y, int width, int height, int textureWidth, int textureHeight) {
    const float invW = 1.0f / static_cast<float>(std::max(1, textureWidth));
    const float invH = 1.0f / static_cast<float>(std::max(1, textureHeight));
    const float safeW = static_cast<float>(std::max(1, width));
    const float safeH = static_cast<float>(std::max(1, height));
    const float uOffset = (static_cast<float>(x) + 0.5f) * invW;
    const float vOffset = 1.0f - (static_cast<float>(y) + safeH - 0.5f) * invH;
    const float uScale = std::max(1.0f, safeW - 1.0f) * invW;
    const float vScale = std::max(1.0f, safeH - 1.0f) * invH;
    return glm::vec4(uScale, vScale, uOffset, vOffset);
}

inline void SetDepthOnlyFramebufferDrawBuffer()
{
#if MODULARITY_OPENGL_ES
    const GLenum noColorAttachments = GL_NONE;
    glDrawBuffers(1, &noColorAttachments);
#else
    glDrawBuffer(GL_NONE);
#endif
}

// Shadow depth storage. GLES 3 only accepts an unsized GL_DEPTH_COMPONENT with
// UNSIGNED_SHORT/INT, so the float upload needs the sized 32F format there;
// without it the shadow framebuffers are incomplete and shadows vanish.
#if MODULARITY_OPENGL_ES
constexpr GLint kShadowDepthInternalFormat = GL_DEPTH_COMPONENT32F;
#else
constexpr GLint kShadowDepthInternalFormat = GL_DEPTH_COMPONENT;
#endif

// "skybox ? skybox->getSettings() : SkyboxSettings{}" mixes an lvalue with a
// prvalue, so it always copies the settings (and their strings), even through a
// const&. Both arms as lvalues avoid that on the per-program/per-draw paths.
static const SkyboxSettings& SkySettingsOrDefault(const Skybox* skybox)
{
    static const SkyboxSettings kDefault{};
    return skybox ? skybox->getSettings() : kDefault;
}

glm::vec4 BuildSpriteUvRect(const SceneObject& obj) {
    if (obj.ui.spriteCustomFramesEnabled &&
        !obj.ui.spriteCustomFrames.empty() &&
        obj.ui.spriteSourceWidth > 0 &&
        obj.ui.spriteSourceHeight > 0) {
        const int frame = std::clamp(obj.ui.spriteSheetFrame, 0, static_cast<int>(obj.ui.spriteCustomFrames.size()) - 1);
        const glm::ivec4 rect = obj.ui.spriteCustomFrames[frame];
        const float invW = 1.0f / static_cast<float>(obj.ui.spriteSourceWidth);
        const float invH = 1.0f / static_cast<float>(obj.ui.spriteSourceHeight);
        const float u0 = rect.x * invW;
        const float vBottom = 1.0f - static_cast<float>(rect.y + rect.w) * invH;
        return glm::vec4(u0, vBottom, rect.z * invW, rect.w * invH);
    }

    if (!obj.ui.spriteSheetEnabled) {
        return glm::vec4(0.0f, 0.0f, 1.0f, 1.0f);
    }

    const int columns = std::max(1, obj.ui.spriteSheetColumns);
    const int rows = std::max(1, obj.ui.spriteSheetRows);
    const int total = std::max(1, columns * rows);
    const int frame = std::clamp(obj.ui.spriteSheetFrame, 0, total - 1);
    const int col = frame % columns;
    const int row = frame / columns;

    const float u0 = static_cast<float>(col) / static_cast<float>(columns);
    const float v0 = 1.0f - static_cast<float>(row + 1) / static_cast<float>(rows);
    const float uSize = 1.0f / static_cast<float>(columns);
    const float vSize = 1.0f / static_cast<float>(rows);
    return glm::vec4(u0, v0, uSize, vSize);
}

bool HasDefaultSpriteUvRect(const SceneObject& obj) {
    const glm::vec4 uvRect = BuildSpriteUvRect(obj);
    return std::abs(uvRect.x) <= 1e-5f &&
           std::abs(uvRect.y) <= 1e-5f &&
           std::abs(uvRect.z - 1.0f) <= 1e-5f &&
           std::abs(uvRect.w - 1.0f) <= 1e-5f;
}

bool HasMeaningfulSpriteFrameScales(const UIElementComponent& ui) {
    if (ui.spriteCustomFrameScales.size() != ui.spriteCustomFrames.size() ||
        ui.spriteCustomFrameScales.empty()) {
        return false;
    }
    for (const glm::vec2& scale : ui.spriteCustomFrameScales) {
        if (std::abs(scale.x - 1.0f) > 0.0001f ||
            std::abs(scale.y - 1.0f) > 0.0001f) {
            return true;
        }
    }
    return false;
}

glm::vec2 ResolveSpriteFrameScale(const UIElementComponent& ui) {
    if (!ui.spriteCustomFramesEnabled || ui.spriteCustomFrames.empty()) {
        return glm::vec2(1.0f);
    }

    const int frameCount = static_cast<int>(ui.spriteCustomFrames.size());
    const int frame = std::clamp(ui.spriteSheetFrame, 0, frameCount - 1);
    if (HasMeaningfulSpriteFrameScales(ui)) {
        const glm::vec2 authored = ui.spriteCustomFrameScales[static_cast<size_t>(frame)];
        return glm::vec2(std::max(0.01f, authored.x), std::max(0.01f, authored.y));
    }

    const glm::ivec4& referenceRect = ui.spriteCustomFrames.front();
    const glm::ivec4& frameRect = ui.spriteCustomFrames[static_cast<size_t>(frame)];
    const float referenceWidth = static_cast<float>(std::max(1, referenceRect.z));
    const float referenceHeight = static_cast<float>(std::max(1, referenceRect.w));
    return glm::vec2(static_cast<float>(std::max(1, frameRect.z)) / referenceWidth,
                     static_cast<float>(std::max(1, frameRect.w)) / referenceHeight);
}

// 2.5D objects for the 2.5D Camera: quad sprites and Sprite25D objects. They are kept out of the
// texel-splat capture and drawn crisp over it.
bool IsTexelSplatSpriteObject(const SceneObject& obj) {
    return obj.type == ObjectType::Sprite25D ||
           (obj.hasRenderer && obj.renderType == RenderType::Sprite);
}

bool IsMaskedSprite25DUiLayerObject(const SceneObject& obj) {
    return obj.type == ObjectType::Sprite25D &&
           obj.hasUI &&
           (obj.ui.type == UIElementType::Image || obj.ui.type == UIElementType::Sprite2D);
}

bool ProjectSprite25DProxyHalfSizeNdc(const SceneObject& obj,
                                      const glm::mat4& view,
                                      const glm::mat4& proj,
                                      float viewportWidth,
                                      float viewportHeight,
                                      glm::vec2& outHalfSizeNdc) {
    const glm::mat4 invView = glm::inverse(view);
    glm::vec3 cameraRight = glm::vec3(invView[0]);
    glm::vec3 cameraUp = glm::vec3(invView[1]);
    if (glm::dot(cameraRight, cameraRight) <= 1e-6f ||
        glm::dot(cameraUp, cameraUp) <= 1e-6f) {
        return false;
    }
    cameraRight = glm::normalize(cameraRight);
    cameraUp = glm::normalize(cameraUp);

    const glm::vec2 frameScale = ResolveSpriteFrameScale(obj.ui);
    const glm::vec2 objectScale = glm::max(glm::abs(glm::vec2(obj.scale.x, obj.scale.y)), glm::vec2(0.01f));
    const glm::vec2 baseSize = glm::max(obj.ui.size, glm::vec2(0.01f)) * frameScale * objectScale;
    const glm::vec2 worldHalfExtents = baseSize * 0.005f;

    auto projectNdc = [&](const glm::vec3& point, glm::vec3& outNdc) {
        const glm::vec4 clip = proj * view * glm::vec4(point, 1.0f);
        if (clip.w <= 0.0f || std::abs(clip.w) <= 1e-5f) {
            return false;
        }
        outNdc = glm::vec3(clip) / clip.w;
        return true;
    };

    glm::vec3 centerNdc(0.0f);
    glm::vec3 rightNdc(0.0f);
    glm::vec3 upNdc(0.0f);
    if (!projectNdc(obj.position, centerNdc) ||
        !projectNdc(obj.position + cameraRight * worldHalfExtents.x, rightNdc) ||
        !projectNdc(obj.position + cameraUp * worldHalfExtents.y, upNdc)) {
        return false;
    }

    const float minHalfWidthNdc = 1.0f / std::max(1.0f, viewportWidth);
    const float minHalfHeightNdc = 1.0f / std::max(1.0f, viewportHeight);
    outHalfSizeNdc = glm::vec2(std::max(minHalfWidthNdc, std::abs(rightNdc.x - centerNdc.x)),
                               std::max(minHalfHeightNdc, std::abs(upNdc.y - centerNdc.y)));
    return true;
}

glm::vec4 BuildSurfaceUvTransform(const SceneObject* obj, const MaterialProperties& material) {
    glm::vec2 tiling = material.uvTiling;
    glm::vec2 offset = material.uvOffset;

    if (obj != nullptr &&
        obj->runtimeHasAlbedoTextureOverride &&
        obj->runtimeAlbedoTextureOverrideId != 0 &&
        obj->runtimeAlbedoTextureFlipX) {
        offset.x += tiling.x;
        tiling.x = -tiling.x;
    }
    if (obj != nullptr &&
        obj->runtimeHasAlbedoTextureOverride &&
        obj->runtimeAlbedoTextureOverrideId != 0 &&
        obj->runtimeAlbedoTextureFlipY) {
        offset.y += tiling.y;
        tiling.y = -tiling.y;
    }

    return glm::vec4(tiling, offset);
}

glm::mat4 BuildSceneObjectModelMatrix(const SceneObject& obj, const glm::vec3* cameraPosition = nullptr, const glm::vec3* cameraUp = nullptr) {
    glm::mat4 model = glm::mat4(1.0f);
    model = glm::translate(model, obj.position);

    if (obj.renderType == RenderType::Sprite && obj.faceCamera && cameraPosition != nullptr) {
        glm::vec3 forward = *cameraPosition - obj.position;
        if (glm::dot(forward, forward) < 1e-6f) {
            forward = glm::vec3(0.0f, 0.0f, 1.0f);
        } else {
            forward = glm::normalize(forward);
        }

        glm::vec3 up = (cameraUp != nullptr && glm::dot(*cameraUp, *cameraUp) > 1e-6f)
            ? glm::normalize(*cameraUp)
            : glm::vec3(0.0f, 1.0f, 0.0f);
        glm::vec3 right = glm::cross(up, forward);
        if (glm::dot(right, right) < 1e-6f) {
            up = glm::vec3(0.0f, 0.0f, 1.0f);
            right = glm::cross(up, forward);
        }
        right = glm::normalize(right);
        up = glm::normalize(glm::cross(forward, right));

        const glm::vec3 signedScale = obj.scale;
        const glm::vec3 absScale = glm::max(glm::abs(signedScale), glm::vec3(0.0001f));
        model[0] = glm::vec4(right * absScale.x * (signedScale.x < 0.0f ? -1.0f : 1.0f), 0.0f);
        model[1] = glm::vec4(up * absScale.y * (signedScale.y < 0.0f ? -1.0f : 1.0f), 0.0f);
        model[2] = glm::vec4(forward * absScale.z * (signedScale.z < 0.0f ? -1.0f : 1.0f), 0.0f);
        return model;
    }

    model = glm::rotate(model, glm::radians(obj.rotation.x), glm::vec3(1.0f, 0.0f, 0.0f));
    model = glm::rotate(model, glm::radians(obj.rotation.y), glm::vec3(0.0f, 1.0f, 0.0f));
    model = glm::rotate(model, glm::radians(obj.rotation.z), glm::vec3(0.0f, 0.0f, 1.0f));
    model = glm::scale(model, obj.scale);
    return model;
}

PostFXSettings MakeNeutralPostFXSettings() {
    PostFXSettings settings;
    settings.enabled = false;
    settings.isGlobal = true;
    settings.priority = 0.0f;
    settings.blendWeight = 1.0f;
    settings.blendRadius = 4.0f;
    settings.hdrEnabled = true;
    settings.toneMapper = PostFXToneMapper::ACES;
    settings.whitePoint = 4.0f;
    settings.gamma = 2.2f;
    settings.bloomEnabled = false;
    settings.bloomThreshold = 1.0f;
    settings.bloomSoftKnee = 0.25f;
    settings.bloomIntensity = 0.0f;
    settings.bloomRadius = 1.0f;
    settings.colorAdjustEnabled = false;
    settings.exposure = 0.0f;
    settings.contrast = 1.0f;
    settings.saturation = 1.0f;
    settings.colorFilter = glm::vec3(1.0f);
    settings.motionBlurEnabled = false;
    settings.motionBlurStrength = 0.0f;
    settings.motionBlurThreshold = 0.04f;
    settings.motionBlurClamp = 0.35f;
    settings.vignetteEnabled = false;
    settings.lensFlareEnabled = false;
    settings.vignetteIntensity = 0.0f;
    settings.vignetteSmoothness = 0.25f;
    settings.chromaticAberrationEnabled = false;
    settings.chromaticAmount = 0.0f;
    settings.sharpenEnabled = false;
    settings.sharpenStrength = 0.0f;
    settings.ambientOcclusionEnabled = false;
    settings.aoRadius = 0.0035f;
    settings.aoStrength = 0.0f;
    settings.ditherEnabled = false;
    settings.ditherIntensity = 0.0f;
    settings.ditherColorBits = 8;
    settings.ditherDarkAdjustment = 0.0f;
    settings.ditherPixelation = 0.0f;
    settings.ditherSize = 1.0f;
    settings.ditherContrast = 0.35f;
    settings.ditherOffset = 0.0f;
    settings.ditherPalette = PostFXDitherPalette::FullColor;
    settings.ditherPattern = PostFXDitherPattern::HybridPS1;
    settings.staticEnabled = false;
    settings.staticIntensity = 0.0f;
    settings.staticGrainScale = 1.0f;
    settings.staticDarkAreaInfluence = 0.0f;
    settings.staticSpeed = 0.0f;
    settings.staticMonochrome = false;
    settings.staticSparkle = 0.0f;
    settings.staticDistortionEnabled = false;
    settings.staticDistortionHorizontalJitterAmount = 0.0f;
    settings.staticDistortionLineDensity = 128.0f;
    settings.staticDistortionGlitchFrequency = 0.0f;
    settings.staticDistortionStrength = 0.0f;
    settings.lensDistortionEnabled = false;
    settings.lensDistortionAmount = 0.0f;
    settings.lensDistortionEdgeFalloff = 0.75f;
    settings.lensDistortionCenterOffset = glm::vec2(0.0f);
    settings.lensDistortionEdgeVignetteEnabled = false;
    settings.lensDistortionEdgeVignetteIntensity = 0.0f;
    settings.lensDistortionEdgeVignetteRadius = 0.9f;
    settings.lensDistortionEdgeVignetteSoftness = 0.25f;
    settings.lensDistortionEdgeVignetteColor = glm::vec3(0.0f);
    settings.pixelationEnabled = false;
    settings.pixelationSize = 1.0f;
    settings.posterizeEnabled = false;
    settings.posterizeLevels = 8;
    settings.scanlinesEnabled = false;
    settings.scanlinesIntensity = 0.0f;
    settings.scanlinesDensity = 1.0f;
    settings.scanlinesSpeed = 0.0f;
    settings.vhsOverlayEnabled = false;
    settings.vhsOverlayOpacity = 0.0f;
    settings.vhsOverlayScanlineStrength = 0.0f;
    settings.vhsOverlayTapeNoise = 0.0f;
    settings.vhsOverlayChromaBleed = 0.0f;
    settings.vhsOverlayBottomNoiseBandHeight = 0.0f;
    settings.vhsOverlayBottomNoiseBandIntensity = 0.0f;
    settings.vhsOverlayDistortionStrength = 0.0f;
    settings.vhsOverlayAnimationSpeed = 0.0f;
    settings.vhsOverlayColorBleed = 0.0f;
    settings.vhsOverlayBanding = 0.0f;
    settings.vhsOverlaySignalMode = PostFXVhsSignalMode::VhsSP;
    settings.vhsOverlayDropouts = 0.0f;
    settings.wavyEnabled = false;
    settings.wavyAmplitude = 0.0f;
    settings.wavyFrequency = 16.0f;
    settings.wavySpeed = 0.0f;
    settings.wavyVertical = false;
    return settings;
}

void AttenuatePostFXStrengths(PostFXSettings& settings, float weight) {
    const float t = glm::clamp(weight, 0.0f, 1.0f);
    settings.bloomIntensity *= t;
    settings.exposure *= t;
    settings.contrast = glm::mix(1.0f, settings.contrast, t);
    settings.saturation = glm::mix(1.0f, settings.saturation, t);
    settings.colorFilter = glm::mix(glm::vec3(1.0f), settings.colorFilter, t);
    settings.motionBlurStrength *= t;
    settings.vignetteIntensity *= t;
    settings.chromaticAmount *= t;
    settings.sharpenStrength *= t;
    settings.aoStrength *= t;

    settings.ditherIntensity *= t;
    settings.ditherColorBits = std::clamp(
        static_cast<int>(std::round(glm::mix(
            8.0f, static_cast<float>(settings.ditherColorBits), t))),
        1, 8);
    settings.ditherDarkAdjustment *= t;
    settings.ditherPixelation *= t;
    settings.ditherSize = glm::mix(1.0f, settings.ditherSize, t);
    settings.ditherContrast *= t;
    settings.ditherOffset *= t;

    settings.staticIntensity *= t;
    settings.staticDarkAreaInfluence *= t;
    settings.staticSparkle *= t;
    settings.staticDistortionHorizontalJitterAmount *= t;
    settings.staticDistortionGlitchFrequency *= t;
    settings.staticDistortionStrength *= t;

    settings.lensDistortionAmount *= t;
    settings.lensDistortionCenterOffset *= t;
    settings.lensDistortionEdgeVignetteIntensity *= t;
    settings.pixelationSize = glm::mix(1.0f, settings.pixelationSize, t);
    settings.posterizeLevels = std::clamp(
        static_cast<int>(std::round(glm::mix(
            64.0f, static_cast<float>(settings.posterizeLevels), t))),
        2, 64);
    settings.scanlinesIntensity *= t;

    settings.vhsOverlayOpacity *= t;
    settings.vhsOverlayScanlineStrength *= t;
    settings.vhsOverlayTapeNoise *= t;
    settings.vhsOverlayChromaBleed *= t;
    settings.vhsOverlayBottomNoiseBandHeight *= t;
    settings.vhsOverlayBottomNoiseBandIntensity *= t;
    settings.vhsOverlayDistortionStrength *= t;
    settings.vhsOverlayColorBleed *= t;
    settings.vhsOverlayBanding *= t;
    settings.vhsOverlayDropouts *= t;
    settings.wavyAmplitude *= t;
}

float ComputePostFXVolumeSpatialWeight(const SceneObject& obj, const glm::vec3& cameraPosition) {
    if (!obj.hasPostFX || !obj.postFx.enabled) return 0.0f;

    if (obj.postFx.isGlobal) return 1.0f;

    SceneObject safeObj = obj;
    safeObj.scale.x = (std::abs(safeObj.scale.x) < 0.001f) ? (safeObj.scale.x < 0.0f ? -0.001f : 0.001f) : safeObj.scale.x;
    safeObj.scale.y = (std::abs(safeObj.scale.y) < 0.001f) ? (safeObj.scale.y < 0.0f ? -0.001f : 0.001f) : safeObj.scale.y;
    safeObj.scale.z = (std::abs(safeObj.scale.z) < 0.001f) ? (safeObj.scale.z < 0.0f ? -0.001f : 0.001f) : safeObj.scale.z;
    glm::mat4 world = BuildSceneObjectModelMatrix(safeObj);
    glm::mat4 invWorld = glm::inverse(world);
    glm::vec3 local = glm::vec3(invWorld * glm::vec4(cameraPosition, 1.0f));
    glm::vec3 halfExtents(0.5f);
    glm::vec3 delta = glm::max(glm::abs(local) - halfExtents, glm::vec3(0.0f));
    float distance = glm::length(delta);
    if (!std::isfinite(distance)) return 0.0f;
    if (distance <= 0.0f) return 1.0f;

    float blendRadius = std::max(obj.postFx.blendRadius, 0.001f);
    float falloff = 1.0f - glm::clamp(distance / blendRadius, 0.0f, 1.0f);
    return falloff;
}

int CountEnabledPostEffects(const PostFXSettings& settings) {
    int count = 0;
    count += settings.hdrEnabled ? 1 : 0;
    count += settings.bloomEnabled ? 1 : 0;
    count += settings.colorAdjustEnabled ? 1 : 0;
    count += settings.motionBlurEnabled ? 1 : 0;
    count += settings.vignetteEnabled ? 1 : 0;
    count += settings.lensFlareEnabled ? 1 : 0;
    count += settings.chromaticAberrationEnabled ? 1 : 0;
    count += settings.sharpenEnabled ? 1 : 0;
    count += settings.ambientOcclusionEnabled ? 1 : 0;
    count += settings.ditherEnabled ? 1 : 0;
    count += settings.staticEnabled ? 1 : 0;
    count += settings.staticDistortionEnabled ? 1 : 0;
    count += settings.lensDistortionEnabled ? 1 : 0;
    count += settings.pixelationEnabled ? 1 : 0;
    count += settings.posterizeEnabled ? 1 : 0;
    count += settings.scanlinesEnabled ? 1 : 0;
    count += settings.vhsOverlayEnabled ? 1 : 0;
    count += settings.wavyEnabled ? 1 : 0;
    return count;
}

bool HasMeaningfulToneMapping(const PostFXSettings& settings) {
    constexpr float kWhitePointDefault = 4.0f;
    constexpr float kGammaDefault = 2.2f;
    if (settings.hdrEnabled) {
        return true;
    }
    return settings.toneMapper != PostFXToneMapper::ACES ||
           std::fabs(settings.whitePoint - kWhitePointDefault) > 0.0001f ||
           std::fabs(settings.gamma - kGammaDefault) > 0.0001f;
}

static inline bool moduRenderContextLive() {
#ifdef __ANDROID__
    return true;
#else
    return glfwGetCurrentContext() != nullptr;
#endif
}

struct FrustumPlanes {
    std::array<glm::vec4, 6> planes;
};

FrustumPlanes BuildFrustumPlanes(const glm::mat4& viewProjection) {
    FrustumPlanes frustum{};
    glm::mat4 rows = glm::transpose(viewProjection);
    frustum.planes[0] = rows[3] + rows[0];
    frustum.planes[1] = rows[3] - rows[0];
    frustum.planes[2] = rows[3] + rows[1];
    frustum.planes[3] = rows[3] - rows[1];
    frustum.planes[4] = rows[3] + rows[2];
    frustum.planes[5] = rows[3] - rows[2];

    for (glm::vec4& plane : frustum.planes) {
        float len = glm::length(glm::vec3(plane));
        if (len > 1e-5f) {
            plane /= len;
        }
    }

    return frustum;
}

bool SphereInsideFrustum(const FrustumPlanes& frustum, const glm::vec3& center, float radius) {
    for (const glm::vec4& plane : frustum.planes) {
        if (glm::dot(glm::vec3(plane), center) + plane.w < -radius) {
            return false;
        }
    }
    return true;
}

bool IsFiniteVec3(const glm::vec3& value) {
    return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z);
}

uint64_t HashStringFNV1a(const std::string& value) {
    uint64_t hash = 1469598103934665603ull;
    for (unsigned char c : value) {
        hash ^= static_cast<uint64_t>(c);
        hash *= 1099511628211ull;
    }
    return hash;
}

// Skinned meshes flagged "Never Cull" (Skeletal Animation component) skip view culling.
inline bool IsNeverCulled(const SceneObject& obj) {
    return obj.hasSkeletalAnimation && obj.skeletal.enabled && obj.skeletal.alwaysRender;
}

bool TryGetObjectLocalBounds(const SceneObject& obj, glm::vec3& outCenter, glm::vec3& outExtents) {
    outCenter = glm::vec3(0.0f);
    switch (obj.renderType) {
        case RenderType::Cube:
            outExtents = glm::vec3(0.5f);
            return true;
        case RenderType::Sphere:
            outExtents = glm::vec3(0.5f);
            return true;
        case RenderType::Capsule:
            outExtents = glm::vec3(0.25f, 0.75f, 0.25f);
            return true;
        case RenderType::Plane:
        case RenderType::Mirror:
        case RenderType::Sprite:
            outExtents = glm::vec3(0.5f, 0.5f, 0.05f);
            return true;
        case RenderType::Torus:
            outExtents = glm::vec3(0.5f, 0.15f, 0.5f);
            return true;
        case RenderType::OBJMesh:
            if (obj.meshId >= 0) {
                if (const auto* meshInfo = g_objLoader.getMeshInfo(obj.meshId)) {
                    if (IsFiniteVec3(meshInfo->boundsMin) && IsFiniteVec3(meshInfo->boundsMax)) {
                        outCenter = (meshInfo->boundsMin + meshInfo->boundsMax) * 0.5f;
                        outExtents = glm::max((meshInfo->boundsMax - meshInfo->boundsMin) * 0.5f,
                                              glm::vec3(0.001f));
                        return true;
                    }
                }
            }
            break;
        case RenderType::Model:
            // Skinned: the box around the current pose (Engine::updateSkinningMatrices), not the
            // bind pose, which an animated or IK-driven limb can leave entirely.
            if (obj.hasSkeletalAnimation && obj.skeletal.enabled && obj.skeletal.poseBoundsValid) {
                outCenter = (obj.skeletal.poseBoundsMin + obj.skeletal.poseBoundsMax) * 0.5f;
                outExtents = glm::max((obj.skeletal.poseBoundsMax - obj.skeletal.poseBoundsMin) * 0.5f,
                                      glm::vec3(0.001f));
                return true;
            }
            if (obj.meshId >= 0) {
                if (const auto* meshInfo = getModelLoader().getMeshInfo(obj.meshId)) {
                    if (IsFiniteVec3(meshInfo->boundsMin) && IsFiniteVec3(meshInfo->boundsMax)) {
                        glm::vec3 lo = meshInfo->boundsMin;
                        glm::vec3 hi = meshInfo->boundsMax;
                        meshInfo->expandBoundsForBlendShapes(obj.blendShapes, lo, hi);
                        outCenter = (lo + hi) * 0.5f;
                        outExtents = glm::max((hi - lo) * 0.5f, glm::vec3(0.001f));
                        return true;
                    }
                }
            }
            break;
        case RenderType::None:
            break;
    }

    return false;
}

// Swaying crowns move past the mesh's static bounds, so cull spheres and boxes
// for project shader objects grow by 15% of their radius plus half a metre.
inline float ProjectWindPaddedRadius(float radius) {
    return radius * 1.15f + 0.5f;
}

bool TryComputeObjectCullSphere(const SceneObject& obj, const glm::mat4& model,
                                glm::vec3& outCenter, float& outRadius) {
    glm::vec3 localCenter(0.0f);
    glm::vec3 localExtents(0.0f);
    if (!TryGetObjectLocalBounds(obj, localCenter, localExtents)) {
        return false;
    }

    outCenter = glm::vec3(model * glm::vec4(localCenter, 1.0f));
    glm::vec3 scaledExtents(
        localExtents.x * glm::length(glm::vec3(model[0])),
        localExtents.y * glm::length(glm::vec3(model[1])),
        localExtents.z * glm::length(glm::vec3(model[2])));
    outRadius = glm::length(scaledExtents);
    if (obj.material.usesProjectShader()) {
        outRadius = ProjectWindPaddedRadius(outRadius);
    }
    return std::isfinite(outRadius) && outRadius > 0.0f;
}

// ---- Mirror (MirrorV2 port) helpers -----------------------------------------------------
// The built-in mirror quad lies in its local XY plane facing +Z (mirrorPlaneVertices).
struct MirrorPlane {
    glm::vec3 point{0.0f};
    glm::vec3 normal{0.0f, 0.0f, 1.0f};
    glm::vec3 corners[4];   // world space, for the closest-point distance
};

bool BuildMirrorPlane(const glm::mat4& model, MirrorPlane& out) {
    const glm::mat3 normalMatrix = glm::transpose(glm::inverse(glm::mat3(model)));
    glm::vec3 n = normalMatrix * glm::vec3(0.0f, 0.0f, 1.0f);
    const float len = glm::length(n);
    if (!(len > 1e-6f) || !std::isfinite(len)) return false;
    out.normal = n / len;
    out.point = glm::vec3(model * glm::vec4(0.0f, 0.0f, 0.0f, 1.0f));
    const glm::vec2 local[4] = {{-0.5f, -0.5f}, {0.5f, -0.5f}, {0.5f, 0.5f}, {-0.5f, 0.5f}};
    for (int i = 0; i < 4; ++i) {
        out.corners[i] = glm::vec3(model * glm::vec4(local[i], 0.0f, 1.0f));
    }
    return std::isfinite(out.point.x) && std::isfinite(out.point.y) && std::isfinite(out.point.z);
}

// Distance from p to the (parallelogram) mirror quad: MirrorSurface.ClosestPoint.
float MirrorQuadDistance(const MirrorPlane& plane, const glm::vec3& p) {
    const glm::vec3 origin = plane.corners[0];
    const glm::vec3 ex = plane.corners[1] - origin;
    const glm::vec3 ey = plane.corners[3] - origin;
    const glm::vec3 d = p - origin;
    const float lx = glm::dot(ex, ex);
    const float ly = glm::dot(ey, ey);
    const float u = lx > 1e-12f ? glm::clamp(glm::dot(d, ex) / lx, 0.0f, 1.0f) : 0.0f;
    const float v = ly > 1e-12f ? glm::clamp(glm::dot(d, ey) / ly, 0.0f, 1.0f) : 0.0f;
    return glm::length(p - (origin + ex * u + ey * v));
}

// Reflection about the plane dot(n, x) + d = 0 (MirrorRenderer.CalculateReflectionMatrix).
glm::mat4 MirrorReflectionMatrix(const glm::vec3& n, float d) {
    glm::mat4 r(1.0f);
    r[0][0] = 1.0f - 2.0f * n.x * n.x; r[1][0] = -2.0f * n.x * n.y;        r[2][0] = -2.0f * n.x * n.z;        r[3][0] = -2.0f * d * n.x;
    r[0][1] = -2.0f * n.y * n.x;        r[1][1] = 1.0f - 2.0f * n.y * n.y; r[2][1] = -2.0f * n.y * n.z;        r[3][1] = -2.0f * d * n.y;
    r[0][2] = -2.0f * n.z * n.x;        r[1][2] = -2.0f * n.z * n.y;        r[2][2] = 1.0f - 2.0f * n.z * n.z; r[3][2] = -2.0f * d * n.z;
    return r;
}

// Replaces the projection's near plane with clipPlane (camera space, visible side positive):
// Lengyel's oblique frustum, as MirrorRenderer.MakeProjectionMatrixOblique. Only the z row
// changes, so the x/y mapping - and with it the screen-space lookup on the mirror - is the
// same as the unclipped projection's.
glm::mat4 MirrorObliqueProjection(glm::mat4 projection, const glm::vec4& clipPlane) {
    auto sgn = [](float a) { return a > 0.0f ? 1.0f : (a < 0.0f ? -1.0f : 0.0f); };
    if (std::abs(projection[0][0]) < 1e-8f || std::abs(projection[1][1]) < 1e-8f ||
        std::abs(projection[3][2]) < 1e-8f) {
        return projection;
    }
    glm::vec4 q;
    q.x = (sgn(clipPlane.x) + projection[2][0]) / projection[0][0];
    q.y = (sgn(clipPlane.y) + projection[2][1]) / projection[1][1];
    q.z = -1.0f;
    q.w = (1.0f + projection[2][2]) / projection[3][2];
    const float denom = glm::dot(clipPlane, q);
    if (std::abs(denom) < 1e-8f || !std::isfinite(denom)) return projection;
    const glm::vec4 c = clipPlane * (2.0f / denom);
    projection[0][2] = c.x;
    projection[1][2] = c.y;
    projection[2][2] = c.z + 1.0f;
    projection[3][2] = c.w;
    return projection;
}

// MirrorSurface.UpdateMaterial's _DistanceBlend.
float MirrorDistanceBlend(const MirrorSettings& settings, int depth, int recursions, float distance) {
    const float maxDistance = std::max(settings.maxRenderDistance, 0.0f);
    const float fadeSpan = maxDistance * glm::clamp(settings.fadeDistance, 0.0f, 1.0f);
    float blend = 0.0f;
    const float intoFade = distance - (maxDistance - fadeSpan);
    if (fadeSpan > 1e-5f) blend = glm::clamp(1.0f - intoFade / fadeSpan, 0.0f, 1.0f);
    else blend = intoFade <= 0.0f ? 1.0f : 0.0f;
    blend *= glm::clamp(settings.maxBlend, 0.0f, 1.0f);
    if (settings.recursiveDarkening && depth > 1 && recursions > 0) {
        // AnimationCurve.EaseInOut(0, 0, 1, 1) is a smoothstep.
        const float t = glm::clamp(1.0f - static_cast<float>(depth - 1) / static_cast<float>(recursions), 0.0f, 1.0f);
        blend = t * t * (3.0f - 2.0f * t);
    }
    return blend;
}

uint64_t HashCombine64(uint64_t seed, uint64_t value) {
    seed ^= value + 0x9e3779b97f4a7c15ull + (seed << 6) + (seed >> 2);
    return seed;
}

uint64_t HashString64(const std::string& value) {
    return std::hash<std::string>{}(value);
}

uint64_t HashFloat64(float value) {
    uint32_t bits = 0;
    static_assert(sizeof(bits) == sizeof(value));
    std::memcpy(&bits, &value, sizeof(bits));
    return static_cast<uint64_t>(bits);
}

const std::vector<float>& GetPrimitiveTriangleVertices(RenderType type) {
    static const std::vector<float> cubeVerts(std::begin(vertices), std::end(vertices));
    static const std::vector<float> planeVerts(std::begin(mirrorPlaneVertices), std::end(mirrorPlaneVertices));
    static const std::vector<float> sphereVerts = generateSphere();
    static const std::vector<float> capsuleVerts = generateCapsule();
    static const std::vector<float> torusVerts = generateTorus();

    switch (type) {
        case RenderType::Cube: return cubeVerts;
        case RenderType::Sphere: return sphereVerts;
        case RenderType::Capsule: return capsuleVerts;
        case RenderType::Plane: return planeVerts;
        case RenderType::Torus: return torusVerts;
        default: return planeVerts;
    }
}

// Project shader profiles supply programs and typed material uniforms.
enum class ProjectModel : uint8_t { None = 0 };
using ProjectPrograms = MaterialShaderProfile;
const ProjectPrograms& GetProjectPrograms(ProjectModel model) {
    return GetMaterialShaderProfile(static_cast<uint8_t>(model));
}
bool ProfileUsesArrays(ProjectModel model) { return GetProjectPrograms(model).textureArrays; }
bool ProfileTwoSided(ProjectModel model) { return GetProjectPrograms(model).twoSided; }
constexpr int kProjectArrayAlbedoUnit = 20;
constexpr int kProjectArrayNormalUnit = 21;
bool ProjectArraysAvailable() {
    static std::atomic<int> latched{-1};
    int value=latched.load(std::memory_order_relaxed);
    if(value<0) {
        const auto& info=Modularity::HardwareProfile::Static(); if(info.glRenderer.empty()) return false;
        value=info.maxTextureImageUnits>=22 ? 1 : 0; latched.store(value,std::memory_order_relaxed);
    }
    return value==1;
}
inline bool ObjectIsGpuSkinned(const SceneObject& obj) {
    return obj.hasSkeletalAnimation && obj.skeletal.enabled && obj.skeletal.useGpuSkinning;
}
bool SameProjectShaderStage(const std::string& a, const std::string& b) {
    auto absolute=[](const std::string& path) { return !path.empty() &&
        (path[0]=='/' || path[0]=='\\' || (path.size()>1 && path[1]==':')); };
    size_t ai=0,bi=0;
    if(a.size()!=b.size()) {
        if(a.size()>b.size() && !absolute(b)) ai=a.size()-b.size();
        else if(b.size()>a.size() && !absolute(a)) bi=b.size()-a.size();
        else return false;
        if(ai && a[ai-1]!='/' && a[ai-1]!='\\') return false;
        if(bi && b[bi-1]!='/' && b[bi-1]!='\\') return false;
    }
    while(ai<a.size() && bi<b.size()) {
        const char ac=a[ai]=='\\' ? '/' : a[ai];
        const char bc=b[bi]=='\\' ? '/' : b[bi];
        if(ac!=bc) return false;
        ++ai; ++bi;
    }
    return ai==a.size() && bi==b.size();
}
ProjectModel ResolveProjectModel(const MaterialProperties& material,const std::string& vertPath,
                                const std::string& fragPath,bool gpuSkinned) {
    const uint8_t id=material.shaderParameters.profileId;
    if(!id || gpuSkinned) return ProjectModel::None;
    const auto& profile=GetMaterialShaderProfile(id);
    if((!vertPath.empty() && !SameProjectShaderStage(vertPath,profile.vert))||
       (!fragPath.empty() && !SameProjectShaderStage(fragPath,profile.frag))) return ProjectModel::None;
    if(profile.textureArrays && !ProjectArraysAvailable()) return ProjectModel::None;
    return static_cast<ProjectModel>(id);
}
ProjectModel ResolveProjectModel(const SceneObject& obj) {
    return ResolveProjectModel(obj.material,obj.vertexShaderPath,obj.fragmentShaderPath,ObjectIsGpuSkinned(obj));
}
// Instancer LOD fade for project foliage (CTI leaves shrink toward their pivots before the
// instancer LOD-switches or culls a tree, the port of CTI's unity_LODFade leaf scale). The
// vertex stage rebuilds the exact cull sphere gather() tested, so the fade completes at the
// same distance the CPU switches or drops the instance:
//   ctiLodInvRel  inverse of the template part's matrix relative to the instance, so
//                 model * ctiLodInvRel is the instance matrix gather() culled with
//   ctiLodSphere  xyz cull-sphere centre in instance space, w its unscaled radius
//                 (negative: the radius is wind-padded like ProjectWindPaddedRadius)
//   ctiLodFade    x LOD-switch distance, y its fade band (0 = none; flagged leaves only),
//                 z max draw distance, w its fade band (0 = none; every leaf)
//   ctiLodCamera  the position gather() measured from (centre eye in stereo, the scene
//                 camera in shadow passes, so shadows shrink with the visible leaves)
// All zero means "off": regular scene objects and non-foliage project shaders.
struct CtiLodFadeData {
    glm::mat4 invRel{1.0f};
    glm::vec4 sphere{0.0f};
    glm::vec4 fade{0.0f};
};
void UploadCtiLodFade(Shader* program, const CtiLodFadeData* data, const glm::vec3& camera) {
    static const CtiLodFadeData kOff{};
    const CtiLodFadeData& d = data ? *data : kOff;
    program->setMat4("ctiLodInvRel", d.invRel);
    program->setVec4("ctiLodSphere", d.sphere);
    program->setVec4("ctiLodFade", d.fade);
    program->setVec3("ctiLodCamera", camera);
}
void UploadProjectMaterialUniforms(Shader* program,const MaterialShaderParameters& params,
                                  const MaterialShaderParameters* last) {
    for(const auto& f:GetMaterialShaderProfile(params.profileId).fields) {
        const auto& v=params.values[f.slot];
        if(last && last->profileId==params.profileId && last->values[f.slot]==v) continue;
        const char* name=f.uniform.c_str();
        if(f.type=="float") program->setFloat(name,v.x);
        else if(f.type=="int") program->setInt(name,static_cast<int>(v.x));
        else if(f.type=="bool") program->setBool(name,v.x!=0.0f);
        else if(f.type=="vec2") program->setVec2(name,glm::vec2(v));
        else if(f.type=="vec3") program->setVec3(name,glm::vec3(v));
        else if(f.type=="vec4") program->setVec4(name,v);
    }
}

// The MaterialProperties half of the static merge key, shared with the multi-draw batch key.
template <typename Visitor>
void VisitMaterialPropertiesKey(const MaterialProperties& m, Visitor& visitor) {
    auto num = [&](float v) { visitor.num(v); };
    auto integer = [&](int v) { visitor.integer(v); };
    auto flag = [&](bool v) { visitor.flag(v); };

    integer(static_cast<int>(m.textureFilter));
    num(m.color.r); num(m.color.g); num(m.color.b);
    num(m.alpha);
    num(m.ambientStrength);
    num(m.specularStrength);
    num(m.shininess);
    num(m.normalMapIntensity);
    num(m.textureMix);
    num(m.uvTiling.x); num(m.uvTiling.y);
    num(m.uvOffset.x); num(m.uvOffset.y);
    num(m.scrollSpeed);
    num(m.scrollDirection.x); num(m.scrollDirection.y);
    flag(m.uvScrollEnabled);
    num(m.cloudColor.r); num(m.cloudColor.g); num(m.cloudColor.b);
    num(m.cloudSkyColor.r); num(m.cloudSkyColor.g); num(m.cloudSkyColor.b);
    num(m.cloudScale);
    num(m.cloudCoverage);
    num(m.cloudSoftness);
    integer(m.cloudDetail);
    num(m.cloudSpeed);
    num(m.cloudWarp);
    num(m.cloudHighlight);
    num(m.cloudStars);
    num(m.cloudHorizon);
    flag(m.pbrEnabled);
    num(m.metallic);
    num(m.roughness);
    num(m.occlusionStrength);
    num(m.emissionColor.r); num(m.emissionColor.g); num(m.emissionColor.b);
    num(m.emissionStrength);
    num(m.heightScale);
    integer(m.parallaxSteps);
    flag(m.parallaxInvertHeight);
    // alphaCutoff is a per-draw uniform: two objects that differ only in cutoff must not batch.
    num(m.alphaCutoff);
    integer(m.shaderParameters.profileId);
    for(const auto& v:m.shaderParameters.values) { num(v.x); num(v.y); num(v.z); num(v.w); }

}

// Every field that decides whether two objects can share a static merge batch. The batch key
// string and the per-frame change signature both walk this list, so they cannot drift apart.
template <typename Visitor>
void VisitStaticMergeMaterialKey(const SceneObject& obj, Visitor& visitor) {
    auto integer = [&](int v) { visitor.integer(v); };
    auto flag = [&](bool v) { visitor.flag(v); };
    auto str = [&](const std::string& v) { visitor.str(v); };

    integer(static_cast<int>(obj.renderType));
    str(obj.vertexShaderPath);
    str(obj.fragmentShaderPath);
    str(obj.materialPath);
    str(obj.albedoTexturePath);
    str(obj.overlayTexturePath);
    str(obj.normalMapPath);
    str(obj.metallicRoughnessMapPath);
    str(obj.metallicMapPath);
    str(obj.roughnessMapPath);
    str(obj.opacityMapPath);
    str(obj.emissiveMapPath);
    str(obj.occlusionMapPath);
    str(obj.heightMapPath);
    flag(obj.useOverlay);

    VisitMaterialPropertiesKey(obj.material, visitor);
}

void AppendStaticMergeMaterialKey(const SceneObject& obj, std::string& out) {
    struct StringKeyVisitor {
        std::string& out;
        void num(float v) { out += std::to_string(v); out += '|'; }
        void integer(int v) { out += std::to_string(v); out += '|'; }
        void flag(bool v) { out += v ? '1' : '0'; out += '|'; }
        void str(const std::string& v) { out += v; out += '|'; }
    } visitor{out};
    VisitStaticMergeMaterialKey(obj, visitor);
}

// Hashes the same fields as AppendStaticMergeMaterialKey without formatting them. The signature
// is rebuilt every frame to notice scene edits, and std::to_string on ~45 floats per object was a
// measurable share of a frame on low-end CPUs.
struct HashKeyVisitor {
    uint64_t hash;
    void num(float v) { hash = HashCombine64(hash, HashFloat64(v == 0.0f ? 0.0f : v)); }
    void integer(int v) { hash = HashCombine64(hash, static_cast<uint64_t>(static_cast<int64_t>(v))); }
    void flag(bool v) { hash = HashCombine64(hash, v ? 2u : 1u); }
    void str(const std::string& v) { hash = HashCombine64(hash, HashString64(v)); }
};

uint64_t HashStaticMergeMaterialKey(const SceneObject& obj, uint64_t seed) {
    HashKeyVisitor visitor{seed};
    VisitStaticMergeMaterialKey(obj, visitor);
    return visitor.hash;
}

bool IsStaticMergeCandidate(const SceneObject& obj) {
    if (!IsObjectEnabledInHierarchy(obj) || !DrawsOwnMesh(obj)) return false;
    if (obj.hasUI || obj.hasLight || obj.hasCamera || obj.hasPostFX) return false;
    if (obj.hasRigidbody || obj.hasRigidbody2D || obj.hasPlayerController) return false;
    if (obj.hasVideoPlayer) return false;
    if (obj.hasAnimation || obj.hasSkeletalAnimation) return false;
    if (!obj.scripts.empty()) return false;
    // A child of a rigidbody/controller/scripted/animated object moves with it every frame;
    // merging it into a world-space batch would render a frozen copy and force a rebuild per frame.
    if (obj.hierarchyMovingAncestor) return false;
    if (obj.faceCamera) return false;
    // Merging bakes world-space vertices (8-float stream only), which drops the vertex
    // streams and per-tree pivot the project shader wind needs.
    if (ResolveProjectModel(obj) != ProjectModel::None) return false;
    // Merged batches copy the undeformed mesh.
    if (!obj.blendShapes.empty()) return false;

    switch (obj.renderType) {
        case RenderType::Cube:
        case RenderType::Sphere:
        case RenderType::Capsule:
        case RenderType::OBJMesh:
        case RenderType::Model:
        case RenderType::Plane:
        case RenderType::Sprite:
        case RenderType::Torus:
            return true;
        case RenderType::None:
        case RenderType::Mirror:
            return false;
    }

    return false;
}

bool TryGetObjectTriangleVertexStream(const SceneObject& obj, const std::vector<float>*& outVertices) {
    outVertices = nullptr;
    switch (obj.renderType) {
        case RenderType::Cube:
        case RenderType::Sphere:
        case RenderType::Capsule:
        case RenderType::Plane:
        case RenderType::Torus: {
            outVertices = &GetPrimitiveTriangleVertices(obj.renderType);
            return true;
        }
        case RenderType::OBJMesh:
            if (obj.meshId >= 0) {
                if (const auto* meshInfo = g_objLoader.getMeshInfo(obj.meshId)) {
                    if (!meshInfo->baseVertices.empty()) {
                        outVertices = &meshInfo->baseVertices;
                        return true;
                    }
                }
            }
            return false;
        case RenderType::Model:
            if (obj.meshId >= 0) {
                if (const auto* meshInfo = getModelLoader().getMeshInfo(obj.meshId)) {
                    if (!meshInfo->baseVertices.empty()) {
                        outVertices = &meshInfo->baseVertices;
                        return true;
                    }
                }
            }
            return false;
        case RenderType::None:
        case RenderType::Mirror:
        case RenderType::Sprite:
            return false;
    }

    return false;
}

void AppendTransformedTriangleVertices(const std::vector<float>& src, const glm::mat4& model, std::vector<float>& dst,
                                       glm::vec3& boundsMin, glm::vec3& boundsMax) {
    if (src.empty()) return;
    const glm::mat3 normalMatrix = glm::transpose(glm::inverse(glm::mat3(model)));
    const size_t baseSize = dst.size();
    dst.resize(baseSize + src.size());

    for (size_t i = 0; i + 7 < src.size(); i += 8) {
        glm::vec3 pos(src[i + 0], src[i + 1], src[i + 2]);
        glm::vec3 normal(src[i + 3], src[i + 4], src[i + 5]);
        glm::vec2 uv(src[i + 6], src[i + 7]);

        glm::vec3 worldPos = glm::vec3(model * glm::vec4(pos, 1.0f));
        glm::vec3 worldNormal = glm::normalize(normalMatrix * normal);
        if (!std::isfinite(worldNormal.x) || glm::length(worldNormal) < 1e-6f) {
            worldNormal = glm::vec3(0.0f, 1.0f, 0.0f);
        }

        boundsMin = glm::min(boundsMin, worldPos);
        boundsMax = glm::max(boundsMax, worldPos);

        size_t out = baseSize + i;
        dst[out + 0] = worldPos.x;
        dst[out + 1] = worldPos.y;
        dst[out + 2] = worldPos.z;
        dst[out + 3] = worldNormal.x;
        dst[out + 4] = worldNormal.y;
        dst[out + 5] = worldNormal.z;
        dst[out + 6] = uv.x;
        dst[out + 7] = uv.y;
    }
}
} // namespace

namespace VoxelGIHelpers {
bool ResolveObjectTransform(const SceneObject& obj, const glm::vec3& cameraPosition,
                            const glm::vec3& cameraUp, glm::mat4& outModel,
                            glm::vec3& outBoundsMin, glm::vec3& outBoundsMax) {
    outModel = BuildSceneObjectModelMatrix(obj, &cameraPosition, &cameraUp);
    glm::vec3 localCenter(0.0f);
    glm::vec3 localExtents(0.0f);
    if (!TryGetObjectLocalBounds(obj, localCenter, localExtents)) return false;
    const glm::mat3 axes(outModel);
    const glm::vec3 center = glm::vec3(outModel * glm::vec4(localCenter, 1.0f));
    const glm::vec3 extents(
        std::abs(axes[0][0]) * localExtents.x + std::abs(axes[1][0]) * localExtents.y +
            std::abs(axes[2][0]) * localExtents.z,
        std::abs(axes[0][1]) * localExtents.x + std::abs(axes[1][1]) * localExtents.y +
            std::abs(axes[2][1]) * localExtents.z,
        std::abs(axes[0][2]) * localExtents.x + std::abs(axes[1][2]) * localExtents.y +
            std::abs(axes[2][2]) * localExtents.z);
    if (!std::isfinite(center.x) || !std::isfinite(center.y) || !std::isfinite(center.z) ||
        !std::isfinite(extents.x) || !std::isfinite(extents.y) || !std::isfinite(extents.z)) {
        return false;
    }
    outBoundsMin = center - extents;
    outBoundsMax = center + extents;
    return true;
}
glm::vec4 SpriteUvRect(const SceneObject& obj) { return BuildSpriteUvRect(obj); }
glm::vec4 SurfaceUvTransform(const SceneObject* obj, const MaterialProperties& material) {
    return BuildSurfaceUvTransform(obj, material);
}
uint64_t HashCombine(uint64_t seed, uint64_t value) { return HashCombine64(seed, value); }
uint64_t HashFloat(float value) { return HashFloat64(value); }
uint64_t HashString(const std::string& value) { return HashString64(value); }
} // namespace VoxelGIHelpers

const std::vector<float>* GetObjectTriangleVertexStream(const SceneObject& obj) {
    const std::vector<float>* stream = nullptr;
    if (!TryGetObjectTriangleVertexStream(obj, stream)) return nullptr;
    return stream;
}

float gModuWorldFarPlane = 0.0f;

glm::mat4 BuildCameraProjection(const Camera& camera, int width, int height,
                                float fovDeg, float nearPlane, float farPlane) {
    if (!camera.orthographic) farPlane = std::max(farPlane, gModuWorldFarPlane);
    const float safeWidth = static_cast<float>(std::max(1, width));
    const float safeHeight = static_cast<float>(std::max(1, height));
    const float aspect = safeWidth / safeHeight;
    if (camera.orthographic) {
        const float halfHeight = (camera.orthoSize > 0.0f)
            ? camera.orthoSize
            : safeHeight / (2.0f * std::max(1.0f, camera.pixelsPerUnit));
        const float halfWidth = halfHeight * aspect;
        return glm::ortho(-halfWidth, halfWidth, -halfHeight, halfHeight, nearPlane, farPlane);
    }
    return glm::perspective(glm::radians(fovDeg), aspect, nearPlane, farPlane);
}

void ModuRuntime2DRenderCounters_Reset() {
    gRuntime2DRenderCounters = Runtime2DRenderCounters{};
}

void ModuRuntime2DRenderCounters_Read(uint64_t* outTextureBindCount,
                                      uint64_t* outStateBindCount) {
    if (outTextureBindCount) {
        *outTextureBindCount = gRuntime2DRenderCounters.textureBindCount;
    }
    if (outStateBindCount) {
        *outStateBindCount = gRuntime2DRenderCounters.stateBindCount;
    }
}

// Global OBJ loader instance
OBJLoader g_objLoader;

// Cube vertex data
float vertices[] = {
    // Back face (z = -0.5f)
     0.5f, -0.5f, -0.5f,  0.0f,  0.0f, -1.0f,  1.0f, 0.0f,
    -0.5f, -0.5f, -0.5f,  0.0f,  0.0f, -1.0f,  0.0f, 0.0f,
    -0.5f,  0.5f, -0.5f,  0.0f,  0.0f, -1.0f,  0.0f, 1.0f,
     0.5f, -0.5f, -0.5f,  0.0f,  0.0f, -1.0f,  1.0f, 0.0f,
    -0.5f,  0.5f, -0.5f,  0.0f,  0.0f, -1.0f,  0.0f, 1.0f,
     0.5f,  0.5f, -0.5f,  0.0f,  0.0f, -1.0f,  1.0f, 1.0f,

    // Front face (z = 0.5f)
    -0.5f, -0.5f,  0.5f,  0.0f,  0.0f,  1.0f,  0.0f, 0.0f,
     0.5f, -0.5f,  0.5f,  0.0f,  0.0f,  1.0f,  1.0f, 0.0f,
     0.5f,  0.5f,  0.5f,  0.0f,  0.0f,  1.0f,  1.0f, 1.0f,
     0.5f,  0.5f,  0.5f,  0.0f,  0.0f,  1.0f,  1.0f, 1.0f,
    -0.5f,  0.5f,  0.5f,  0.0f,  0.0f,  1.0f,  0.0f, 1.0f,
    -0.5f, -0.5f,  0.5f,  0.0f,  0.0f,  1.0f,  0.0f, 0.0f,

    // Left face (x = -0.5f)
    -0.5f,  0.5f,  0.5f, -1.0f,  0.0f,  0.0f,  1.0f, 0.0f,
    -0.5f,  0.5f, -0.5f, -1.0f,  0.0f,  0.0f,  1.0f, 1.0f,
    -0.5f, -0.5f, -0.5f, -1.0f,  0.0f,  0.0f,  0.0f, 1.0f,
    -0.5f, -0.5f, -0.5f, -1.0f,  0.0f,  0.0f,  0.0f, 1.0f,
    -0.5f, -0.5f,  0.5f, -1.0f,  0.0f,  0.0f,  0.0f, 0.0f,
    -0.5f,  0.5f,  0.5f, -1.0f,  0.0f,  0.0f,  1.0f, 0.0f,

    // Right face (x = 0.5f)
     0.5f, -0.5f, -0.5f,  1.0f,  0.0f,  0.0f,  0.0f, 1.0f,
     0.5f,  0.5f, -0.5f,  1.0f,  0.0f,  0.0f,  1.0f, 1.0f,
     0.5f,  0.5f,  0.5f,  1.0f,  0.0f,  0.0f,  1.0f, 0.0f,
     0.5f, -0.5f, -0.5f,  1.0f,  0.0f,  0.0f,  0.0f, 1.0f,
     0.5f,  0.5f,  0.5f,  1.0f,  0.0f,  0.0f,  1.0f, 0.0f,
     0.5f, -0.5f,  0.5f,  1.0f,  0.0f,  0.0f,  0.0f, 0.0f,

    // Bottom face (y = -0.5f)
    -0.5f, -0.5f, -0.5f,  0.0f, -1.0f,  0.0f,  0.0f, 1.0f,
     0.5f, -0.5f, -0.5f,  0.0f, -1.0f,  0.0f,  1.0f, 1.0f,
     0.5f, -0.5f,  0.5f,  0.0f, -1.0f,  0.0f,  1.0f, 0.0f,
     0.5f, -0.5f,  0.5f,  0.0f, -1.0f,  0.0f,  1.0f, 0.0f,
    -0.5f, -0.5f,  0.5f,  0.0f, -1.0f,  0.0f,  0.0f, 0.0f,
    -0.5f, -0.5f, -0.5f,  0.0f, -1.0f,  0.0f,  0.0f, 1.0f,

    // Top face (y = 0.5f)
    -0.5f,  0.5f, -0.5f,  0.0f,  1.0f,  0.0f,  0.0f, 1.0f,
    -0.5f,  0.5f,  0.5f,  0.0f,  1.0f,  0.0f,  0.0f, 0.0f,
     0.5f,  0.5f,  0.5f,  0.0f,  1.0f,  0.0f,  1.0f, 0.0f,
    -0.5f,  0.5f, -0.5f,  0.0f,  1.0f,  0.0f,  0.0f, 1.0f,
     0.5f,  0.5f,  0.5f,  0.0f,  1.0f,  0.0f,  1.0f, 0.0f,
     0.5f,  0.5f, -0.5f,  0.0f,  1.0f,  0.0f,  1.0f, 1.0f
};

float mirrorPlaneVertices[] = {
    // positions          // normals        // texcoords
    -0.5f, -0.5f, 0.0f,    0.0f, 0.0f, 1.0f,  0.0f, 0.0f,
     0.5f, -0.5f, 0.0f,    0.0f, 0.0f, 1.0f,  1.0f, 0.0f,
     0.5f,  0.5f, 0.0f,    0.0f, 0.0f, 1.0f,  1.0f, 1.0f,

    -0.5f, -0.5f, 0.0f,    0.0f, 0.0f, 1.0f,  0.0f, 0.0f,
     0.5f,  0.5f, 0.0f,    0.0f, 0.0f, 1.0f,  1.0f, 1.0f,
    -0.5f,  0.5f, 0.0f,    0.0f, 0.0f, 1.0f,  0.0f, 1.0f
};

std::vector<float> generateSphere(int segments, int rings) {
    std::vector<float> vertices;

    for (int ring = 0; ring <= rings; ring++) {
        float theta = ring * PI / rings;
        float sinTheta = sin(theta);
        float cosTheta = cos(theta);

        for (int seg = 0; seg <= segments; seg++) {
            float phi = seg * 2.0f * PI / segments;
            float sinPhi = sin(phi);
            float cosPhi = cos(phi);

            float x = cosPhi * sinTheta;
            float y = cosTheta;
            float z = sinPhi * sinTheta;

            // Position
            vertices.push_back(x * 0.5f);
            vertices.push_back(y * 0.5f);
            vertices.push_back(z * 0.5f);

            // Normal (same as position for unit sphere)
            vertices.push_back(x);
            vertices.push_back(y);
            vertices.push_back(z);

            // Texcoord
            vertices.push_back((float)seg / segments);
            vertices.push_back((float)ring / rings);
        }
    }

    std::vector<float> triangulated;
    int stride = segments + 1;
    for (int ring = 0; ring < rings; ring++) {
        for (int seg = 0; seg < segments; seg++) {
            int current = ring * stride + seg;
            int next = current + stride;

            for (int i = 0; i < 8; i++) triangulated.push_back(vertices[current * 8 + i]);
            for (int i = 0; i < 8; i++) triangulated.push_back(vertices[(current + 1) * 8 + i]);
            for (int i = 0; i < 8; i++) triangulated.push_back(vertices[next * 8 + i]);

            for (int i = 0; i < 8; i++) triangulated.push_back(vertices[(current + 1) * 8 + i]);
            for (int i = 0; i < 8; i++) triangulated.push_back(vertices[(next + 1) * 8 + i]);
            for (int i = 0; i < 8; i++) triangulated.push_back(vertices[next * 8 + i]);
        }
    }

    return triangulated;
}

std::vector<float> generateCapsule(int segments, int rings) {
    return generateCapsuleShape(0.25f, 0.5f, segments, rings);
}

std::vector<float> generateCapsuleShape(float radius, float cylinderHalfHeight,
                                        int segments, int rings) {
    std::vector<float> vertices;
    const float cylinderHeight = std::max(0.0f, cylinderHalfHeight);
    radius = std::max(0.0001f, radius);

    // Top hemisphere
    for (int ring = 0; ring <= rings / 2; ring++) {
        float theta = ring * PI / rings;
        float sinTheta = sin(theta);
        float cosTheta = cos(theta);

        for (int seg = 0; seg <= segments; seg++) {
            float phi = seg * 2.0f * PI / segments;
            float sinPhi = sin(phi);
            float cosPhi = cos(phi);

            float x = cosPhi * sinTheta * radius;
            float y = cosTheta * radius + cylinderHeight;
            float z = sinPhi * sinTheta * radius;

            vertices.push_back(x);
            vertices.push_back(y);
            vertices.push_back(z);

            glm::vec3 normal = glm::normalize(glm::vec3(x, y - cylinderHeight, z));
            vertices.push_back(normal.x);
            vertices.push_back(normal.y);
            vertices.push_back(normal.z);

            vertices.push_back((float)seg / segments);
            vertices.push_back((float)ring / (rings / 2));
        }
    }

    // Cylinder body
    for (int i = 0; i <= 1; i++) {
        float y = i == 0 ? cylinderHeight : -cylinderHeight;
        for (int seg = 0; seg <= segments; seg++) {
            float phi = seg * 2.0f * PI / segments;
            float x = cos(phi) * radius;
            float z = sin(phi) * radius;

            vertices.push_back(x);
            vertices.push_back(y);
            vertices.push_back(z);

            glm::vec3 normal = glm::normalize(glm::vec3(x, 0.0f, z));
            vertices.push_back(normal.x);
            vertices.push_back(normal.y);
            vertices.push_back(normal.z);

            vertices.push_back((float)seg / segments);
            vertices.push_back(0.5f);
        }
    }

    // Bottom hemisphere
    for (int ring = rings / 2; ring <= rings; ring++) {
        float theta = ring * PI / rings;
        float sinTheta = sin(theta);
        float cosTheta = cos(theta);

        for (int seg = 0; seg <= segments; seg++) {
            float phi = seg * 2.0f * PI / segments;
            float sinPhi = sin(phi);
            float cosPhi = cos(phi);

            float x = cosPhi * sinTheta * radius;
            float y = cosTheta * radius - cylinderHeight;
            float z = sinPhi * sinTheta * radius;

            vertices.push_back(x);
            vertices.push_back(y);
            vertices.push_back(z);

            glm::vec3 normal = glm::normalize(glm::vec3(x, y + cylinderHeight, z));
            vertices.push_back(normal.x);
            vertices.push_back(normal.y);
            vertices.push_back(normal.z);

            vertices.push_back((float)seg / segments);
            vertices.push_back((float)ring / rings);
        }
    }

    std::vector<float> triangulated;
    int stride = segments + 1;
    int totalRings = rings + 4;

    for (int ring = 0; ring < totalRings - 1; ring++) {
        for (int seg = 0; seg < segments; seg++) {
            int current = ring * stride + seg;
            int next = current + stride;

            for (int i = 0; i < 8; i++) triangulated.push_back(vertices[current * 8 + i]);
            for (int i = 0; i < 8; i++) triangulated.push_back(vertices[(current + 1) * 8 + i]);
            for (int i = 0; i < 8; i++) triangulated.push_back(vertices[next * 8 + i]);

            for (int i = 0; i < 8; i++) triangulated.push_back(vertices[(current + 1) * 8 + i]);
            for (int i = 0; i < 8; i++) triangulated.push_back(vertices[(next + 1) * 8 + i]);
            for (int i = 0; i < 8; i++) triangulated.push_back(vertices[next * 8 + i]);
        }
    }

    return triangulated;
}

std::vector<float> generateTorus(int segments, int sides) {
    std::vector<float> vertices;
    float majorRadius = 0.35f;
    float minorRadius = 0.15f;

    for (int seg = 0; seg <= segments; ++seg) {
        float u = seg * 2.0f * PI / segments;
        float cosU = cos(u);
        float sinU = sin(u);

        for (int side = 0; side <= sides; ++side) {
            float v = side * 2.0f * PI / sides;
            float cosV = cos(v);
            float sinV = sin(v);

            float x = (majorRadius + minorRadius * cosV) * cosU;
            float y = minorRadius * sinV;
            float z = (majorRadius + minorRadius * cosV) * sinU;

            glm::vec3 normal = glm::normalize(glm::vec3(cosU * cosV, sinV, sinU * cosV));

            vertices.push_back(x);
            vertices.push_back(y);
            vertices.push_back(z);
            vertices.push_back(normal.x);
            vertices.push_back(normal.y);
            vertices.push_back(normal.z);
            vertices.push_back((float)seg / segments);
            vertices.push_back((float)side / sides);
        }
    }

    std::vector<float> triangulated;
    int stride = sides + 1;
    for (int seg = 0; seg < segments; ++seg) {
        for (int side = 0; side < sides; ++side) {
            int current = seg * stride + side;
            int next = current + stride;

            for (int i = 0; i < 8; ++i) triangulated.push_back(vertices[current * 8 + i]);
            for (int i = 0; i < 8; ++i) triangulated.push_back(vertices[(current + 1) * 8 + i]);
            for (int i = 0; i < 8; ++i) triangulated.push_back(vertices[next * 8 + i]);

            for (int i = 0; i < 8; ++i) triangulated.push_back(vertices[(current + 1) * 8 + i]);
            for (int i = 0; i < 8; ++i) triangulated.push_back(vertices[(next + 1) * 8 + i]);
            for (int i = 0; i < 8; ++i) triangulated.push_back(vertices[next * 8 + i]);
        }
    }

    return triangulated;
}

// Mesh implementation
namespace {
std::atomic<uint64_t> gNextMeshSerial{1};
}

Mesh::Mesh(const float* vertexData, size_t dataSizeBytes) {
    vertexCount = dataSizeBytes / (8 * sizeof(float));
    strideFloats = 8;
    serial = gNextMeshSerial.fetch_add(1, std::memory_order_relaxed);

    glGenVertexArrays(1, &VAO);
    glGenBuffers(1, &VBO);

    glBindVertexArray(VAO);
    glBindBuffer(GL_ARRAY_BUFFER, VBO);
    glBufferData(GL_ARRAY_BUFFER, dataSizeBytes, vertexData, GL_STATIC_DRAW);

    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 8 * sizeof(float), (void*)0);
    glEnableVertexAttribArray(0);

    glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 8 * sizeof(float), (void*)(3 * sizeof(float)));
    glEnableVertexAttribArray(1);

    glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, 8 * sizeof(float), (void*)(6 * sizeof(float)));
    glEnableVertexAttribArray(2);

    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glBindVertexArray(0);
}

Mesh::Mesh(const float* vertexData, size_t dataSizeBytes, bool dynamicUsage,
           const void* boneData, size_t boneDataBytes) {
    vertexCount = dataSizeBytes / (8 * sizeof(float));
    strideFloats = 8;
    serial = gNextMeshSerial.fetch_add(1, std::memory_order_relaxed);
    dynamic = dynamicUsage;
    hasBones = boneData && boneDataBytes > 0;

    glGenVertexArrays(1, &VAO);
    glGenBuffers(1, &VBO);

    glBindVertexArray(VAO);
    glBindBuffer(GL_ARRAY_BUFFER, VBO);
    glBufferData(GL_ARRAY_BUFFER, dataSizeBytes, vertexData, dynamicUsage ? GL_DYNAMIC_DRAW : GL_STATIC_DRAW);

    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, strideFloats * sizeof(float), (void*)0);
    glEnableVertexAttribArray(0);

    glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, strideFloats * sizeof(float), (void*)(3 * sizeof(float)));
    glEnableVertexAttribArray(1);

    glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, strideFloats * sizeof(float), (void*)(6 * sizeof(float)));
    glEnableVertexAttribArray(2);

    if (hasBones) {
        glGenBuffers(1, &boneVBO);
        glBindBuffer(GL_ARRAY_BUFFER, boneVBO);
        glBufferData(GL_ARRAY_BUFFER, boneDataBytes, boneData, GL_STATIC_DRAW);

        glVertexAttribIPointer(3, 4, GL_INT, sizeof(int) * 4 + sizeof(float) * 4, (void*)0);
        glEnableVertexAttribArray(3);

        glVertexAttribPointer(4, 4, GL_FLOAT, GL_FALSE, sizeof(int) * 4 + sizeof(float) * 4,
                              (void*)(sizeof(int) * 4));
        glEnableVertexAttribArray(4);
    }

    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glBindVertexArray(0);
}

Mesh::Mesh(const Mesh& source, const float* vertexData)
    : Mesh(vertexData, static_cast<size_t>(source.vertexCount) * 8 * sizeof(float), true, nullptr, 0) {
    const auto copyBuffer = [](unsigned int from, size_t bytes) {
        unsigned int copy = 0;
        glGenBuffers(1, &copy);
        glBindBuffer(GL_COPY_READ_BUFFER, from);
        glBindBuffer(GL_ARRAY_BUFFER, copy);
        glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(bytes), nullptr, GL_STATIC_DRAW);
        glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_ARRAY_BUFFER, 0, 0, static_cast<GLsizeiptr>(bytes));
        glBindBuffer(GL_COPY_READ_BUFFER, 0);
        return copy;
    };
    const size_t n = static_cast<size_t>(vertexCount);

    glBindVertexArray(VAO);
    if (source.boneVBO) {
        // Same layout as the bone stream above.
        const size_t stride = sizeof(int) * 4 + sizeof(float) * 4;
        boneVBO = copyBuffer(source.boneVBO, n * stride);
        hasBones = true;
        glVertexAttribIPointer(3, 4, GL_INT, static_cast<GLsizei>(stride), (void*)0);
        glEnableVertexAttribArray(3);
        glVertexAttribPointer(4, 4, GL_FLOAT, GL_FALSE, static_cast<GLsizei>(stride), (void*)(sizeof(int) * 4));
        glEnableVertexAttribArray(4);
    }
    if (source.extraVBO) {
        // Same planar layout as setExtraAttributes: [color4 * N][uv1 * N][uv2 * N].
        extraHasColor = source.extraHasColor;
        extraHasUV1 = source.extraHasUV1;
        extraUV2Components = source.extraUV2Components;
        const size_t floats = n * ((extraHasColor ? 4u : 0u) + (extraHasUV1 ? 2u : 0u) +
                                   static_cast<size_t>(extraUV2Components));
        extraVBO = copyBuffer(source.extraVBO, floats * sizeof(float));
        size_t offsetBytes = 0;
        const auto bindStream = [&](unsigned int attrib, int components) {
            glVertexAttribPointer(attrib, components, GL_FLOAT, GL_FALSE, 0, reinterpret_cast<void*>(offsetBytes));
            glEnableVertexAttribArray(attrib);
            offsetBytes += n * static_cast<size_t>(components) * sizeof(float);
        };
        if (extraHasColor) bindStream(kAttribColor, 4);
        if (extraHasUV1) bindStream(kAttribUV1, 2);
        if (extraUV2Components > 0) bindStream(kAttribUV2, extraUV2Components);
    }
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glBindVertexArray(0);
}

void Mesh::markContentChanged() {
    serial = gNextMeshSerial.fetch_add(1, std::memory_order_relaxed);
}

Mesh::~Mesh() {
    glDeleteVertexArrays(1, &VAO);
    glDeleteBuffers(1, &VBO);
    if (boneVBO) {
        glDeleteBuffers(1, &boneVBO);
    }
    if (extraVBO) {
        glDeleteBuffers(1, &extraVBO);
    }
}

void Mesh::setExtraAttributes(const float* color4, const float* uv1, const float* uv2,
                              int uv2Components, size_t vertexCountIn) {
    if (VAO == 0 || vertexCountIn == 0 || vertexCountIn != static_cast<size_t>(vertexCount)) {
        if (vertexCountIn != 0) {
            std::cerr << "[Mesh] setExtraAttributes ignored: " << vertexCountIn
                      << " vertices given for a mesh of " << vertexCount << "\n";
        }
        return;
    }
    const int uv2Comps = (uv2 && (uv2Components == 2 || uv2Components == 3)) ? uv2Components : 0;
    const bool wantColor = color4 != nullptr;
    const bool wantUV1 = uv1 != nullptr;
    const bool wantUV2 = uv2Comps > 0;

    // Planar blocks in one buffer: [color4 * N][uv1 * N][uv2 * N], each only when present.
    const size_t n = vertexCountIn;
    const size_t colorFloats = wantColor ? n * 4 : 0;
    const size_t uv1Floats = wantUV1 ? n * 2 : 0;
    const size_t uv2Floats = wantUV2 ? n * static_cast<size_t>(uv2Comps) : 0;
    const size_t totalFloats = colorFloats + uv1Floats + uv2Floats;

    glBindVertexArray(VAO);
    if (extraVBO) {
        // Replacing earlier streams: arrays the new set lacks go back to the GL default.
        if (!wantColor) glDisableVertexAttribArray(kAttribColor);
        if (!wantUV1) glDisableVertexAttribArray(kAttribUV1);
        if (!wantUV2) glDisableVertexAttribArray(kAttribUV2);
        glDeleteBuffers(1, &extraVBO);
        extraVBO = 0;
    }
    extraHasColor = false;
    extraHasUV1 = false;
    extraUV2Components = 0;
    if (totalFloats == 0) {
        glBindVertexArray(0);
        return;
    }

    std::vector<float> packed(totalFloats);
    size_t cursor = 0;
    if (wantColor) {
        std::memcpy(packed.data() + cursor, color4, colorFloats * sizeof(float));
        cursor += colorFloats;
    }
    if (wantUV1) {
        std::memcpy(packed.data() + cursor, uv1, uv1Floats * sizeof(float));
        cursor += uv1Floats;
    }
    if (wantUV2) {
        std::memcpy(packed.data() + cursor, uv2, uv2Floats * sizeof(float));
    }

    glGenBuffers(1, &extraVBO);
    glBindBuffer(GL_ARRAY_BUFFER, extraVBO);
    glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(totalFloats * sizeof(float)), packed.data(),
                 GL_STATIC_DRAW);
    size_t offsetBytes = 0;
    if (wantColor) {
        glVertexAttribPointer(kAttribColor, 4, GL_FLOAT, GL_FALSE, 0, reinterpret_cast<void*>(offsetBytes));
        glEnableVertexAttribArray(kAttribColor);
        offsetBytes += colorFloats * sizeof(float);
        extraHasColor = true;
    }
    if (wantUV1) {
        glVertexAttribPointer(kAttribUV1, 2, GL_FLOAT, GL_FALSE, 0, reinterpret_cast<void*>(offsetBytes));
        glEnableVertexAttribArray(kAttribUV1);
        offsetBytes += uv1Floats * sizeof(float);
        extraHasUV1 = true;
    }
    if (wantUV2) {
        glVertexAttribPointer(kAttribUV2, uv2Comps, GL_FLOAT, GL_FALSE, 0, reinterpret_cast<void*>(offsetBytes));
        glEnableVertexAttribArray(kAttribUV2);
        extraUV2Components = uv2Comps;
    }
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glBindVertexArray(0);
}

void Mesh::draw() const {
    glBindVertexArray(VAO);
    glDrawArrays(GL_TRIANGLES, 0, vertexCount);
    glBindVertexArray(0);
}

void Mesh::drawInstanced(unsigned int matrixBuffer, int count) const {
    glBindVertexArray(VAO);
    glBindBuffer(GL_ARRAY_BUFFER, matrixBuffer);
    for (unsigned int column = 0; column < 4; ++column) {
        glEnableVertexAttribArray(5 + column);
        glVertexAttribPointer(5 + column, 4, GL_FLOAT, GL_FALSE, sizeof(glm::mat4),
                              reinterpret_cast<void*>(column * sizeof(glm::vec4)));
        glVertexAttribDivisor(5 + column, 1);
    }
    glDrawArraysInstanced(GL_TRIANGLES, 0, vertexCount, count);
    // Locations 5..8 are reserved by the opt-in instancing contract. Auxiliary
    // colors/UVs at 9..11 stay on the original mesh VAO and are never regenerated.
    for (unsigned int column = 0; column < 4; ++column) {
        glDisableVertexAttribArray(5 + column);
        glVertexAttribDivisor(5 + column, 0);
    }
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glBindVertexArray(0);
}

void Mesh::updateVertices(const float* vertexData, size_t dataSizeBytes) {
    if (!dynamic) return;
    glBindBuffer(GL_ARRAY_BUFFER, VBO);
    glBufferSubData(GL_ARRAY_BUFFER, 0, dataSizeBytes, vertexData);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    vertexCount = dataSizeBytes / (strideFloats * sizeof(float));
}

// Skins `sourceVertices` (the mesh's own rest vertices, or a blend shape deformed copy) into `target`.
static void applyCpuSkinning(const OBJLoader::LoadedMesh& meshInfo, const std::vector<float>& sourceVertices,
                             Mesh& target, const std::vector<glm::mat4>& bones, int maxBones) {
    if (!meshInfo.isSkinned) return;
    if (sourceVertices.empty() || meshInfo.boneIds.empty() || meshInfo.boneWeights.empty()) return;
    if (!target.isDynamic()) return;

    size_t vertexCount = sourceVertices.size() / 8;
    if (vertexCount == 0 || meshInfo.boneIds.size() != vertexCount || meshInfo.boneWeights.size() != vertexCount) {
        return;
    }

    std::vector<float> skinned = sourceVertices;
    int boneLimit = std::min<int>(static_cast<int>(bones.size()), maxBones);
    for (size_t i = 0; i < vertexCount; ++i) {
        glm::vec3 basePos(skinned[i * 8 + 0], skinned[i * 8 + 1], skinned[i * 8 + 2]);
        glm::vec3 baseNorm(skinned[i * 8 + 3], skinned[i * 8 + 4], skinned[i * 8 + 5]);
        glm::ivec4 ids = meshInfo.boneIds[i];
        glm::vec4 weights = meshInfo.boneWeights[i];

        glm::vec4 skinnedPos(0.0f);
        glm::vec3 skinnedNorm(0.0f);
        for (int k = 0; k < 4; ++k) {
            int id = ids[k];
            float w = weights[k];
            if (w <= 0.0f || id < 0 || id >= boneLimit) continue;
            const glm::mat4& m = bones[id];
            skinnedPos += w * (m * glm::vec4(basePos, 1.0f));
            skinnedNorm += w * glm::mat3(m) * baseNorm;
        }
        skinned[i * 8 + 0] = skinnedPos.x;
        skinned[i * 8 + 1] = skinnedPos.y;
        skinned[i * 8 + 2] = skinnedPos.z;
        if (glm::length(skinnedNorm) > 1e-6f) {
            skinnedNorm = glm::normalize(skinnedNorm);
        }
        skinned[i * 8 + 3] = skinnedNorm.x;
        skinned[i * 8 + 4] = skinnedNorm.y;
        skinned[i * 8 + 5] = skinnedNorm.z;
    }

    target.updateVertices(skinned.data(), skinned.size() * sizeof(float));
}

void OBJLoader::LoadedMesh::expandBoundsForBlendShapes(const std::vector<BlendShapeWeight>& weights,
                                                       glm::vec3& lo, glm::vec3& hi) const {
    if (weights.empty()) return;
    // No `deltas.empty()` skip: a combined multi-material mesh keeps only each shape's name
    // and extents, and a shape with no extents adds nothing anyway.
    for (const BlendShape& shape : blendShapes) {
        const float w = FindBlendShapeWeight(weights, shape.name) * 0.01f;
        if (w == 0.0f) continue;
        const glm::vec3 a = shape.deltaMin * w;
        const glm::vec3 b = shape.deltaMax * w;
        lo += glm::min(glm::min(a, b), glm::vec3(0.0f));
        hi += glm::max(glm::max(a, b), glm::vec3(0.0f));
    }
}

// Rest vertices plus the weighted shapes. False when none of the weights moves this mesh.
static bool buildBlendShapeVertices(const OBJLoader::LoadedMesh& meshInfo,
                                    const std::vector<BlendShapeWeight>& weights, std::vector<float>& out) {
    const size_t vertexCount = meshInfo.baseVertices.size() / 8;
    if (vertexCount == 0 || meshInfo.triangleIndices.size() != vertexCount) return false;

    std::vector<glm::vec3> offsets; // position, normal per entry of `positions`
    for (const auto& shape : meshInfo.blendShapes) {
        const float w = FindBlendShapeWeight(weights, shape.name) * 0.01f;
        if (w == 0.0f || shape.deltas.empty()) continue;
        if (offsets.empty()) offsets.assign(meshInfo.positions.size() * 2, glm::vec3(0.0f));
        for (const auto& delta : shape.deltas) {
            offsets[delta.vertex * 2u] += delta.position * w;
            offsets[delta.vertex * 2u + 1u] += delta.normal * w;
        }
    }
    if (offsets.empty()) return false;

    out = meshInfo.baseVertices;
    for (size_t i = 0; i < vertexCount; ++i) {
        const size_t source = static_cast<size_t>(meshInfo.triangleIndices[i]) * 2u;
        const glm::vec3& position = offsets[source];
        const glm::vec3& normal = offsets[source + 1u];
        float* v = out.data() + i * 8;
        v[0] += position.x;
        v[1] += position.y;
        v[2] += position.z;
        const glm::vec3 n(v[3] + normal.x, v[4] + normal.y, v[5] + normal.z);
        const float length = glm::length(n);
        if (length > 1e-6f) {
            v[3] = n.x / length;
            v[4] = n.y / length;
            v[5] = n.z / length;
        }
    }
    return true;
}

Mesh* Renderer::modelMeshFor(const SceneObject& obj) {
    if (obj.meshId < 0) return nullptr;
    Mesh* shared = getModelLoader().getMesh(obj.meshId);
    if (!shared || obj.blendShapes.empty()) return shared;
    const OBJLoader::LoadedMesh* meshInfo = getModelLoader().getMeshInfo(obj.meshId);
    if (!meshInfo || meshInfo->blendShapes.empty()) return shared;

    BlendShapeMesh& entry = blendShapeMeshes[obj.id];
    entry.lastUsedFrame = frameSerial;
    if (entry.sourceSerial != shared->getSerial() || entry.weights != obj.blendShapes) {
        const bool sameSource = entry.mesh && entry.sourceSerial == shared->getSerial();
        entry.sourceSerial = shared->getSerial();
        entry.weights = obj.blendShapes;
        entry.cpuSkinned = false;
        if (!buildBlendShapeVertices(*meshInfo, obj.blendShapes, entry.vertices)) {
            // Shapes that leave this part alone (a body part when only the face moves).
            if (entry.mesh) retiredBlendShapeMeshes.push_back(std::move(entry.mesh));
            entry.vertices.clear();
        } else if (sameSource) {
            entry.mesh->updateVertices(entry.vertices.data(), entry.vertices.size() * sizeof(float));
            entry.mesh->markContentChanged();
        } else {
            if (entry.mesh) retiredBlendShapeMeshes.push_back(std::move(entry.mesh));
            entry.mesh = std::make_unique<Mesh>(*shared, entry.vertices.data());
        }
    }
    if (!entry.mesh) return shared;
    if (entry.cpuSkinned) {
        // The shader (or applyModelCpuSkinning, just before the draw) skins from the rest pose.
        entry.mesh->updateVertices(entry.vertices.data(), entry.vertices.size() * sizeof(float));
        entry.cpuSkinned = false;
    }
    return entry.mesh.get();
}

void Renderer::applyModelCpuSkinning(const SceneObject& obj) {
    const OBJLoader::LoadedMesh* meshInfo = getModelLoader().getMeshInfo(obj.meshId);
    if (!meshInfo || !meshInfo->mesh) return;
    if (!obj.blendShapes.empty()) {
        Mesh* mesh = modelMeshFor(obj);
        auto it = blendShapeMeshes.find(obj.id);
        if (mesh && it != blendShapeMeshes.end() && it->second.mesh.get() == mesh) {
            applyCpuSkinning(*meshInfo, it->second.vertices, *mesh,
                             obj.skeletal.finalMatrices, obj.skeletal.maxBones);
            it->second.cpuSkinned = true;
            return;
        }
    }
    applyCpuSkinning(*meshInfo, meshInfo->baseVertices, *meshInfo->mesh,
                     obj.skeletal.finalMatrices, obj.skeletal.maxBones);
}

void Renderer::collectBlendShapeMeshes() {
    retiredBlendShapeMeshes.clear();
    // Long enough that a face returning to rest and moving again keeps its buffers.
    constexpr uint64_t kKeepFrames = 300;
    for (auto it = blendShapeMeshes.begin(); it != blendShapeMeshes.end();) {
        if (it->second.lastUsedFrame + kKeepFrames < frameSerial) it = blendShapeMeshes.erase(it);
        else ++it;
    }
}

// OBJLoader implementation
int OBJLoader::loadOBJ(const std::string& filepath, std::string& errorMsg) {
    // Check if already loaded
    for (size_t i = 0; i < loadedMeshes.size(); i++) {
        if (loadedMeshes[i].path == filepath) {
            return static_cast<int>(i);
        }
    }

    tinyobj::attrib_t attrib;
    std::vector<tinyobj::shape_t> shapes;
    std::vector<tinyobj::material_t> materials;
    std::string warn, err;

    std::string baseDir = fs::path(filepath).parent_path().string();
    if (!baseDir.empty()) baseDir += "/";

    bool ret = tinyobj::LoadObj(&attrib, &shapes, &materials, &warn, &err,
                                filepath.c_str(), baseDir.c_str());

    if (!warn.empty()) {
        errorMsg += "Warning: " + warn + "\n";
    }

    if (!err.empty()) {
        errorMsg += "Error: " + err + "\n";
    }

    if (!ret || shapes.empty()) {
        errorMsg += "Failed to load OBJ file: " + filepath;
        return -1;
    }

    std::vector<float> vertices;
    bool hasNormalsInFile = !attrib.normals.empty();

    int faceCount = 0;
    for (const auto& shape : shapes) {
        faceCount += static_cast<int>(shape.mesh.num_face_vertices.size());
    }

    glm::vec3 boundsMin(FLT_MAX);
    glm::vec3 boundsMax(-FLT_MAX);
    std::vector<glm::vec3> triPositions;
    std::vector<glm::vec3> positions;
    std::vector<uint32_t> triangleIndices;

    positions.reserve(attrib.vertices.size() / 3);
    for (size_t i = 0; i + 2 < attrib.vertices.size(); i += 3) {
        positions.emplace_back(attrib.vertices[i], attrib.vertices[i + 1], attrib.vertices[i + 2]);
    }

    for (const auto& shape : shapes) {
        size_t indexOffset = 0;
        for (size_t f = 0; f < shape.mesh.num_face_vertices.size(); f++) {
            int fv = shape.mesh.num_face_vertices[f];

            struct TempVertex {
                glm::vec3 pos;
                glm::vec2 uv;
                glm::vec3 normal;
                bool hasNormal = false;
            };
            std::vector<TempVertex> faceVerts;
            std::vector<int> facePosIndices;
            facePosIndices.reserve(static_cast<size_t>(fv));

            for (int v = 0; v < fv; v++) {
                tinyobj::index_t idx = shape.mesh.indices[indexOffset + v];

                TempVertex tv;
                tv.pos.x = attrib.vertices[3 * size_t(idx.vertex_index) + 0];
                tv.pos.y = attrib.vertices[3 * size_t(idx.vertex_index) + 1];
                tv.pos.z = attrib.vertices[3 * size_t(idx.vertex_index) + 2];

                boundsMin.x = std::min(boundsMin.x, tv.pos.x);
                boundsMin.y = std::min(boundsMin.y, tv.pos.y);
                boundsMin.z = std::min(boundsMin.z, tv.pos.z);
                boundsMax.x = std::max(boundsMax.x, tv.pos.x);
                boundsMax.y = std::max(boundsMax.y, tv.pos.y);
                boundsMax.z = std::max(boundsMax.z, tv.pos.z);

                if (idx.texcoord_index >= 0 && !attrib.texcoords.empty()) {
                    tv.uv.x = attrib.texcoords[2 * size_t(idx.texcoord_index) + 0];
                    tv.uv.y = attrib.texcoords[2 * size_t(idx.texcoord_index) + 1];
                } else {
                    tv.uv = glm::vec2(0.0f);
                }

                if (idx.normal_index >= 0 && hasNormalsInFile) {
                    tv.normal.x = attrib.normals[3 * size_t(idx.normal_index) + 0];
                    tv.normal.y = attrib.normals[3 * size_t(idx.normal_index) + 1];
                    tv.normal.z = attrib.normals[3 * size_t(idx.normal_index) + 2];
                    tv.hasNormal = true;
                }

                faceVerts.push_back(tv);
                facePosIndices.push_back(idx.vertex_index);
            }

            if (!hasNormalsInFile && fv >= 3) {
                glm::vec3 v0 = faceVerts[0].pos;
                glm::vec3 v1 = faceVerts[1].pos;
                glm::vec3 v2 = faceVerts[2].pos;
                glm::vec3 faceNormal = glm::normalize(glm::cross(v1 - v0, v2 - v0));

                for (auto& tv : faceVerts) {
                    tv.normal = faceNormal;
                    tv.hasNormal = true;
                }
            }

            for (int v = 1; v < fv - 1; v++) {
                const TempVertex* tri[3] = { &faceVerts[0], &faceVerts[v], &faceVerts[v+1] };

                int idx0 = facePosIndices[0];
                int idx1 = facePosIndices[v];
                int idx2 = facePosIndices[v + 1];
                if (idx0 >= 0 && idx1 >= 0 && idx2 >= 0) {
                    triangleIndices.push_back(static_cast<uint32_t>(idx0));
                    triangleIndices.push_back(static_cast<uint32_t>(idx1));
                    triangleIndices.push_back(static_cast<uint32_t>(idx2));
                }

                for (int i = 0; i < 3; i++) {
                    triPositions.push_back(tri[i]->pos);
                    vertices.push_back(tri[i]->pos.x);
                    vertices.push_back(tri[i]->pos.y);
                    vertices.push_back(tri[i]->pos.z);
                    vertices.push_back(tri[i]->normal.x);
                    vertices.push_back(tri[i]->normal.y);
                    vertices.push_back(tri[i]->normal.z);
                    vertices.push_back(tri[i]->uv.x);
                    vertices.push_back(tri[i]->uv.y);
                }
            }

            indexOffset += fv;
        }
    }

    if (vertices.empty()) {
        errorMsg += "No vertices found in OBJ file";
        return -1;
    }

    LoadedMesh loaded;
    loaded.path = filepath;
    loaded.name = fs::path(filepath).stem().string();
    loaded.mesh = std::make_unique<Mesh>(vertices.data(), vertices.size() * sizeof(float));
    loaded.vertexCount = static_cast<int>(vertices.size() / 8);
    loaded.faceCount = faceCount;
    loaded.hasNormals = hasNormalsInFile;
    loaded.hasTexCoords = !attrib.texcoords.empty();
    loaded.boundsMin = boundsMin;
    loaded.boundsMax = boundsMax;
    loaded.triangleVertices = std::move(triPositions);
    loaded.positions = std::move(positions);
    loaded.triangleIndices = std::move(triangleIndices);
    loaded.baseVertices = vertices;

    loadedMeshes.push_back(std::move(loaded));
    return static_cast<int>(loadedMeshes.size() - 1);
}

Mesh* OBJLoader::getMesh(int index) {
    if (index < 0 || index >= static_cast<int>(loadedMeshes.size())) {
        return nullptr;
    }
    return loadedMeshes[index].mesh.get();
}

const OBJLoader::LoadedMesh* OBJLoader::getMeshInfo(int index) const {
    if (index < 0 || index >= static_cast<int>(loadedMeshes.size())) {
        return nullptr;
    }
    return &loadedMeshes[index];
}

// Instancer component runtime. One scene object owns a list of instances of "template" scene
// objects; this state turns the visible part of that list into per-material matrix batches that
// the existing InstanceState groups draw. Nothing here allocates per frame once the scratch
// vectors have grown, and everything per-instance (world matrix, bounding sphere) is cached
// until the component, the instancer transform or a template changes.
const std::string kInstancerStandardVertPath = "Resources/Shaders/vert_mdi.glsl";
struct Renderer::InstancerState {
    struct Part {
        int objectId = -1;
        size_t objectIndex = 0;
        int meshId = -1;
        RenderType renderType = RenderType::None;
        glm::mat4 rel{1.0f};                  // part world transform minus the template root translation
        glm::vec3 center{0.0f};               // bounding sphere in the template root frame
        float radius = 0.0f;
        glm::vec3 pos{0.0f}, rot{0.0f}, scale{1.0f};   // part transform when rel was built
        bool windPadded = false;
    };
    struct Template {
        int rootId = -1;
        size_t rootIndex = 0;
        glm::vec3 rootPos{0.0f}, rootRot{0.0f}, rootScale{1.0f};
        std::vector<Part> parts;
        // Objects under the template that are not drawn right now (mesh still loading, or switched
        // off): the cache is rebuilt as soon as one of them becomes drawable.
        std::vector<std::pair<size_t, int>> watch;   // {object index, object id}
        glm::vec3 center{0.0f};
        float radius = 0.0f;
        bool windPadded = false;
    };
    struct ProtoCache {
        std::array<Template, 2> lod;          // [0] = main template, [1] = LOD1 template
        glm::vec3 center{0.0f};               // union of both templates
        float radius = 0.0f;
        bool windPadded = false;
    };
    struct Cache {
        bool valid = false;
        uint64_t revision = 0;
        const void* listPtr = nullptr;
        size_t listSize = 0;
        uint64_t protoHash = 0;
        size_t sceneObjectCount = 0;
        glm::mat4 world{1.0f};
        uint64_t worldHash = 0;
        std::vector<ProtoCache> protos;
        std::vector<glm::mat4> instanceWorld;   // instancer world * instance local
        std::vector<glm::vec4> bounds;          // world centre + radius, cull sphere
        uint64_t lastUse = 0;
        uint64_t buildSerial = 0;               // unique per rebuild: shadow-map reuse must see template edits
    };
    struct Batch {
        int objectIndex = -1;                 // template part object (index into sceneObjects)
        Mesh* mesh = nullptr;
        size_t first = 0, count = 0;          // range in the pool the batch was gathered into
        uint64_t key = 0;                     // InstanceState group key, hashed once per batch
        uint8_t projectModel = 0;
        uint64_t signature = 0;               // content hash for shadow reuse
        CtiLodFadeData lodFade;               // project foliage LOD fade (all zero = off)
        uint64_t lodFadeKey = 0;              // hash of lodFade; split groups that fade differently
    };
    struct ShadowQuery {
        bool sphere = false;
        glm::vec3 sphereCenter{0.0f};
        float sphereRadius = 0.0f;
    };
    std::unordered_map<int, Cache> caches;
    uint64_t epoch = 0;
    std::vector<glm::mat4> viewPool, shadowPool;
    std::vector<Batch> viewBatches, shadowBatches;
    std::vector<std::vector<uint32_t>> buckets;
    std::vector<uint64_t> bucketHash;
    std::vector<int> shadowGroupIds;
    bool shadowSignatureValid = true;
    bool warnedUnsupported = false;

    const std::vector<SceneObject>* streamed = nullptr;   // World::Streamer tiles that carry vegetation instancers
    bool anyInstancer(const RenderableList& objects) const;
    Cache* ensureCache(Renderer& renderer, const RenderableList& objects,
                       const SceneObject& object);
    // Fills `batches`/`pool` with this view's visible instances. `shadow` switches to the
    // shadow rules (castShadows, shadowDistance, optional range sphere). Returns the batch
    // count; `signature` (optional) receives a hash of everything the batches would draw.
    size_t gather(Renderer& renderer, const RenderableList& objects,
                  const glm::vec3& cameraPosition, const std::array<glm::vec4, 6>& planes,
                  uint32_t cullingMask, const ShadowQuery* shadow,
                  std::vector<glm::mat4>& pool, std::vector<Batch>& batches, uint64_t* signature);
    // Appends one leader SceneRenderItem per view batch, in front of the transparent items.
    size_t appendItems(Renderer& renderer, const RenderableList& objects,
                       const glm::mat4& view, const glm::vec3& cameraPosition,
                       std::vector<SceneRenderItem>& items);
};

// Standard-material objects that share a mesh and every material input draw as one
// instanced call (vert_mdi.glsl reads the model matrix per instance). Only items whose
// per-draw uniforms are fully decided by the group key below qualify: the default vertex
// stage, no per-object UV rect (UI sprite fields) or runtime texture swap, no bones, no
// merged/terrain/vegetation batches. Flip to false to compare against one draw per object.
constexpr bool kAutoInstanceStandard = true;

// Renderer implementation
// Reuse original mesh streams; only changed instance transforms are uploaded.
struct Renderer::InstanceState {
    ShaderFileWatcher shaderFiles;
    bool hasNvidiaMemoryInfo = false;
    bool hasAtiMemoryInfo = false;
    double nextTextureBudgetCheck = 0.0;
    struct FailedTexture {
        std::array<std::string, 2> files;
        std::array<fs::file_time_type, 2> times{};
    };
    std::unordered_map<std::string, FailedTexture> failedTextures;
    void rememberFailedTexture(const std::string& path) {
        FailedTexture failed;
        failed.files[0] = Modularity::Platform::ResolveAssetPath(path);
        // An EXR may become loadable when the transcoder creates its PNG sidecar.
        if (MaterialAssetLowercase(fs::path(path).extension().string()) == ".exr")
            failed.files[1] = Modularity::TranscodedTexturePath(failed.files[0]);
        for (size_t i = 0; i < failed.files.size(); ++i) {
            if (failed.files[i].empty()) continue;
            std::error_code error;
            const auto time = fs::last_write_time(failed.files[i], error);
            if (!error) failed.times[i] = time;
            shaderFiles.seed(failed.files[i], failed.times[i]);
        }
        failedTextures[path] = std::move(failed);
    }
    bool failedTextureChanged(const std::string& path) {
        const auto it = failedTextures.find(path);
        if (it == failedTextures.end()) return false;
        for (size_t i = 0; i < it->second.files.size(); ++i) {
            if (!it->second.files[i].empty() &&
                shaderFiles.poll(it->second.files[i], it->second.times[i]) != it->second.times[i]) {
                failedTextures.erase(it);
                return true;
            }
        }
        return false;
    }
    struct Group {
        Mesh* mesh = nullptr;
        GLuint buffer = 0;
        size_t capacity = 0;
        bool submitted = false;
        bool depthPrepassed = false;
        bool forced = false;      // an Instancer part leads it: draw instanced even with one matrix
        uint64_t key = 0, lastUse = 0;
        Shader* program = nullptr;
        std::vector<glm::mat4> matrices, uploaded;
    };
    std::vector<Group> groups;
    std::unordered_map<uint64_t, size_t> lookup;
    static bool StandardItemInstanceable(const SceneRenderItem& item) {
        const SceneObject& obj = *item.obj;
        return item.staticBatch == nullptr && item.terrainBatch < 0 && item.grassBatch < 0 &&
               item.waterBatch < 0 && item.billboardBatch < 0 && !item.oceanItem && !item.wantsGpuSkinning && !item.requiresBlending &&
               (item.vertPath == nullptr || item.vertPath->empty()) &&
               obj.vertexShaderPath.empty() && !obj.hasUI;
    }
    std::vector<int> shadowGroups;
    uint64_t epoch = 0;
    ~InstanceState() { for (auto& g : groups) if (g.buffer) glDeleteBuffers(1, &g.buffer); }
    void begin() {
        ++epoch;
        for (auto& g : groups) {
            g.matrices.clear(); g.submitted=false; g.depthPrepassed=false; g.forced=false;
            // Retire old material/scene keys instead of retaining transform arrays
            // and GPU buffers throughout a long editing session.
            if ((epoch & 63u)==0 && g.mesh && g.lastUse+32<epoch) {
                lookup.erase(g.key);
                if (g.buffer) glDeleteBuffers(1,&g.buffer);
                g=Group{};
            }
        }
    }
    static uint64_t key(const SceneObject& object, Mesh* mesh, const glm::mat4& model) {
        HashKeyVisitor visitor{mesh->getSerial()};
        VisitStaticMergeMaterialKey(object, visitor);
        visitor.flag(glm::determinant(glm::mat3(model)) < 0.0f);
        return visitor.hash;
    }
    int acquire(uint64_t key, Mesh* mesh) {
        auto it=lookup.find(key);
        if (it==lookup.end()) {
            size_t index=groups.size();
            if (index>=1024) {
                index=0;
                for (size_t i=1;i<groups.size();++i) if (groups[i].lastUse<groups[index].lastUse) index=i;
                if (groups[index].lastUse+4>=epoch) return -1;
                lookup.erase(groups[index].key);
                if (groups[index].buffer) glDeleteBuffers(1,&groups[index].buffer);
                groups[index]=Group{};
            } else groups.emplace_back();
            groups[index].mesh=mesh; groups[index].key=key;
            it=lookup.emplace(key,index).first;
        }
        groups[it->second].lastUse=epoch;
        return static_cast<int>(it->second);
    }
    int add(uint64_t key, Mesh* mesh, const glm::mat4& model) {
        const int index=acquire(key,mesh);
        if (index>=0) groups[static_cast<size_t>(index)].matrices.push_back(model);
        return index;
    }
    // Instancer batches arrive as one contiguous run of final matrices.
    int addBulk(uint64_t key, Mesh* mesh, const glm::mat4* matrices, size_t count) {
        const int index=acquire(key,mesh);
        if (index>=0) {
            auto& g=groups[static_cast<size_t>(index)];
            g.matrices.insert(g.matrices.end(),matrices,matrices+count);
            g.forced=true;
        }
        return index;
    }
    void draw(int index) {
        auto& g=groups[static_cast<size_t>(index)];
        const size_t bytes=g.matrices.size()*sizeof(glm::mat4);
        if (!g.buffer) glGenBuffers(1,&g.buffer);
        glBindBuffer(GL_ARRAY_BUFFER,g.buffer);
        const bool grew = g.capacity<g.matrices.size();
        if (grew) {
            g.capacity=std::max(g.matrices.size(),g.capacity*2);
        }
        if (grew || g.uploaded.size()!=g.matrices.size() ||
            std::memcmp(g.uploaded.data(),g.matrices.data(),bytes)!=0) {
            ProfilerScope uploadScope("Instances::Upload", ProfilerSampleCategory::RenderDetail);
            // A cube face, another eye or the forward pass can use a different
            // subset of this group while the previous draw is still in flight.
            // Discard the old storage before replacing the complete matrix list.
            glBufferData(GL_ARRAY_BUFFER,g.capacity*sizeof(glm::mat4),nullptr,GL_STREAM_DRAW);
            glBufferSubData(GL_ARRAY_BUFFER,0,bytes,g.matrices.data());
            g.uploaded=g.matrices;
        }
        ProfilerScope drawScope("Instances::Draw", ProfilerSampleCategory::RenderDetail);
        g.mesh->drawInstanced(g.buffer,static_cast<int>(g.matrices.size()));
    }
    void prepare(Renderer& renderer, std::vector<SceneRenderItem>& items) {
        begin();
        const bool ssrOn = renderer.skybox && renderer.skybox->getSettings().ssrEnabled;
        for (auto& item : items) {
            item.instanceGroup=-1; item.instanceFollower=false;
            if (item.instancerBatch>=0) {
                // Instancer leader: one group key per batch, the whole culled matrix run at once.
                const auto& ib=renderer.instancerState->viewBatches[static_cast<size_t>(item.instancerBatch)];
                if (!item.obj || !item.mesh || item.mesh->isDynamic() || item.mesh->usesBones()) continue;
                if (item.projectModel) {
                    const auto& profile=GetMaterialShaderProfile(item.projectModel);
                    if (!profile.instancing || (ssrOn && profile.gbufferFrag.empty())) continue;
                }
                // The LOD fade is one uniform per draw, so batches only share a group if they fade alike.
                item.instanceGroup=addBulk(HashCombine64(ib.key,ib.lodFadeKey),item.mesh,
                                           renderer.instancerState->viewPool.data()+ib.first,ib.count);
                continue;
            }
            if (!item.obj || !item.mesh || item.multiDrawBatch>=0 || !item.sortOpaque ||
                item.isUiCanvas3D || item.mesh->isDynamic() || item.mesh->usesBones() ||
                item.obj->hasSkeletalAnimation || item.obj->faceCamera || item.obj->spawnFx.active ||
                item.obj->renderType==RenderType::Sprite || item.obj->renderType==RenderType::Mirror ||
                item.obj->runtimeHasAlbedoTextureOverride) continue;
            if (item.projectModel) {
                const auto& profile=GetMaterialShaderProfile(item.projectModel);
                if (!profile.instancing || (ssrOn && profile.gbufferFrag.empty())) continue;
            } else if (!kAutoInstanceStandard || !StandardItemInstanceable(item)) {
                continue;
            }
            uint64_t batchKey=key(*item.obj,item.mesh,item.model);
            batchKey=HashCombine64(batchKey,item.reflectionCube);
            batchKey=HashCombine64(batchKey,HashFloat64(item.reflectionIntensity));
            batchKey=HashCombine64(batchKey,static_cast<uint64_t>(item.bakeArea+1)*2u+(item.bakeDetail?1u:0u));
            item.instanceGroup=add(batchKey,item.mesh,item.model);
        }
        bool droppedLeader=false;
        for (auto& item : items) {
            if (item.instanceGroup<0) { droppedLeader|=item.instancerBatch>=0; continue; }
            auto& g=groups[static_cast<size_t>(item.instanceGroup)];
            if (g.matrices.size()<2 && !g.forced) { item.instanceGroup=-1; continue; }
            if (!g.submitted) {
                if (item.projectModel) {
                    const auto& profile=GetMaterialShaderProfile(item.projectModel);
                    g.program=renderer.getShader(profile.instancedVert,profile.frag);
                    if (ssrOn && !profile.gbufferFrag.empty()) {
                        Shader* surface=renderer.getShader(profile.instancedVert,profile.gbufferFrag);
                        if (!surface || surface==renderer.defaultShader || !surface->ID) g.program=nullptr;
                    }
                } else {
                    // Standard material: the multi-draw vertex stage already reads a per-instance
                    // matrix (attributes 5-8) and matches vert.glsl, so the same fragment stage runs.
                    const std::string& frag=item.fragPath && !item.fragPath->empty() ? *item.fragPath : renderer.defaultFragPath;
                    g.program=renderer.getShader(kInstancerStandardVertPath,frag);
                    if (!g.program || g.program==renderer.defaultShader || !g.program->ID)
                        g.program=renderer.getShader(kInstancerStandardVertPath,renderer.defaultFragPath);
                }
            }
            if (!g.program || g.program==renderer.defaultShader || !g.program->ID) {
                item.instanceGroup=-1; droppedLeader|=item.instancerBatch>=0; continue;
            }
            item.instanceFollower=g.submitted; g.submitted=true;
        }
        if (droppedLeader) {
            // A leader that cannot instance has no meaningful non-instanced draw (its model is
            // only the first instance), so it must not stay in the list.
            items.erase(std::remove_if(items.begin(),items.end(),[](const SceneRenderItem& it) {
                return it.instancerBatch>=0 && it.instanceGroup<0; }),items.end());
        }
    }
};

// ---- Instancer component runtime (see the declaration above InstanceState) -----------------
namespace {

bool InstancerPartUsable(const SceneObject& obj) {
    if (!DrawsOwnMesh(obj)) return false;
    switch (obj.renderType) {
        case RenderType::None:
        case RenderType::Mirror:
        case RenderType::Sprite:
            return false;
        default:
            break;
    }
    return !obj.faceCamera && !obj.hasSkeletalAnimation &&
           !(obj.hasUI && obj.ui.type == UIElementType::Canvas && obj.ui.renderIn3D);
}

float TransformAxisScale(const glm::mat4& m, int axis) {
    return glm::length(glm::vec3(m[axis]));
}

} // namespace

bool Renderer::InstancerState::anyInstancer(const RenderableList& objects) const {
    for (const SceneObject& obj : objects) {
        if (obj.hasInstancer) return true;
    }
    return false;
}

Renderer::InstancerState::Cache* Renderer::InstancerState::ensureCache(
        Renderer& renderer, const RenderableList& objects, const SceneObject& object) {
    const InstancerComponent& comp = object.instancer;
    Cache& c = caches[object.id];
    c.lastUse = epoch;
    const glm::mat4 world = BuildSceneObjectModelMatrix(object);
    const uint64_t protoHash = InstancerRuntime::HashPrototypes(comp.prototypes);

    const auto templateValid = [&](const Template& t) {
        if (t.rootId < 0) return true;
        if (t.rootIndex >= objects.size() || objects[t.rootIndex].id != t.rootId) return false;
        const SceneObject& root = objects[t.rootIndex];
        if (root.position != t.rootPos || root.rotation != t.rootRot || root.scale != t.rootScale) return false;
        for (const Part& part : t.parts) {
            if (part.objectIndex >= objects.size()) return false;
            const SceneObject& o = objects[part.objectIndex];
            if (o.id != part.objectId || o.meshId != part.meshId || o.renderType != part.renderType ||
                (!o.enabled && RenderOwnerId(o) != t.rootId) || o.position != part.pos || o.rotation != part.rot || o.scale != part.scale) {
                return false;
            }
        }
        for (const std::pair<size_t, int>& watched : t.watch) {
            if (watched.first >= objects.size()) return false;
            const SceneObject& o = objects[watched.first];
            if (o.id != watched.second) return false;
            if (o.enabled && InstancerPartUsable(o) && OptimizationState::meshFor(renderer, o, false)) return false;
        }
        return true;
    };
    bool templatesOk = c.valid && c.protoHash == protoHash && c.sceneObjectCount == objects.size() &&
                       c.protos.size() == comp.prototypes.size();
    if (templatesOk) {
        for (const ProtoCache& pc : c.protos) {
            if (!templateValid(pc.lod[0]) || !templateValid(pc.lod[1])) { templatesOk = false; break; }
        }
    }
    const bool listChanged = !c.valid || c.revision != comp.revision ||
                             c.listPtr != comp.instances.get() || c.listSize != comp.instanceCount();
    const bool worldChanged = !c.valid || std::memcmp(&c.world, &world, sizeof(world)) != 0;
    if (templatesOk && !listChanged && !worldChanged) return &c;

    if (!templatesOk) {
        std::unordered_map<int, size_t> idToIndex;
        idToIndex.reserve(objects.size());
        for (size_t i = 0; i < objects.size(); ++i) idToIndex[objects[i].id] = i;

        const auto buildTemplate = [&](int rootId, Template& t) {
            t = Template{};
            const auto rootIt = idToIndex.find(rootId);
            if (rootId < 0 || rootIt == idToIndex.end()) return;
            const SceneObject& root = objects[rootIt->second];
            t.rootId = rootId;
            t.rootIndex = rootIt->second;
            t.rootPos = root.position;
            t.rootRot = root.rotation;
            t.rootScale = root.scale;
            std::vector<size_t> stack{rootIt->second};
            std::vector<char> visited(objects.size(), 0);
            glm::vec3 boundsMin(std::numeric_limits<float>::max());
            glm::vec3 boundsMax(std::numeric_limits<float>::lowest());
            while (!stack.empty() && t.parts.size() < 256) {
                const size_t index = stack.back();
                stack.pop_back();
                if (visited[index]) continue;
                visited[index] = 1;
                const SceneObject& o = objects[index];
                if (o.hasInstancer) continue;   // never draw an instancer through a template
                if (RenderOwnerId(o) != rootId && !o.enabled) {
                    // A part switched off inside the template (the root itself is normally the disabled one).
                    t.watch.emplace_back(index, o.id);
                    continue;
                }
                if (IsMultiMaterialModel(o)) {
                    for (int slot = 0; slot < static_cast<int>(o.meshParts.size()); ++slot) {
                        const auto slotIt = idToIndex.find(SlotObjectId(o.id, slot));
                        if (slotIt != idToIndex.end() && !visited[slotIt->second]) stack.push_back(slotIt->second);
                    }
                }
                if (!InstancerPartUsable(o) || !OptimizationState::meshFor(renderer, o, false)) {
                    if (InstancerPartUsable(o)) t.watch.emplace_back(index, o.id);
                } else {
                    Part part;
                    part.objectId = o.id;
                    part.objectIndex = index;
                    part.meshId = o.meshId;
                    part.renderType = o.renderType;
                    part.pos = o.position;
                    part.rot = o.rotation;
                    part.scale = o.scale;
                    part.rel = BuildSceneObjectModelMatrix(o);
                    part.rel[3] -= glm::vec4(root.position, 0.0f);
                    part.windPadded = o.material.usesProjectShader();
                    glm::vec3 localCenter(0.0f), localExtents(0.0f);
                    if (TryGetObjectLocalBounds(o, localCenter, localExtents)) {
                        part.center = glm::vec3(part.rel * glm::vec4(localCenter, 1.0f));
                        part.radius = glm::length(glm::vec3(localExtents.x * TransformAxisScale(part.rel, 0),
                                                            localExtents.y * TransformAxisScale(part.rel, 1),
                                                            localExtents.z * TransformAxisScale(part.rel, 2)));
                    } else {
                        part.center = glm::vec3(part.rel[3]);
                        part.radius = 50.0f;
                    }
                    if (!std::isfinite(part.radius)) part.radius = 50.0f;
                    boundsMin = glm::min(boundsMin, part.center - glm::vec3(part.radius));
                    boundsMax = glm::max(boundsMax, part.center + glm::vec3(part.radius));
                    t.windPadded = t.windPadded || part.windPadded;
                    t.parts.push_back(part);
                }
                for (int childId : o.childIds) {
                    const auto childIt = idToIndex.find(childId);
                    if (childIt != idToIndex.end() && !visited[childIt->second]) stack.push_back(childIt->second);
                }
            }
            if (!t.parts.empty()) {
                t.center = (boundsMin + boundsMax) * 0.5f;
                float radius = 0.0f;
                for (const Part& part : t.parts) {
                    radius = std::max(radius, glm::length(part.center - t.center) + part.radius);
                }
                t.radius = radius;
            }
        };

        c.protos.assign(comp.prototypes.size(), ProtoCache{});
        for (size_t p = 0; p < comp.prototypes.size(); ++p) {
            const InstancerPrototype& proto = comp.prototypes[p];
            ProtoCache& pc = c.protos[p];
            buildTemplate(proto.sourceObjectId, pc.lod[0]);
            if (proto.lodSourceObjectId >= 0 && proto.lodSourceObjectId != proto.sourceObjectId) {
                buildTemplate(proto.lodSourceObjectId, pc.lod[1]);
            }
            const Template& a = pc.lod[0];
            const Template& b = pc.lod[1];
            if (!a.parts.empty() && !b.parts.empty()) {
                const glm::vec3 lo = glm::min(a.center - glm::vec3(a.radius), b.center - glm::vec3(b.radius));
                const glm::vec3 hi = glm::max(a.center + glm::vec3(a.radius), b.center + glm::vec3(b.radius));
                pc.center = (lo + hi) * 0.5f;
                pc.radius = std::max(glm::length(a.center - pc.center) + a.radius,
                                     glm::length(b.center - pc.center) + b.radius);
            } else if (!a.parts.empty()) {
                pc.center = a.center;
                pc.radius = a.radius;
            } else {
                pc.center = b.center;
                pc.radius = b.radius;
            }
            pc.windPadded = a.windPadded || b.windPadded;
        }
        c.protoHash = protoHash;
        c.sceneObjectCount = objects.size();
    }

    // Per-instance world matrix and cull sphere.
    const size_t count = comp.instanceCount();
    c.instanceWorld.resize(count);
    c.bounds.resize(count);
    for (size_t i = 0; i < count; ++i) {
        const InstancerInstance& inst = (*comp.instances)[i];
        const glm::mat4 m = world * InstancerRuntime::InstanceLocalMatrix(inst);
        c.instanceWorld[i] = m;
        if (inst.prototype >= c.protos.size() || c.protos[inst.prototype].radius <= 0.0f) {
            c.bounds[i] = glm::vec4(glm::vec3(m[3]), -1.0f);   // nothing to draw
            continue;
        }
        const ProtoCache& pc = c.protos[inst.prototype];
        float radius = pc.radius * TransformAxisScale(m, 1);
        if (pc.windPadded) radius = ProjectWindPaddedRadius(radius);
        c.bounds[i] = glm::vec4(glm::vec3(m * glm::vec4(pc.center, 1.0f)), radius);
    }
    uint64_t worldHash = 1469598103934665603ull;
    for (int col = 0; col < 4; ++col) {
        for (int row = 0; row < 4; ++row) worldHash = HashCombine64(worldHash, HashFloat64(world[col][row]));
    }
    c.worldHash = worldHash;
    c.world = world;
    c.revision = comp.revision;
    c.buildSerial = InstancerComponent::NextRevision();
    c.listPtr = comp.instances.get();
    c.listSize = count;
    c.valid = true;
    return &c;
}

size_t Renderer::InstancerState::gather(Renderer& renderer, const RenderableList& objects,
                                        const glm::vec3& cameraPosition,
                                        const std::array<glm::vec4, 6>& planes, uint32_t cullingMask,
                                        const ShadowQuery* shadow, std::vector<glm::mat4>& pool,
                                        std::vector<Batch>& batches, uint64_t* signature) {
    pool.clear();
    batches.clear();
    if (signature) *signature = 0;
    if (shadow) shadowSignatureValid = true;
    const size_t sceneCount = objects.size();
    const size_t totalCount = sceneCount + (streamed ? streamed->size() : 0);
    // Largest draw distance of any prototype of a streamed tile (tile-level early-out below).
    for (size_t objectIndex = 0; objectIndex < totalCount; ++objectIndex) {
        const bool isStreamed = objectIndex >= sceneCount;
        const SceneObject& object = isStreamed ? (*streamed)[objectIndex - sceneCount] : objects[objectIndex];
        if (!object.hasInstancer || !object.instancer.enabled || object.instancer.instanceCount() == 0) continue;
        if (!IsObjectEnabledInHierarchy(object)) continue;
        if (isStreamed) {
            // Whole-tile rejection before any per-instance work: outside the view frustum, or farther than every
            // prototype can be drawn.
            float maxDraw = 0.0f;
            for (const InstancerPrototype& proto : object.instancer.prototypes)
                maxDraw = std::max(maxDraw, shadow ? std::max(proto.shadowDistance, 0.0f) : (proto.maxDrawDistance > 0.0f ? proto.maxDrawDistance : 1.0e9f));
            const glm::vec3 tileCenter = object.position + glm::vec3(0.0f, 20.0f, 0.0f);
            const float tileRadius = 256.0f * 0.7072f + 60.0f;
            const glm::vec3 toCam = tileCenter - cameraPosition;
            if (std::sqrt(glm::dot(toCam, toCam)) - tileRadius > maxDraw) continue;
            if (!RenderOpt::SphereInsidePlanes(planes, tileCenter, tileRadius)) {
                if (!(shadow && shadow->sphere)) continue;
            }
        }
        if (!shadow && cullingMask != 0xFFFFFFFFu &&
            (cullingMask & (1u << (static_cast<uint32_t>(object.layer) & 31u))) == 0u) continue;
        Cache* cache = ensureCache(renderer, objects, object);
        if (!cache) continue;
        const InstancerComponent& comp = object.instancer;
        const std::vector<InstancerInstance>& list = *comp.instances;
        const size_t protoCount = cache->protos.size();
        if (protoCount == 0) continue;

        if (buckets.size() < protoCount * 2) {
            buckets.resize(protoCount * 2);
            bucketHash.resize(protoCount * 2);
        }
        for (size_t b = 0; b < protoCount * 2; ++b) {
            buckets[b].clear();
            bucketHash[b] = 1469598103934665603ull;
        }

        for (size_t i = 0; i < list.size(); ++i) {
            const uint16_t p = list[i].prototype;
            const glm::vec4& bound = cache->bounds[i];
            if (p >= protoCount || bound.w < 0.0f) continue;
            const InstancerPrototype& proto = comp.prototypes[p];
            if (shadow && !proto.castShadows) continue;
            const glm::vec3 center(bound);
            const glm::vec3 toCamera = center - cameraPosition;
            const float distance = std::sqrt(glm::dot(toCamera, toCamera));
            if (proto.maxDrawDistance > 0.0f && distance - bound.w > proto.maxDrawDistance) continue;
            if (isStreamed && list[i].tint != 255 && renderer.billboardParams.enabled) {
                // Streamed mesh trees thin out by rank between the full and end distances; the impostor layer
                // (billboard_vert.glsl) draws exactly the trees dropped here.
                const float full = renderer.billboardParams.meshFullDistance, end = renderer.billboardParams.meshEndDistance;
                const float keep = std::min(1.0f, std::max(0.0f, 1.0f - (distance - full) / std::max(end - full, 1.0f)));
                if (static_cast<float>(list[i].tint) / 254.0f > keep) continue;
            }
            if (shadow) {
                if (proto.shadowDistance > 0.0f && distance - bound.w > proto.shadowDistance) continue;
                if (shadow->sphere) {
                    const glm::vec3 fromLight = center - shadow->sphereCenter;
                    const float reach = shadow->sphereRadius + bound.w;
                    if (glm::dot(fromLight, fromLight) > reach * reach) continue;
                }
            }
            if (!RenderOpt::SphereInsidePlanes(planes, center, bound.w)) continue;
            const bool useLod = proto.lodDistance > 0.0f && distance > proto.lodDistance &&
                                !cache->protos[p].lod[1].parts.empty();
            const size_t bucket = static_cast<size_t>(p) * 2 + (useLod ? 1u : 0u);
            buckets[bucket].push_back(static_cast<uint32_t>(i));
            bucketHash[bucket] = HashCombine64(bucketHash[bucket], i);
        }

        for (size_t p = 0; p < protoCount; ++p) {
            for (size_t lod = 0; lod < 2; ++lod) {
                const std::vector<uint32_t>& visible = buckets[p * 2 + lod];
                if (visible.empty()) continue;
                const Template& t = cache->protos[p].lod[lod];
                for (const Part& part : t.parts) {
                    const SceneObject& partObject = objects[part.objectIndex];
                    Mesh* mesh = OptimizationState::meshFor(renderer, partObject, false); // rest shape
                    if (!mesh || mesh->isDynamic() || mesh->usesBones() ||
                        partObject.runtimeHasAlbedoTextureOverride) {
                        continue;
                    }
                    const ProjectModel project = ResolveProjectModel(partObject);
                    if (project == ProjectModel::None && !partObject.vertexShaderPath.empty()) continue;
                    Batch batch;
                    batch.objectIndex = static_cast<int>(part.objectIndex);
                    batch.mesh = mesh;
                    batch.first = pool.size();
                    batch.count = visible.size();
                    batch.projectModel = static_cast<uint8_t>(project);
                    pool.resize(batch.first + batch.count);
                    glm::mat4* out = pool.data() + batch.first;
                    for (size_t k = 0; k < visible.size(); ++k) {
                        out[k] = cache->instanceWorld[visible[k]] * part.rel;
                    }
                    batch.key = InstanceState::key(partObject, mesh, out[0]);
                    // buildSerial changes with every cache rebuild (instance list, instancer transform,
                    // prototype settings or template edits), so edits can never reuse a stale shadow map.
                    uint64_t sig = HashCombine64(static_cast<uint64_t>(partObject.id), cache->buildSerial);
                    sig = HashCombine64(sig, cache->worldHash);
                    sig = HashCombine64(sig, HashFloat64(partObject.material.alpha));
                    sig = HashCombine64(sig, HashFloat64(partObject.material.alphaCutoff));
                    sig = HashCombine64(sig, renderer.textureCacheGeneration);
                    sig = HashCombine64(sig, bucketHash[p * 2 + lod]);
                    sig = HashCombine64(sig, mesh->getSerial());
                    sig = HashCombine64(sig, batch.key);
                    batch.signature = sig;
                    if (project != ProjectModel::None) {
                        // Leaves shrink over a band that ends exactly where this loop switches
                        // LOD (centre distance > lodDistance) or culls (distance - radius >
                        // maxDrawDistance). Same values in shadow passes: casters are measured
                        // from the scene camera too, so the shadows fade with the leaves.
                        const ProtoCache& pc = cache->protos[p];
                        const InstancerPrototype& proto = comp.prototypes[p];
                        const bool switches = lod == 0 && proto.lodDistance > 0.0f && !pc.lod[1].parts.empty();
                        const float lodSwitch = switches ? proto.lodDistance : 0.0f;
                        const float maxDraw = std::max(proto.maxDrawDistance, 0.0f);
                        CtiLodFadeData& fade = batch.lodFade;
                        fade.fade = glm::vec4(lodSwitch, switches ? std::clamp(lodSwitch * 0.2f, 0.5f, 4.0f) : 0.0f,
                                              maxDraw, maxDraw > 0.0f ? std::clamp(maxDraw * 0.15f, 1.0f, 6.0f) : 0.0f);
                        if (fade.fade.y > 0.0f || fade.fade.w > 0.0f) {
                            fade.invRel = glm::inverse(part.rel);
                            fade.sphere = glm::vec4(pc.center, pc.windPadded ? -pc.radius : pc.radius);
                            uint64_t fk = 1469598103934665603ull;
                            for (int col = 0; col < 4; ++col) {
                                fk = HashCombine64(fk, HashFloat64(fade.fade[col]));
                                fk = HashCombine64(fk, HashFloat64(fade.sphere[col]));
                                for (int row = 0; row < 4; ++row) fk = HashCombine64(fk, HashFloat64(fade.invRel[col][row]));
                            }
                            batch.lodFadeKey = fk;
                        } else {
                            fade = CtiLodFadeData{};
                        }
                    }
                    if (shadow && project != ProjectModel::None) shadowSignatureValid = false;
                    if (signature) *signature = HashCombine64(*signature, sig);
                    batches.push_back(batch);
                }
            }
        }
    }
    // Retire caches of instancers that no longer exist.
    if (!shadow) {
        ++epoch;
        if ((epoch & 255u) == 0) {
            for (auto it = caches.begin(); it != caches.end();) {
                if (it->second.lastUse + 256 < epoch) it = caches.erase(it); else ++it;
            }
        }
    }
    return batches.size();
}

size_t Renderer::InstancerState::appendItems(Renderer& renderer, const RenderableList& objects,
                                             const glm::mat4& view, const glm::vec3& cameraPosition,
                                             std::vector<SceneRenderItem>& items) {
    size_t appended = 0;
    const size_t oldSize = items.size();
    for (size_t batchIndex = 0; batchIndex < viewBatches.size(); ++batchIndex) {
        const Batch& batch = viewBatches[batchIndex];
        const SceneObject& obj = objects[static_cast<size_t>(batch.objectIndex)];
        items.emplace_back();
        SceneRenderItem& item = items.back();
        item.obj = &obj;
        item.mesh = batch.mesh;
        item.model = viewPool[batch.first];
        item.sortCenter = glm::vec3(item.model[3]);
        item.depthSortCenter = item.sortCenter;
        item.vertPath = &obj.vertexShaderPath;
        item.fragPath = &obj.fragmentShaderPath;
        item.material = obj.material;
        item.materialPath = &obj.materialPath;
        item.albedoTexturePath = &obj.albedoTexturePath;
        item.overlayTexturePath = &obj.overlayTexturePath;
        item.normalMapPath = &obj.normalMapPath;
        item.metallicRoughnessMapPath = &obj.metallicRoughnessMapPath;
        item.metallicMapPath = &obj.metallicMapPath;
        item.roughnessMapPath = &obj.roughnessMapPath;
        item.opacityMapPath = &obj.opacityMapPath;
        item.emissiveMapPath = &obj.emissiveMapPath;
        item.occlusionMapPath = &obj.occlusionMapPath;
        item.heightMapPath = &obj.heightMapPath;
        item.useOverlay = obj.useOverlay;
        const ProjectModel projectModel = static_cast<ProjectModel>(batch.projectModel);
        if (projectModel != ProjectModel::None) {
            const ProjectPrograms& programs = GetProjectPrograms(projectModel);
            item.vertPath = &programs.vert;
            item.fragPath = &programs.frag;
            item.projectModel = batch.projectModel;
        }
        item.doubleSided = ProfileTwoSided(projectModel);
        item.requiresBlending = false;
        item.sortOpaque = true;
        item.reflectionResolved = true;   // instancer groups never use a reflection probe
        item.instancerBatch = static_cast<int>(batchIndex);
        const glm::vec3 viewSpaceCenter = glm::vec3(view * glm::vec4(item.depthSortCenter, 1.0f));
        item.cameraDepth = -viewSpaceCenter.z;
        const glm::vec3 toCamera = item.depthSortCenter - cameraPosition;
        item.cameraDistanceSq = glm::dot(toCamera, toCamera);
        ++appended;
    }
    if (appended > 0) {
        // Opaque items come first in both queue builders; keep the leaders with them so the
        // lazy skybox still draws before the first transparent item.
        const auto firstTransparent = std::find_if(items.begin(), items.begin() + static_cast<std::ptrdiff_t>(oldSize),
            [](const SceneRenderItem& it) { return !it.sortOpaque; });
        std::rotate(firstTransparent, items.begin() + static_cast<std::ptrdiff_t>(oldSize), items.end());
    }
    return appended;
}

struct Renderer::StereoState {
#if MODULARITY_OPENGL_ES
    using AttachMultiview = void(GL_APIENTRY*)(GLenum, GLenum, GLuint, GLint, GLint, GLsizei);
    using TextureView = void(GL_APIENTRY*)(GLuint, GLenum, GLuint, GLenum, GLuint, GLuint, GLuint, GLuint);
#else
    using AttachMultiview = void(APIENTRY*)(GLenum, GLenum, GLuint, GLint, GLint, GLsizei);
    using TextureView = void(APIENTRY*)(GLuint, GLenum, GLuint, GLenum, GLuint, GLuint, GLuint, GLuint);
#endif
    AttachMultiview attach = nullptr;
    TextureView textureView = nullptr;
    bool rendering = false;
    bool geometryActive = false;
    GLuint framebuffer = 0, color = 0, depth = 0;
    GLuint layers[2] = {};
    GLuint surface = 0, surfaceFramebuffer = 0, surfaceLayers[2] = {};
    GLuint surfaceViews[2] = {};
    RenderTarget eyeTargets[2]; // FBOs are owned by layers; textures are storage-sharing views.
    int width = 0, height = 0;
    GLenum colorFormat = GL_RGBA16F;
    Camera eyes[2];
    glm::mat4 views[2], projections[2];
    GLuint destinations[2] = {};
    Shader* monoDefault = nullptr;
    Shader* multiviewDefault = nullptr;
    std::vector<const SceneObject*> checkedCustoms;

    void release() {
        for (auto& target : eyeTargets) {
            if (target.texture) glDeleteTextures(1, &target.texture);
            if (target.depthTexture) glDeleteTextures(1, &target.depthTexture);
            target = RenderTarget{};
        }
        glDeleteTextures(2, surfaceViews);
        surfaceViews[0] = surfaceViews[1] = 0;
        if (framebuffer) glDeleteFramebuffers(1, &framebuffer);
        glDeleteFramebuffers(2, layers);
        if (color) glDeleteTextures(1, &color);
        if (depth) glDeleteTextures(1, &depth);
        if (surface) glDeleteTextures(1, &surface);
        if (surfaceFramebuffer) glDeleteFramebuffers(1, &surfaceFramebuffer);
        glDeleteFramebuffers(2, surfaceLayers);
        surface = surfaceFramebuffer = surfaceLayers[0] = surfaceLayers[1] = 0;
        framebuffer = color = depth = layers[0] = layers[1] = 0;
        width = height = 0;
    }
    ~StereoState() { release(); }

    GLuint makeView(GLuint storage, GLenum format, int eye, GLint filter = GL_NEAREST) {
        GLuint view = 0; glGenTextures(1, &view);
        textureView(view, GL_TEXTURE_2D, storage, format, 0, 1, eye, 1);
        glBindTexture(GL_TEXTURE_2D, view);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        return view;
    }

    bool ensureSurface() {
        if (surfaceFramebuffer) return true;
        glGenTextures(1, &surface); glBindTexture(GL_TEXTURE_2D_ARRAY, surface);
        if (textureView) glTexStorage3D(GL_TEXTURE_2D_ARRAY, 1, GL_RGBA16F, width, height, 2);
        else glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_RGBA16F, width, height, 2, 0, GL_RGBA, GL_HALF_FLOAT, nullptr);
        glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glGenFramebuffers(1, &surfaceFramebuffer);
        glBindFramebuffer(GL_FRAMEBUFFER, surfaceFramebuffer);
        attach(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, surface, 0, 0, 2);
        attach(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, depth, 0, 0, 2);
        bool complete = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
        glGenFramebuffers(2, surfaceLayers);
        for (int eye = 0; eye < 2; ++eye) {
            glBindFramebuffer(GL_FRAMEBUFFER, surfaceLayers[eye]);
            glFramebufferTextureLayer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, surface, 0, eye);
            glFramebufferTextureLayer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, depth, 0, eye);
            complete = complete && glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
            if (textureView) {
                surfaceViews[eye] = makeView(surface, GL_RGBA16F, eye);
                glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, surfaceViews[eye], 0);
                glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, eyeTargets[eye].depthTexture, 0);
                complete = complete && glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
            }
        }
        glBindTexture(GL_TEXTURE_2D_ARRAY, 0);
        if (!complete) release();
        return complete;
    }

    bool ensure(int w, int h, bool hdr) {
        if (!attach) {
            if (!Modularity::XR::XRMultiviewSupported()) return false;
#if MODULARITY_OPENGL_ES
            attach = reinterpret_cast<AttachMultiview>(eglGetProcAddress("glFramebufferTextureMultiviewOVR"));
#else
            attach = reinterpret_cast<AttachMultiview>(glfwGetProcAddress("glFramebufferTextureMultiviewOVR"));
#endif
            if (!attach) return false;
#if MODULARITY_OPENGL_ES
            GLint extensions = 0; glGetIntegerv(GL_NUM_EXTENSIONS, &extensions);
            for (int i = 0; i < extensions; ++i) {
                const char* name = reinterpret_cast<const char*>(glGetStringi(GL_EXTENSIONS, i));
                if (name && std::strcmp(name, "GL_EXT_texture_view") == 0)
                    textureView = reinterpret_cast<TextureView>(eglGetProcAddress("glTextureViewEXT"));
                else if (name && std::strcmp(name, "GL_OES_texture_view") == 0)
                    textureView = reinterpret_cast<TextureView>(eglGetProcAddress("glTextureViewOES"));
            }
#else
            if (GLAD_GL_VERSION_4_3 && glad_glTextureView && glad_glTexStorage3D)
                textureView = glad_glTextureView;
#endif
            const char* forceCopy = std::getenv("MODULARITY_STEREO_COPY_RESOLVE");
            if (forceCopy && *forceCopy == '1') textureView = nullptr;
        }
        const GLenum requestedFormat = hdr ? GL_RGBA16F : GL_RGB8;
        if (framebuffer && width == w && height == h && colorFormat == requestedFormat) return true;
        release();
        colorFormat = requestedFormat;
        width = w; height = h;
        for (int i = 0; i < 2; ++i) {
            GLuint& texture = i == 0 ? color : depth;
            glGenTextures(1, &texture);
            glBindTexture(GL_TEXTURE_2D_ARRAY, texture);
            if (textureView) glTexStorage3D(GL_TEXTURE_2D_ARRAY, 1, i == 0 ? colorFormat : GL_DEPTH24_STENCIL8, w, h, 2);
            else glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, i == 0 ? colorFormat : GL_DEPTH24_STENCIL8,
                         w, h, 2, 0, i == 0 ? (hdr ? GL_RGBA : GL_RGB) : GL_DEPTH_STENCIL,
                         i == 0 ? (hdr ? GL_HALF_FLOAT : GL_UNSIGNED_BYTE) : GL_UNSIGNED_INT_24_8, nullptr);
            glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        }
        glGenFramebuffers(1, &framebuffer);
        glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
        attach(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, color, 0, 0, 2);
        attach(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, depth, 0, 0, 2);
        bool complete = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
        glGenFramebuffers(2, layers);
        for (int eye = 0; eye < 2; ++eye) {
            glBindFramebuffer(GL_FRAMEBUFFER, layers[eye]);
            glFramebufferTextureLayer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, color, 0, eye);
            glFramebufferTextureLayer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, depth, 0, eye);
            complete = complete && glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
            if (textureView) {
                auto& target = eyeTargets[eye];
                target.fbo = layers[eye]; target.width = w; target.height = h;
                target.texture = makeView(color, colorFormat, eye, GL_LINEAR);
                target.depthTexture = makeView(depth, GL_DEPTH24_STENCIL8, eye);
                target.hdr = hdr; target.depthSampleable = true;
                glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, target.texture, 0);
                glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, target.depthTexture, 0);
                complete = complete && glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
            }
        }
        glBindTexture(GL_TEXTURE_2D_ARRAY, 0);
        if (!complete) release();
        return complete;
    }
};

void Renderer::uploadStereoUniforms(Shader* program) {
    if (!program || !stereoState || !stereoState->geometryActive) return;
    static const std::string viewName = "moduStereo_view", projectionName = "moduStereo_projection";
    static const std::string positionNames[2] = {"moduStereo_viewPos[0]", "moduStereo_viewPos[1]"};
    program->setMat4Array(viewName, stereoState->views, 2);
    program->setMat4Array(projectionName, stereoState->projections, 2);
    program->setVec3(positionNames[0], stereoState->eyes[0].position);
    program->setVec3(positionNames[1], stereoState->eyes[1].position);
}

Renderer::Renderer() = default;

// Called between frames, before the loaders destroy any mesh referenced by a draw batch.
// Keep the renderer, shared programs and main viewport alive for the launcher.
void Renderer::releaseProjectResources() {
    if (instanceState) {
        for (auto& group : instanceState->groups) {
            if (group.buffer) glDeleteBuffers(1, &group.buffer);
        }
        instanceState->groups.clear();
        instanceState->lookup.clear();
        instanceState->shadowGroups.clear();
        instanceState->failedTextures.clear();
    }
    instancerState.reset();
    materialSlotState.reset();
    streamedTerrain = nullptr;
    staticMergeBatches.clear();
    staticMergeSourceIds.clear();
    staticMergeSceneSignature = 0;
    blendShapeMeshes.clear();
    retiredBlendShapeMeshes.clear();
    shadowCasterScratch.clear();
    shadowCasterOptScratch.clear();
    selectionOutlineCurrentDrawScratch.clear();
    selectionOutlinePreviousDrawScratch.clear();
    selectionOutlinePrevIds.clear();
    selectionOutlineVisualIds.clear();
    previewMotionHistory.clear();
    clearHistory();
    if (optState) {
        optState->releaseGpuResources();
#if !MODULARITY_OPENGL_ES
        if (optState->cullProgram) glDeleteProgram(optState->cullProgram);
        if (optState->hiZProgram) glDeleteProgram(optState->hiZProgram);
#endif
        optState.reset();
    }
    releaseTexelSplat();
    for (auto& entry : extraPreviewTargets) {
        releaseRenderTarget(entry.second);
    }
    extraPreviewTargets.clear();
    extraPreviewTargetLastUsed.clear();
    for (auto& entry : shadowCubeMaps) {
        if (entry.second.fbo) glDeleteFramebuffers(1, &entry.second.fbo);
        if (entry.second.depthCube) glDeleteTextures(1, &entry.second.depthCube);
    }
    shadowCubeMaps.clear();
    for (auto& entry : shadowDirectionalMaps) {
        if (entry.second.fbo) glDeleteFramebuffers(1, &entry.second.fbo);
        if (entry.second.depthTexture) glDeleteTextures(1, &entry.second.depthTexture);
    }
    shadowDirectionalMaps.clear();
    releaseMirrorTargets();
    for (auto& entry : reflectionCastTargets) {
        releaseReflectionCastTarget(entry.second);
    }
    reflectionCastTargets.clear();
    releaseSkyboxReflectionTarget(skyboxReflectionTarget);
    for (auto& entry : uiTargets) {
        releaseRenderTarget(entry.second);
    }
    uiTargets.clear();
    uiTargetViews.clear();
    for (auto& entry : uiTargetAtlases) {
        releaseRenderTarget(entry.second.target);
    }
    uiTargetAtlases.clear();
    releaseParticleBuffers();
    releaseRainResources();
    if (terrainState) terrainState->release();
    releaseTextureArrays();
    terrainState.reset();
    releaseVoxelGI();
    voxelGI.staticDraws.clear();
    voxelGI.dynamicDraws.clear();
    voxelGI.motion.clear();
    voxelGI.brickScratch.clear();
    releaseBakedGI();
    for (BakeArea& area : bakeAreas) {
        for (BakeAreaVariant& variant : area.variants) releaseBakedState(variant.state);
    }
    bakeAreas.clear();
    if (bakeAreaLoad) stepBakeAreaLoad(true);
    bakeAreaLoad.reset();
    releaseGIScreenTargets();
    textureCacheBilinear.clear();
    textureCachePoint.clear();
    normalTextureCacheBilinear.clear();
    normalTextureCachePoint.clear();
    textureCacheUsageBytes = 0;
    ++textureCacheGeneration;
    missingTextureRetryAfter.clear();
    textureLoadErrors.clear();
    textureFormatOverrides.clear();
    textureKeyRoot.clear();
}

Renderer::~Renderer() {
    rendererShuttingDown = true;
    stereoState.reset();
    instanceState.reset();
    releaseProjectResources();
    shaderCache.clear();
    shader = nullptr;
    defaultShader = nullptr;
    delete texture1;
    delete texture2;
    delete cubeMesh;
    delete sphereMesh;
    delete capsuleMesh;
    for (auto& [ratioKey, mesh] : capsuleColliderMeshes) delete mesh;
    capsuleColliderMeshes.clear();
    delete planeMesh;
    delete torusMesh;
    delete skybox;
    delete postShader;
    delete aoShader;
    delete aoBlurShader;
    delete compositeShader;
    delete bloomDownShader;
    delete bloomUpShader;
    delete shadowDepthShader;
    delete directionalShadowDepthShader;
    if (previewTarget.fbo) glDeleteFramebuffers(1, &previewTarget.fbo);
    if (previewTarget.texture) glDeleteTextures(1, &previewTarget.texture);
    if (previewTarget.rbo) glDeleteRenderbuffers(1, &previewTarget.rbo);
    if (postTarget.fbo) glDeleteFramebuffers(1, &postTarget.fbo);
    if (postTarget.texture) glDeleteTextures(1, &postTarget.texture);
    if (postTarget.rbo) glDeleteRenderbuffers(1, &postTarget.rbo);
#if !MODULARITY_OPENGL_ES
    if (shadowCompareSampler) glDeleteSamplers(1, &shadowCompareSampler);
#endif
    releaseRenderTarget(volumetricTarget);
    releaseRenderTarget(volumetricBlurTarget);
    releaseRenderTarget(ssrTarget);
    releaseSurfaceTarget();
    gpuSpanRelease(giPrepassSpan);
    gpuSpanRelease(giTraceSpan);
    gpuSpanRelease(primaryViewSpan);
    for (unsigned int* program : {&voxelGI.clearProgram, &voxelGI.injectProgram, &voxelGI.mipBaseProgram,
                                  &voxelGI.mipVolumeProgram, &voxelGI.bounceProgram}) {
        if (*program) glDeleteProgram(*program);
        *program = 0;
    }
    releaseXREyePreviews();
    releaseRenderTarget(polarizationTarget);
    releaseRenderTarget(externalSceneTarget);
    releaseRenderTarget(previewPostTarget);
    releaseRenderTarget(externalPostTarget);
    releaseRenderTarget(overlayCaptureTarget);
    releaseRenderTarget(bandLayerTarget);
    releaseRenderTarget(bandCaptureTarget);
    releaseRenderTarget(aoTarget);
    releaseRenderTarget(aoBlurTarget);
    releaseBloomChain(viewportBloomChain);
    releaseBloomChain(auxBloomChain);
    releasePostGpuTimer(viewportPostGpuTimer);
    releasePostGpuTimer(auxPostGpuTimer);
    if (selectionMaskTarget.fbo) glDeleteFramebuffers(1, &selectionMaskTarget.fbo);
    if (selectionMaskTarget.texture) glDeleteTextures(1, &selectionMaskTarget.texture);
    if (selectionMaskTarget.rbo) glDeleteRenderbuffers(1, &selectionMaskTarget.rbo);
    if (framebuffer) glDeleteFramebuffers(1, &framebuffer);
    if (viewportTexture) glDeleteTextures(1, &viewportTexture);
    if (sceneDepthTexture) glDeleteTextures(1, &sceneDepthTexture);
    if (quadVBO) glDeleteBuffers(1, &quadVBO);
    if (quadVAO) glDeleteVertexArrays(1, &quadVAO);
    if (debugWhiteTexture) glDeleteTextures(1, &debugWhiteTexture);
    if (missingMaterialFallbackTexture) glDeleteTextures(1, &missingMaterialFallbackTexture);
}

Texture* Renderer::getTexture(const std::string& path, MaterialProperties::TextureFilter filter,
                              bool preserveDataPrecision) {
    if (path.empty()) return nullptr;
    if (!moduRenderContextLive()) {
        static bool warnedNoContext = false;
        if (!warnedNoContext) {
            std::cerr << "[Renderer] Texture request without an OpenGL context. Returning null texture.\n";
            warnedNoContext = true;
        }
        return nullptr;
    }
    bool point = (filter == MaterialProperties::TextureFilter::Point);
    auto& cache = preserveDataPrecision
        ? (point ? normalTextureCachePoint : normalTextureCacheBilinear)
        : (point ? textureCachePoint : textureCacheBilinear);
    const double nowSec = glfwGetTime();
    auto missingIt = missingTextureRetryAfter.find(path);
    if (missingIt != missingTextureRetryAfter.end()) {
        if (nowSec < missingIt->second) {
            if (!instanceState || !instanceState->failedTextureChanged(path)) return nullptr;
        }
        missingTextureRetryAfter.erase(missingIt);
    }
    auto it = cache.find(path);
    if (it != cache.end()) {
        it->second.lastUsedTime = nowSec;
        it->second.lastUsedFrame = frameSerial;
        return it->second.texture.get();
    }

    ProfilerScope loadScope("Texture::LoadAndUpload", ProfilerSampleCategory::Asset);
    GLenum minFilter = point ? GL_NEAREST_MIPMAP_NEAREST : GL_LINEAR_MIPMAP_LINEAR;
    GLenum magFilter = point ? GL_NEAREST : GL_LINEAR;
    TextureFormatPolicy policy = preserveDataPrecision
        ? TextureFormatPolicy::Full : getTextureFormatOverride(path);
    if (policy == TextureFormatPolicy::Auto) policy = defaultTextureFormatPolicy;
    const std::string loadPath = Modularity::ResolveLoadableTexturePath(path);
    if (texturePrefetchView && !texturePrefetchView->queued) queueVisibleTextures(*texturePrefetchView);
    std::unique_ptr<Texture> tex;
    if (texturePrefetcher) {
        DecodedTexture decoded;
        if (texturePrefetcher->Take(loadPath, decoded) && decoded.maxDimension == Texture::GetMaxDimension()) {
            if (!decoded.error.empty()) {
                std::cerr << "Failed to load texture: " << loadPath << " (" << decoded.error << ")\n";
            }
            tex = std::make_unique<Texture>(decoded, GL_REPEAT, GL_REPEAT, minFilter, magFilter, policy);
        }
    }
    if (!tex) tex = std::make_unique<Texture>(loadPath, GL_REPEAT, GL_REPEAT, minFilter, magFilter, policy);
    ++textureCacheGeneration;
    if (!tex->GetID()) {
        // Don't decode unchanged bad data on a timer: a group of unsupported EXRs
        // can block submission for hundreds of ms each time the timer expires.
        // Poll their timestamps off-thread; explicit invalidation also clears this.
        const bool unreadable = !Modularity::Platform::GetAssetSource().Exists(loadPath);
        if (!unreadable && instanceState) instanceState->rememberFailedTexture(path);
        missingTextureRetryAfter[path] = unreadable || !instanceState
            ? nowSec + 1.0 : std::numeric_limits<double>::infinity();
        textureLoadErrors[path] = tex->GetLoadError();
        return nullptr;
    }
    textureLoadErrors.erase(path);
    CachedTextureEntry entry;
    entry.approxBytes = tex->GetApproxMemoryBytes();
    entry.lastUsedTime = nowSec;
    entry.lastUsedFrame = frameSerial;
    entry.texture = std::move(tex);
    Texture* raw = entry.texture.get();
    textureCacheUsageBytes += entry.approxBytes;
    cache[path] = std::move(entry);
    purgeTextureCacheIfNeeded();
    return raw;
}

// Starts decoding every texture the objects in this view need and that is not loaded yet.
void Renderer::queueVisibleTextures(TexturePrefetchView& view) {
    view.queued = true;
    if (!view.sceneObjects) return;
    std::vector<std::string> wanted;
    std::unordered_set<std::string> seen;
    const auto want = [&](const std::string& path) {
        if (path.empty() || !seen.insert(path).second) return;
        if (textureCacheBilinear.count(path) || textureCachePoint.count(path) ||
            normalTextureCacheBilinear.count(path) || normalTextureCachePoint.count(path) ||
            missingTextureRetryAfter.count(path)) return;
        wanted.push_back(Modularity::ResolveLoadableTexturePath(path));
    };
    const FrustumPlanes frustum = BuildFrustumPlanes(view.viewProjection);
    for (const SceneObject& obj : *view.sceneObjects) {
        if (!IsObjectEnabledInHierarchy(obj) || !DrawsOwnMesh(obj)) continue;
        const bool wantPbr = obj.material.pbrEnabled || ResolveProjectModel(obj) != ProjectModel::None;
        if (obj.albedoTexturePath.empty() && obj.normalMapPath.empty() && !wantPbr) continue;
        glm::vec3 center;
        float radius = 0.0f;
        const glm::mat4 model = BuildSceneObjectModelMatrix(obj, &view.cameraPosition, &view.cameraUp);
        if (TryComputeObjectCullSphere(obj, model, center, radius) &&
            !SphereInsideFrustum(frustum, center, radius)) continue;
        // Only the maps the material really samples: the rest would be decoded for nothing.
        want(obj.albedoTexturePath);
        want(obj.normalMapPath);
        want(obj.opacityMapPath);
        if (obj.useOverlay) want(obj.overlayTexturePath);
        if (obj.material.emissionStrength > 0.0f) want(obj.emissiveMapPath);
        if (wantPbr) {
            want(obj.metallicRoughnessMapPath);
            want(obj.metallicMapPath);
            want(obj.roughnessMapPath);
            want(obj.occlusionMapPath);
            if (obj.material.heightScale > 0.0f) want(obj.heightMapPath);
        }
    }
    if (wanted.size() < 2) return;      // the caller is about to load the only one itself
    if (!texturePrefetcher) texturePrefetcher = std::make_unique<TexturePrefetcher>();
    texturePrefetcher->Queue(wanted);
    texturePrefetchFrame = std::max<uint64_t>(1, frameSerial);
}

unsigned int Renderer::getTextureArray(const std::string& path) {
    if (path.empty() || !moduRenderContextLive()) return 0;
    auto cached = textureArrayCache.find(path);
    if (cached != textureArrayCache.end()) {
        cached->second.lastUsedFrame = frameSerial;
        return cached->second.id;
    }
    const double nowSec = glfwGetTime();
    auto retryIt = textureArrayRetryAfter.find(path);
    if (retryIt != textureArrayRetryAfter.end()) {
        if (nowSec < retryIt->second &&
            (!instanceState || !instanceState->failedTextureChanged(path))) return 0;
        textureArrayRetryAfter.erase(retryIt);
    }

    UnityAssetImport::TextureArrayData data;
    std::string error;
    const std::string& loadPath = path;
    const bool loaded = UnityAssetImport::LoadTexture2DArray(loadPath, data, error);
    const size_t layerBytes = loaded && data.width > 0 && data.height > 0
        ? static_cast<size_t>(data.width) * static_cast<size_t>(data.height) * 4u : 0u;
    if (!loaded || layerBytes == 0 || data.depth <= 0 ||
        data.rgba.size() < layerBytes * static_cast<size_t>(data.depth)) {
        // Match getTexture: retry existing invalid data only after it changes.
        const bool missing = !Modularity::Platform::GetAssetSource().Exists(loadPath);
        if (!missing && instanceState) instanceState->rememberFailedTexture(path);
        textureArrayRetryAfter[path] = missing || !instanceState
            ? nowSec + 1.0 : std::numeric_limits<double>::infinity();
        textureLoadErrors[path] = error.empty() ? std::string("Texture2DArray could not be read") : error;
        std::cerr << "[Renderer] project shader texture array failed: " << path << " (" << textureLoadErrors[path] << ")\n";
        return 0;
    }
    textureLoadErrors.erase(path);

    // Upload on a unit that is not in use for 2D textures, then put the previous binding
    // and active unit back so the caller's tracked state stays correct.
    GLint previousActive = GL_TEXTURE0;
    glGetIntegerv(GL_ACTIVE_TEXTURE, &previousActive);
    glActiveTexture(GL_TEXTURE0 + kProjectArrayAlbedoUnit);
    GLint previousBinding = 0;
    glGetIntegerv(GL_TEXTURE_BINDING_2D_ARRAY, &previousBinding);
    GLuint id = 0;
    glGenTextures(1, &id);
    glBindTexture(GL_TEXTURE_2D_ARRAY, id);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_RGBA8, data.width, data.height, data.depth, 0,
                 GL_RGBA, GL_UNSIGNED_BYTE, data.rgba.data());
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_S, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_T, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glGenerateMipmap(GL_TEXTURE_2D_ARRAY);
    glBindTexture(GL_TEXTURE_2D_ARRAY, static_cast<GLuint>(previousBinding));
    glActiveTexture(static_cast<GLenum>(previousActive));
    ++textureCacheGeneration;

    CachedTextureArrayEntry entry;
    entry.id = id;
    // RGBA8 with a full mip chain.
    entry.approxBytes = layerBytes * static_cast<size_t>(data.depth) * 4u / 3u;
    entry.lastUsedFrame = frameSerial;
    textureArrayUsageBytes += entry.approxBytes;
    textureArrayCache[path] = entry;

    // Over budget: drop least-recently-used arrays, never one handed out this frame.
    while (textureArrayUsageBytes > kTextureArrayBudgetBytes && textureArrayCache.size() > 1) {
        auto victim = textureArrayCache.end();
        for (auto it = textureArrayCache.begin(); it != textureArrayCache.end(); ++it) {
            if (it->second.lastUsedFrame >= frameSerial) continue;
            if (victim == textureArrayCache.end() || it->second.lastUsedFrame < victim->second.lastUsedFrame) {
                victim = it;
            }
        }
        if (victim == textureArrayCache.end()) break;
        if (victim->second.id) glDeleteTextures(1, &victim->second.id);
        textureArrayUsageBytes = textureArrayUsageBytes > victim->second.approxBytes
            ? textureArrayUsageBytes - victim->second.approxBytes : 0;
        textureArrayCache.erase(victim);
        ++textureCacheGeneration;
    }
    return id;
}

void Renderer::releaseTextureArrays() {
    for (auto& entry : textureArrayCache) {
        if (entry.second.id) glDeleteTextures(1, &entry.second.id);
    }
    textureArrayCache.clear();
    textureArrayRetryAfter.clear();
    textureArrayUsageBytes = 0;
}

void Renderer::invalidateTexture(const std::string& path) {
    if (path.empty()) return;
    ++textureCacheGeneration;
    missingTextureRetryAfter.erase(path);
    textureArrayRetryAfter.erase(path);
    if (instanceState) instanceState->failedTextures.erase(path);
    {
        auto arrayIt = textureArrayCache.find(path);
        if (arrayIt != textureArrayCache.end()) {
            if (arrayIt->second.id) glDeleteTextures(1, &arrayIt->second.id);
            textureArrayUsageBytes = textureArrayUsageBytes > arrayIt->second.approxBytes
                ? textureArrayUsageBytes - arrayIt->second.approxBytes : 0;
            textureArrayCache.erase(arrayIt);
        }
    }
    auto eraseFromCache = [this, &path](auto& cache) {
        auto it = cache.find(path);
        if (it == cache.end()) return;
        textureCacheUsageBytes = (textureCacheUsageBytes > it->second.approxBytes)
            ? (textureCacheUsageBytes - it->second.approxBytes)
            : 0;
        cache.erase(it);
    };
    eraseFromCache(textureCacheBilinear);
    eraseFromCache(textureCachePoint);
    eraseFromCache(normalTextureCacheBilinear);
    eraseFromCache(normalTextureCachePoint);
}

std::string Renderer::normalizeTextureKey(const std::string& path) const {
    if (path.empty()) return path;
    std::error_code ec;
    fs::path p(path);
    if (p.is_relative() && !textureKeyRoot.empty()) {
        p = fs::path(textureKeyRoot) / p;
    }
    fs::path canon = fs::weakly_canonical(p, ec);
    if (ec) canon = p.lexically_normal();
    return canon.generic_string();
}

std::string Renderer::getTextureLoadError(const std::string& path) const {
    auto it = textureLoadErrors.find(path);
    return (it == textureLoadErrors.end()) ? std::string() : it->second;
}

void Renderer::setTextureFormatOverride(const std::string& path, TextureFormatPolicy policy) {
    if (path.empty()) return;
    const std::string key = normalizeTextureKey(path);
    if (policy == TextureFormatPolicy::Auto) {
        textureFormatOverrides.erase(key);
    } else {
        textureFormatOverrides[key] = policy;
    }
    auto evictMatching = [this, &key](auto& cache) {
        for (auto it = cache.begin(); it != cache.end();) {
            if (normalizeTextureKey(it->first) == key) {
                textureCacheUsageBytes = (textureCacheUsageBytes > it->second.approxBytes)
                    ? (textureCacheUsageBytes - it->second.approxBytes) : 0;
                it = cache.erase(it);
            } else {
                ++it;
            }
        }
    };
    evictMatching(textureCacheBilinear);
    evictMatching(textureCachePoint);
    evictMatching(normalTextureCacheBilinear);
    evictMatching(normalTextureCachePoint);
    ++textureCacheGeneration;
}

TextureFormatPolicy Renderer::getTextureFormatOverride(const std::string& path) const {
    auto it = textureFormatOverrides.find(normalizeTextureKey(path));
    return it == textureFormatOverrides.end() ? TextureFormatPolicy::Auto : it->second;
}

void Renderer::setMaxTextureDimension(int maxDimension) {
    if (Texture::GetMaxDimension() == maxDimension) return;
    Texture::SetMaxDimension(maxDimension);
    ++textureCacheGeneration;
    textureCacheBilinear.clear();
    textureCachePoint.clear();
    normalTextureCacheBilinear.clear();
    normalTextureCachePoint.clear();
    textureCacheUsageBytes = 0;
    missingTextureRetryAfter.clear();
    warnedTextureCacheThrashing = false;
    warnedTextureCacheOverCommitted = false;
}

int ComputeSingleTexelMipLevel(int width, int height) {
    int level = 0;
    while (((width >> level) > 1 || (height >> level) > 1) && level < 31) {
        ++level;
    }
    return level;
}

float ComputeAdaptedExposure(float measured, float& adapted, float dt,
                             const PostFXSettings& settings) {
    if (measured >= 0.0f) {
        measured = std::max(measured, 1e-4f);
        dt = std::clamp(dt, 0.0f, 0.25f);
        if (adapted <= 0.0f) {
            adapted = measured;
        } else {
            const float speed = (measured > adapted)
                                    ? std::max(settings.eyeAdaptationSpeedUp, 0.01f)
                                    : std::max(settings.eyeAdaptationSpeedDown, 0.01f);
            adapted += (measured - adapted) * (1.0f - std::exp(-dt * speed));
        }
    }

    if (adapted <= 0.0f) return 1.0f;

    const float exposure = std::max(settings.eyeAdaptationKeyValue, 0.001f) /
                           std::max(adapted, 1e-4f);
    const float ev = std::log2(std::max(exposure, 1e-6f));
    const float lo = std::min(settings.eyeAdaptationMinEv, settings.eyeAdaptationMaxEv);
    const float hi = std::max(settings.eyeAdaptationMinEv, settings.eyeAdaptationMaxEv);
    return std::exp2(std::clamp(ev, lo, hi));
}

void Renderer::setShadowQuality(int filterQuality, float lodDistance, bool contactHardening) {
    shadowFilterQuality = std::clamp(filterQuality, 0, 3);
    shadowLodDistance = std::max(0.0f, lodDistance);
    shadowContactHardening = contactHardening;
}

float Renderer::updateEyeAdaptation(unsigned int sourceTexture, int width, int height,
                                    const PostFXSettings& settings) {
#if MODULARITY_OPENGL_ES
    // This readback uses desktop glGetTexImage, which GLES does not provide.
    // Keep the configured manual exposure rather than reading an empty PBO.
    (void)sourceTexture; (void)width; (void)height; (void)settings;
    adaptedLuminance = -1.0f;
    luminancePboPrimed = false;
    return 1.0f;
#else
    if (!settings.eyeAdaptationEnabled || sourceTexture == 0 || width <= 0 || height <= 0) {
        adaptedLuminance = -1.0f;
        luminancePboPrimed = false;
        return 1.0f;
    }

    if (luminancePbo[0] == 0) {
        glGenBuffers(2, luminancePbo);
    }

    glBindTexture(GL_TEXTURE_2D, sourceTexture);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    glGenerateMipmap(GL_TEXTURE_2D);

    int texWidth = 0;
    int texHeight = 0;
    glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &texWidth);
    glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &texHeight);
    if (texWidth <= 0 || texHeight <= 0) {
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glBindTexture(GL_TEXTURE_2D, 0);
        return ComputeAdaptedExposure(-1.0f, adaptedLuminance, 0.0f, settings);
    }
    const int maxLevel = ComputeSingleTexelMipLevel(texWidth, texHeight);

    int levelWidth = 0;
    int levelHeight = 0;
    glGetTexLevelParameteriv(GL_TEXTURE_2D, maxLevel, GL_TEXTURE_WIDTH, &levelWidth);
    glGetTexLevelParameteriv(GL_TEXTURE_2D, maxLevel, GL_TEXTURE_HEIGHT, &levelHeight);
    if (levelWidth != 1 || levelHeight != 1) {
        static bool warnedNoMipChain = false;
        if (!warnedNoMipChain) {
            warnedNoMipChain = true;
            std::cerr << "[Renderer] Eye adaptation: scene texture " << texWidth << "x"
                      << texHeight << " has no 1x1 mip at level " << maxLevel
                      << " (got " << levelWidth << "x" << levelHeight
                      << "); skipping the luminance read.\n";
        }
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glBindTexture(GL_TEXTURE_2D, 0);
        return ComputeAdaptedExposure(-1.0f, adaptedLuminance, 0.0f, settings);
    }

    const int writeIndex = luminancePboWriteIndex;
    const int readIndex = 1 - writeIndex;
    luminancePboWriteIndex = readIndex;

    glBindBuffer(GL_PIXEL_PACK_BUFFER, luminancePbo[writeIndex]);
    glBufferData(GL_PIXEL_PACK_BUFFER, sizeof(float) * 4, nullptr, GL_STREAM_READ);
    glGetTexImage(GL_TEXTURE_2D, maxLevel, GL_RGBA, GL_FLOAT, nullptr);

    float measured = -1.0f;
    if (luminancePboPrimed) {
        glBindBuffer(GL_PIXEL_PACK_BUFFER, luminancePbo[readIndex]);
        if (const float* px = static_cast<const float*>(
                glMapBuffer(GL_PIXEL_PACK_BUFFER, GL_READ_ONLY))) {
            measured = 0.2126f * px[0] + 0.7152f * px[1] + 0.0722f * px[2];
            glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
        }
    } else {
        luminancePboPrimed = true;
    }
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glBindTexture(GL_TEXTURE_2D, 0);

    float dt = 0.0f;
    if (measured >= 0.0f) {
        const double now = glfwGetTime();
        dt = (lastAdaptationTime > 0.0) ? static_cast<float>(now - lastAdaptationTime)
                                        : 1.0f / 60.0f;
        lastAdaptationTime = now;
    }
    return ComputeAdaptedExposure(measured, adaptedLuminance, dt, settings);
#endif
}

void Renderer::setDefaultTextureFormatPolicy(TextureFormatPolicy policy) {
    if (defaultTextureFormatPolicy == policy) return;
    defaultTextureFormatPolicy = policy;
    textureCacheBilinear.clear();
    textureCachePoint.clear();
    normalTextureCacheBilinear.clear();
    normalTextureCachePoint.clear();
    textureCacheUsageBytes = 0;
    missingTextureRetryAfter.clear();
}

void Renderer::setColorPrecision(RendererColorPrecision precision) {
    if (colorPrecision == precision) return;
    colorPrecision = precision;
    if (framebuffer != 0 && viewportTexture != 0 && moduRenderContextLive()) {
        const bool sdr = (colorPrecision == RendererColorPrecision::SDR8);
        glBindTexture(GL_TEXTURE_2D, viewportTexture);
        glTexImage2D(GL_TEXTURE_2D, 0, sdr ? GL_RGBA8 : GL_RGBA16F, currentWidth, currentHeight,
                     0, GL_RGBA, sdr ? GL_UNSIGNED_BYTE : GL_FLOAT, NULL);
        glBindTexture(GL_TEXTURE_2D, 0);
    }
}

void Renderer::refreshTextureCacheBudget(bool force) {
#if !MODULARITY_OPENGL_ES
    if (!instanceState || (!instanceState->hasNvidiaMemoryInfo && !instanceState->hasAtiMemoryInfo)) return;
    const double now = glfwGetTime();
    if (!force && now < instanceState->nextTextureBudgetCheck) return;
    instanceState->nextTextureBudgetCheck = now + 5.0;

    // Query at frame boundaries, never per draw. Unsupported drivers and mobile
    // keep the original budget; a failed query retains the last valid budget.
    GLint availableKiB = -1;
    if (instanceState->hasNvidiaMemoryInfo) {
        constexpr GLenum kAvailableVideoMemoryNvx = 0x9049;
        glGetIntegerv(kAvailableVideoMemoryNvx, &availableKiB);
    }
    if (availableKiB < 0 && instanceState->hasAtiMemoryInfo) {
        constexpr GLenum kTextureFreeMemoryAti = 0x87FC;
        GLint memoryInfo[4] = {};
        glGetIntegerv(kTextureFreeMemoryAti, memoryInfo);
        availableKiB = memoryInfo[0];
    }
    if (availableKiB < 0) return;

    constexpr uint64_t kDefaultBudget = 384ull * 1024ull * 1024ull;
    // Include this cache's own allocations so loading textures doesn't lower
    // the measured pool and cause a repeating grow/shrink/evict cycle.
    const uint64_t managedPool = static_cast<uint64_t>(availableKiB) * 1024 + textureCacheUsageBytes;
    const size_t budget = static_cast<size_t>(std::clamp<uint64_t>(
        managedPool / 8, kDefaultBudget, std::numeric_limits<size_t>::max()));
    const size_t difference = budget > textureCacheBudgetBytes
        ? budget - textureCacheBudgetBytes : textureCacheBudgetBytes - budget;
    const size_t threshold = std::max<size_t>(64ull * 1024ull * 1024ull, textureCacheBudgetBytes / 8);
    if (force || difference >= threshold) {
        textureCacheBudgetBytes = budget;
        purgeTextureCacheIfNeeded();
    }
#else
    (void)force;
#endif
}

void Renderer::purgeTextureCacheIfNeeded() {
    if (textureCacheUsageBytes <= textureCacheBudgetBytes) {
        return;
    }

    struct EvictionCandidate {
        std::unordered_map<std::string, CachedTextureEntry>* cache = nullptr;
        double lastUsedTime = 0.0;
        size_t approxBytes = 0;
        std::string path;
    };

    std::vector<EvictionCandidate> candidates;
    candidates.reserve(getTextureCacheCount());

    const uint64_t currentFrame = frameSerial;
    // At a frame boundary the next view hasn't marked its textures yet.
    // Protect the previous frame's working set as well as the current one.
    auto collect = [&candidates, currentFrame](auto& cache) {
        for (const auto& [path, entry] : cache) {
            if (entry.lastUsedFrame == currentFrame ||
                (currentFrame > 0 && entry.lastUsedFrame == currentFrame - 1)) continue;
            candidates.push_back({&cache, entry.lastUsedTime, entry.approxBytes, path});
        }
    };
    collect(textureCacheBilinear);
    collect(textureCachePoint);
    collect(normalTextureCacheBilinear);
    collect(normalTextureCachePoint);

    std::sort(candidates.begin(), candidates.end(),
              [](const EvictionCandidate& a, const EvictionCandidate& b) {
                  if (a.lastUsedTime != b.lastUsedTime) return a.lastUsedTime < b.lastUsedTime;
                  return a.path < b.path;
              });

    const double nowSec = glfwGetTime();

    for (int pass = 0; pass < 2; ++pass) {
        const bool honorRecency = (pass == 0);
        for (const auto& candidate : candidates) {
            if (textureCacheUsageBytes <= textureCacheBudgetBytes) {
                break;
            }

            if (honorRecency && (nowSec - candidate.lastUsedTime) < 2.0) {
                continue;
            }

            auto& cache = *candidate.cache;
            auto it = cache.find(candidate.path);
            if (it == cache.end()) continue;

            textureCacheUsageBytes = (textureCacheUsageBytes > it->second.approxBytes)
                ? (textureCacheUsageBytes - it->second.approxBytes)
                : 0;
            cache.erase(it);
            ++textureCacheGeneration;

            if (!honorRecency && !warnedTextureCacheThrashing) {
                warnedTextureCacheThrashing = true;
                std::cerr << "[Renderer] Texture cache is over budget. Evicting textures that "
                             "were on screen recently, which costs a reload each. Lower the "
                             "texture size cap in Graphics settings (currently "
                          << Texture::GetMaxDimension() << ") to fix the stutter this causes.\n";
            }
        }
        if (textureCacheUsageBytes <= textureCacheBudgetBytes) break;
    }

    if (textureCacheUsageBytes > textureCacheBudgetBytes && !warnedTextureCacheOverCommitted) {
        warnedTextureCacheOverCommitted = true;
        std::cerr << "[Renderer] Texture working set is "
                  << (textureCacheUsageBytes / (1024 * 1024)) << " MB against a "
                  << (textureCacheBudgetBytes / (1024 * 1024))
                  << " MB budget and every texture was used this or the previous frame, so none can be "
                     "evicted. Lower Graphics > Max Texture Size (currently "
                  << Texture::GetMaxDimension() << ").\n";
    }
}

void Renderer::purgePreviewTargetsIfNeeded(int keepSlot) {
    constexpr size_t kMaxExtraPreviewTargets = 192;
    if (extraPreviewTargets.size() <= kMaxExtraPreviewTargets) {
        return;
    }

    struct PreviewTargetCandidate {
        int slot = 0;
        uint64_t lastUsed = 0;
    };

    std::vector<PreviewTargetCandidate> candidates;
    candidates.reserve(extraPreviewTargets.size());
    for (const auto& [slot, target] : extraPreviewTargets) {
        (void)target;
        if (slot == keepSlot) continue;
        auto usedIt = extraPreviewTargetLastUsed.find(slot);
        candidates.push_back({slot, usedIt != extraPreviewTargetLastUsed.end() ? usedIt->second : 0});
    }

    std::sort(candidates.begin(), candidates.end(),
              [](const PreviewTargetCandidate& a, const PreviewTargetCandidate& b) {
                  if (a.lastUsed != b.lastUsed) return a.lastUsed < b.lastUsed;
                  return a.slot < b.slot;
              });

    for (const PreviewTargetCandidate& candidate : candidates) {
        if (extraPreviewTargets.size() <= kMaxExtraPreviewTargets) {
            break;
        }
        auto targetIt = extraPreviewTargets.find(candidate.slot);
        if (targetIt == extraPreviewTargets.end()) continue;
        releaseRenderTarget(targetIt->second);
        extraPreviewTargets.erase(targetIt);
        extraPreviewTargetLastUsed.erase(candidate.slot);
        previewMotionHistory.erase(candidate.slot);
    }
}

void Renderer::rebuildStaticMergeBatches(const RenderableList& sceneObjects) {
    if (lastStaticMergeCheckFrameSerial == frameSerial) {
        return;
    }
    lastStaticMergeCheckFrameSerial = frameSerial;

    // The optimized path caches which objects were merged; any change here invalidates it.
    const auto noteMergedSetChanged = [this]() {
        if (optState) ++optState->staticMergeGeneration;
    };

    constexpr size_t kMinSceneObjectsForStaticMerge = 8;
    if (sceneObjects.size() < kMinSceneObjectsForStaticMerge) {
        staticMergeSceneSignature = 0;
        staticMergeBatches.clear();
        staticMergeSourceIds.clear();
        noteMergedSetChanged();
        return;
    }

    auto isStaticMergeBatchable = [&](const SceneObject& obj) {
        if (!IsStaticMergeCandidate(obj)) return false;
        if (obj.material.alpha < 0.999f) return false;
        if (obj.renderType == RenderType::Sprite && !HasDefaultSpriteUvRect(obj)) {
            return false;
        }
        if (!obj.albedoTexturePath.empty()) {
            if (Texture* tex = getTexture(obj.albedoTexturePath, obj.material.textureFilter)) {
                if (tex->UsesAlphaBlending()) {
                    return false;
                }
            }
        }
        if (obj.useOverlay && !obj.overlayTexturePath.empty()) {
            if (Texture* tex = getTexture(obj.overlayTexturePath, obj.material.textureFilter)) {
                if (tex->UsesAlphaBlending()) {
                    return false;
                }
            }
        }
        return true;
    };

    uint64_t signature = 1469598103934665603ull;
    size_t candidateCount = 0;
    for (const auto& obj : sceneObjects) {
        if (!isStaticMergeBatchable(obj)) continue;
        ++candidateCount;
        signature = HashCombine64(signature, static_cast<uint64_t>(obj.id));
        signature = HashCombine64(signature, static_cast<uint64_t>(obj.meshId + 1));
        signature = HashCombine64(signature, HashFloat64(obj.position.x));
        signature = HashCombine64(signature, HashFloat64(obj.position.y));
        signature = HashCombine64(signature, HashFloat64(obj.position.z));
        signature = HashCombine64(signature, HashFloat64(obj.rotation.x));
        signature = HashCombine64(signature, HashFloat64(obj.rotation.y));
        signature = HashCombine64(signature, HashFloat64(obj.rotation.z));
        signature = HashCombine64(signature, HashFloat64(obj.scale.x));
        signature = HashCombine64(signature, HashFloat64(obj.scale.y));
        signature = HashCombine64(signature, HashFloat64(obj.scale.z));
        signature = HashStaticMergeMaterialKey(obj, signature);
        signature = HashCombine64(signature, bakeBatchKey(obj));
    }
    signature = HashCombine64(signature, static_cast<uint64_t>(candidateCount));

    if (candidateCount < 2) {
        staticMergeSceneSignature = 0;
        staticMergeBatches.clear();
        staticMergeSourceIds.clear();
        noteMergedSetChanged();
        return;
    }

    if (signature == staticMergeSceneSignature) {
        return;
    }

    staticMergeSceneSignature = signature;
    staticMergeBatches.clear();
    staticMergeSourceIds.clear();
    noteMergedSetChanged();

    struct BatchAccumulator {
        Renderer::StaticMergeBatch batch;
        std::vector<float> vertices;
        glm::vec3 boundsMin = glm::vec3(FLT_MAX);
        glm::vec3 boundsMax = glm::vec3(-FLT_MAX);
    };

    std::unordered_map<std::string, BatchAccumulator> accumulators;
    accumulators.reserve(candidateCount);

    for (const auto& obj : sceneObjects) {
        if (!isStaticMergeBatchable(obj)) continue;

        const std::vector<float>* sourceVertices = nullptr;
        if (!TryGetObjectTriangleVertexStream(obj, sourceVertices) || !sourceVertices || sourceVertices->empty()) {
            continue;
        }

        std::string batchKey;
        batchKey.reserve(512);
        AppendStaticMergeMaterialKey(obj, batchKey);
        const int bakeArea = bakeAreaFor(obj);
        if (bakeArea >= 0) batchKey += "|area" + std::to_string(bakeArea);
        const bool bakeDetail = usesBakedDetail(obj);
        if (bakeDetail) batchKey += "|detail";

        BatchAccumulator& acc = accumulators[batchKey];
        acc.batch.bakeArea = bakeArea;
        acc.batch.bakeDetail = bakeDetail;
        if (acc.batch.albedoTexturePath.empty() && acc.batch.normalMapPath.empty() &&
            acc.batch.overlayTexturePath.empty() && acc.batch.materialPath.empty() &&
            acc.batch.vertPath.empty() && acc.batch.fragPath.empty() && acc.vertices.empty()) {
            acc.batch.vertPath = obj.vertexShaderPath;
            acc.batch.fragPath = obj.fragmentShaderPath;
            acc.batch.material = obj.material;
            acc.batch.materialPath = obj.materialPath;
            acc.batch.albedoTexturePath = obj.albedoTexturePath;
            acc.batch.overlayTexturePath = obj.overlayTexturePath;
            acc.batch.normalMapPath = obj.normalMapPath;
            acc.batch.metallicRoughnessMapPath = obj.metallicRoughnessMapPath;
            acc.batch.metallicMapPath = obj.metallicMapPath;
            acc.batch.roughnessMapPath = obj.roughnessMapPath;
            acc.batch.opacityMapPath = obj.opacityMapPath;
            acc.batch.emissiveMapPath = obj.emissiveMapPath;
            acc.batch.occlusionMapPath = obj.occlusionMapPath;
            acc.batch.heightMapPath = obj.heightMapPath;
            acc.batch.useOverlay = obj.useOverlay;
            acc.batch.unlit = (obj.renderType == RenderType::Sprite);
            acc.batch.doubleSided = (obj.renderType == RenderType::Sprite);
        }

        AppendTransformedTriangleVertices(*sourceVertices, BuildSceneObjectModelMatrix(obj),
                                         acc.vertices, acc.boundsMin, acc.boundsMax);
        staticMergeSourceIds.insert(obj.id);
    }

    for (auto& [key, acc] : accumulators) {
        (void)key;
        if (acc.vertices.empty()) continue;
        StaticMergeBatch batch = std::move(acc.batch);
        batch.mesh = std::make_unique<Mesh>(acc.vertices.data(), acc.vertices.size() * sizeof(float));
        batch.boundsCenter = (acc.boundsMin + acc.boundsMax) * 0.5f;
        batch.boundsRadius = glm::length(glm::max(acc.boundsMax - batch.boundsCenter, glm::vec3(0.001f)));
        staticMergeBatches.push_back(std::move(batch));
    }
}

void Renderer::initialize() {
    instanceState=std::make_unique<InstanceState>();
#if MODULARITY_RUNTIME_ONLY
    autoReloadShaders = false;
#endif
    auto requireFile = [](const std::string& path, const char* label) {
        if (!Modularity::Platform::GetAssetSource().Exists(path)) {
            throw std::runtime_error(std::string(label) + " not found: " + path);
        }
    };
    requireFile(defaultVertPath, "Default vertex shader");
    requireFile(defaultFragPath, "Default fragment shader");

    GLint maxTextureSize = 4096;
    glGetIntegerv(GL_MAX_TEXTURE_SIZE, &maxTextureSize);
    uiAtlasMaxSize = std::clamp(static_cast<int>(maxTextureSize), 1024, 4096);

#if !MODULARITY_OPENGL_ES
    GLint extensionCount = 0;
    glGetIntegerv(GL_NUM_EXTENSIONS, &extensionCount);
    for (GLint i = 0; i < extensionCount; ++i) {
        const char* name = reinterpret_cast<const char*>(glGetStringi(GL_EXTENSIONS, i));
        if (!name) continue;
        instanceState->hasNvidiaMemoryInfo |= std::strcmp(name, "GL_NVX_gpu_memory_info") == 0;
        instanceState->hasAtiMemoryInfo |= std::strcmp(name, "GL_ATI_meminfo") == 0;
    }
#endif
    refreshTextureCacheBudget(true);

    shader = new Shader(defaultVertPath.c_str(), defaultFragPath.c_str());
    defaultShader = shader;
    if (shader->ID == 0) {
        std::cerr << "Shader compilation failed: " << defaultVertPath
                  << " + " << defaultFragPath << "\n";
        delete shader;
        shader = nullptr;
        defaultShader = nullptr;
        throw std::runtime_error("Default shader compilation failed: " +
                                 defaultVertPath + " + " + defaultFragPath);
    }
    postShader = new Shader(postVertPath.c_str(), postFragPath.c_str());
    if (!postShader || postShader->ID == 0) {
        std::cerr << "PostFX shader compilation failed!\n";
        delete postShader;
        postShader = nullptr;
    } else {
        postShader->use();
        postShader->setInt("sceneTex", 0);
        postShader->setInt("bloomTex", 1);
        postShader->setInt("sceneDepth", 2);
        postShader->setInt("aoTex", 3);
    }
    aoShader = new Shader(postVertPath.c_str(), "Resources/Shaders/postfx_ao_frag.glsl");
    aoBlurShader = new Shader(postVertPath.c_str(), "Resources/Shaders/postfx_ao_blur_frag.glsl");
    if (aoShader->ID == 0 || aoBlurShader->ID == 0) {
        std::cerr << "Ambient occlusion shader compilation failed!\n";
        delete aoShader; aoShader = nullptr;
        delete aoBlurShader; aoBlurShader = nullptr;
    }
    compositeShader = new Shader(postVertPath.c_str(), postCompositeFragPath.c_str());
    if (!compositeShader || compositeShader->ID == 0) {
        std::cerr << "PostFX composite shader compilation failed!\n";
        delete compositeShader;
        compositeShader = nullptr;
    } else {
        compositeShader->use();
        compositeShader->setInt("sourceTex", 0);
    }
    bloomDownShader = new Shader(postVertPath.c_str(), postBloomDownFragPath.c_str());
    if (!bloomDownShader || bloomDownShader->ID == 0) {
        std::cerr << "Bloom downsample shader compilation failed!\n";
        delete bloomDownShader;
        bloomDownShader = nullptr;
    } else {
        bloomDownShader->use();
        bloomDownShader->setInt("sourceTex", 0);
    }

    bloomUpShader = new Shader(postVertPath.c_str(), postBloomUpFragPath.c_str());
    if (!bloomUpShader || bloomUpShader->ID == 0) {
        std::cerr << "Bloom upsample shader compilation failed!\n";
        delete bloomUpShader;
        bloomUpShader = nullptr;
    } else {
        bloomUpShader->use();
        bloomUpShader->setInt("lowTex", 0);
        bloomUpShader->setInt("highTex", 1);
    }
    shadowDepthShader = new Shader(shadowDepthVertPath.c_str(), shadowDepthFragPath.c_str());
    if (!shadowDepthShader || shadowDepthShader->ID == 0) {
        std::cerr << "Shadow depth shader compilation failed; shadows will be disabled.\n";
        delete shadowDepthShader;
        shadowDepthShader = nullptr;
    }
    directionalShadowDepthShader = new Shader(directionalShadowDepthVertPath.c_str(), directionalShadowDepthFragPath.c_str());
    if (!directionalShadowDepthShader || directionalShadowDepthShader->ID == 0) {
        std::cerr << "Directional shadow depth shader compilation failed; directional shadows will be disabled.\n";
        delete directionalShadowDepthShader;
        directionalShadowDepthShader = nullptr;
    }
    ShaderEntry entry;
    entry.shader.reset(defaultShader);
    entry.vertPath = defaultVertPath;
    entry.fragPath = defaultFragPath;
    entry.nextReloadCheckTime = glfwGetTime() + 0.5;
    if (fs::exists(defaultVertPath)) entry.vertTime = fs::last_write_time(defaultVertPath);
    if (fs::exists(defaultFragPath)) entry.fragTime = fs::last_write_time(defaultFragPath);
    shaderCache[defaultVertPath + "|" + defaultFragPath] = std::move(entry);

    texture1 = new Texture("Resources/Textures/container.jpg");
    texture2 = new Texture("Resources/Textures/awesomeface.png");
    if (debugWhiteTexture == 0) {
        unsigned char white[4] = { 255, 255, 255, 255 };
        glGenTextures(1, &debugWhiteTexture);
        glBindTexture(GL_TEXTURE_2D, debugWhiteTexture);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, white);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glBindTexture(GL_TEXTURE_2D, 0);
    }
    if (missingMaterialFallbackTexture == 0) {
        constexpr int kFallbackSize = 64;
        std::vector<unsigned char> pixels(kFallbackSize * kFallbackSize * 4, 255);
        const glm::vec3 centerColor(40.0f, 24.0f, 58.0f);
        const glm::vec3 edgeColor(70.0f, 46.0f, 102.0f);
        const float invHalfDiag = 1.0f / std::sqrt(0.5f * 0.5f + 0.5f * 0.5f);
        for (int y = 0; y < kFallbackSize; ++y) {
            for (int x = 0; x < kFallbackSize; ++x) {
                float fx = (static_cast<float>(x) + 0.5f) / static_cast<float>(kFallbackSize) - 0.5f;
                float fy = (static_cast<float>(y) + 0.5f) / static_cast<float>(kFallbackSize) - 0.5f;
                float dist = std::sqrt(fx * fx + fy * fy) * invHalfDiag;
                dist = std::clamp(dist, 0.0f, 1.0f);
                float t = dist * dist * (3.0f - 2.0f * dist);
                glm::vec3 rgb = centerColor * (1.0f - t) + edgeColor * t;
                size_t idx = static_cast<size_t>(y * kFallbackSize + x) * 4;
                pixels[idx + 0] = static_cast<unsigned char>(std::clamp(rgb.r, 0.0f, 255.0f));
                pixels[idx + 1] = static_cast<unsigned char>(std::clamp(rgb.g, 0.0f, 255.0f));
                pixels[idx + 2] = static_cast<unsigned char>(std::clamp(rgb.b, 0.0f, 255.0f));
                pixels[idx + 3] = 255;
            }
        }

        glGenTextures(1, &missingMaterialFallbackTexture);
        glBindTexture(GL_TEXTURE_2D, missingMaterialFallbackTexture);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, kFallbackSize, kFallbackSize, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glBindTexture(GL_TEXTURE_2D, 0);
    }

    cubeMesh = new Mesh(vertices, sizeof(vertices));

    auto sphereVerts = generateSphere();
    sphereMesh = new Mesh(sphereVerts.data(), sphereVerts.size() * sizeof(float));

    auto capsuleVerts = generateCapsule();
    capsuleMesh = new Mesh(capsuleVerts.data(), capsuleVerts.size() * sizeof(float));
    planeMesh = new Mesh(mirrorPlaneVertices, sizeof(mirrorPlaneVertices));
    auto torusVerts = generateTorus();
    torusMesh = new Mesh(torusVerts.data(), torusVerts.size() * sizeof(float));

    skybox = new Skybox();

    setupFBO();
    ensureRenderTarget(postTarget, currentWidth, currentHeight, true, true, false);
    ensureRenderTarget(selectionMaskTarget, currentWidth, currentHeight);
    ensureQuad();
    clearHistory();
    glEnable(GL_DEPTH_TEST);
}

Shader* Renderer::getShader(const std::string& vert, const std::string& frag) {
    return getShader(vert, std::string(), frag);
}

// "path?DEF1,DEF2" selects a define set for the same file (see Shader.cpp). The cache
// keys on the full string; file existence and mtime checks use the file's own path.
static std::string StripShaderPathDefines(const std::string& path) {
    const size_t q = path.find('?');
    return q == std::string::npos ? path : path.substr(0, q);
}

Shader* Renderer::getShader(const std::string& vert, const std::string& geom,
                            const std::string& frag) {
    std::string vPath = vert.empty() ? defaultVertPath : vert;
    std::string fPath = frag.empty() ? defaultFragPath : frag;
    const std::string& gPath = geom;
    if (stereoState && stereoState->geometryActive && gPath.empty()) {
        const auto multiviewPath = [](std::string& path) {
            path += path.find('?') == std::string::npos ? "?MODU_MULTIVIEW" : ",MODU_MULTIVIEW";
        };
        multiviewPath(vPath);
        multiviewPath(fPath);
    }
    std::string key = vPath + "|" + gPath + "|" + fPath;

    auto makeShader = [&]() {
        ProfilerScope compileScope("Shader::CompileAndLink", ProfilerSampleCategory::Asset);
        return gPath.empty()
            ? std::make_unique<Shader>(vPath.c_str(), fPath.c_str())
            : std::make_unique<Shader>(vPath.c_str(), gPath.c_str(), fPath.c_str());
    };

    const std::string vFile = StripShaderPathDefines(vPath);
    const std::string fFile = StripShaderPathDefines(fPath);
    const std::string gFile = StripShaderPathDefines(gPath);

    auto stampTimes = [&](ShaderEntry& e) {
        const auto stamp = [&](const std::string& file, fs::file_time_type& time) {
            if (file.empty()) return;
            std::error_code error;
            const auto latest = fs::last_write_time(file, error);
            if (!error) time = latest;
            if (instanceState) instanceState->shaderFiles.seed(file, time);
        };
        stamp(vFile, e.vertTime);
        stamp(fFile, e.fragTime);
        stamp(gFile, e.geomTime);
    };

    auto reloadEntry = [&](ShaderEntry& e) -> Shader* {
        std::unique_ptr<Shader> newShader = makeShader();
        if (!newShader || newShader->ID == 0) {
            std::cerr << "Shader reload failed for " << key << ", falling back to default\n";
            return defaultShader;
        }
        e.shader = std::move(newShader);
        e.vertPath = vPath;
        e.fragPath = fPath;
        e.geomPath = gPath;
        stampTimes(e);
        return e.shader.get();
    };

    auto it = shaderCache.find(key);
    if (it != shaderCache.end()) {
        ShaderEntry& entry = it->second;
        if (autoReloadShaders) {
            const double nowSec = glfwGetTime();
            if (nowSec >= entry.nextReloadCheckTime) {
                entry.nextReloadCheckTime = nowSec + 0.5;
                bool changed = false;
                if (instanceState) {
                    auto t = instanceState->shaderFiles.poll(vFile, entry.vertTime);
                    if (t != entry.vertTime) { changed = true; entry.vertTime = t; }
                    t = instanceState->shaderFiles.poll(fFile, entry.fragTime);
                    if (t != entry.fragTime) { changed = true; entry.fragTime = t; }
                    if (!gFile.empty()) {
                        t = instanceState->shaderFiles.poll(gFile, entry.geomTime);
                        if (t != entry.geomTime) { changed = true; entry.geomTime = t; }
                    }
                }
                if (changed) {
                    return reloadEntry(entry);
                }
            }
        }
        return entry.shader ? entry.shader.get() : defaultShader;
    }

    ShaderEntry entry;
    entry.vertPath = vPath;
    entry.fragPath = fPath;
    entry.geomPath = gPath;
    entry.nextReloadCheckTime = glfwGetTime() + 0.5;
    stampTimes(entry);
    entry.shader = makeShader();
    if (!entry.shader || entry.shader->ID == 0) {
        std::cerr << "Shader compile failed for " << key << ", using default\n";
        shaderCache[key] = std::move(entry);
        return defaultShader;
    }
    Shader* ptr = entry.shader.get();
    shaderCache[key] = std::move(entry);
    return ptr;
}

bool Renderer::forceReloadShader(const std::string& vert, const std::string& frag) {
    std::string vPath = vert.empty() ? defaultVertPath : vert;
    std::string fPath = frag.empty() ? defaultFragPath : frag;
    // getShader keys on "vert|geometry|frag" with an empty geometry segment; the
    // two-segment key is only the one initialize() filed the default program under.
    const std::string drawKey = vPath + "||" + fPath;
    const std::string key = vPath + "|" + fPath;
    const bool isDefaultPair = vPath == defaultVertPath && fPath == defaultFragPath;
    const std::string vFile = StripShaderPathDefines(vPath);
    const std::string fFile = StripShaderPathDefines(fPath);
    ShaderEntry entry;
    entry.vertPath = vPath;
    entry.fragPath = fPath;
    entry.nextReloadCheckTime = glfwGetTime() + 0.5;
    if (fs::exists(vFile)) entry.vertTime = fs::last_write_time(vFile);
    if (fs::exists(fFile)) entry.fragTime = fs::last_write_time(fFile);
    if (instanceState) {
        instanceState->shaderFiles.seed(vFile, entry.vertTime);
        instanceState->shaderFiles.seed(fFile, entry.fragTime);
    }
    entry.shader = std::make_unique<Shader>(vPath.c_str(), fPath.c_str());
    if (!entry.shader || entry.shader->ID == 0) {
        std::cerr << "Shader force reload failed for " << key << "\n";
        return false;
    }
    // Evict only once the replacement built, so a broken edit keeps the old program.
    shaderCache.erase(drawKey);
    if (isDefaultPair) {
        defaultShader = entry.shader.get();
        shaderCache.erase(key);
        shaderCache[key] = std::move(entry);
    } else {
        shaderCache[drawKey] = std::move(entry);
    }
    return true;
}

namespace {

void allocateDepthStencilTexture(int width, int height) {
    glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH24_STENCIL8, width, height, 0,
                 GL_DEPTH_STENCIL, GL_UNSIGNED_INT_24_8, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
}

} // namespace

void Renderer::setupFBO() {
    glGenFramebuffers(1, &framebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);

    glGenTextures(1, &viewportTexture);
    glBindTexture(GL_TEXTURE_2D, viewportTexture);
    {
        const bool sdr = (colorPrecision == RendererColorPrecision::SDR8);
        glTexImage2D(GL_TEXTURE_2D, 0, sdr ? GL_RGBA8 : GL_RGBA16F, currentWidth, currentHeight,
                     0, GL_RGBA, sdr ? GL_UNSIGNED_BYTE : GL_FLOAT, NULL);
    }
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, viewportTexture, 0);

    glGenTextures(1, &sceneDepthTexture);
    glBindTexture(GL_TEXTURE_2D, sceneDepthTexture);
    allocateDepthStencilTexture(currentWidth, currentHeight);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D,
                           sceneDepthTexture, 0);

    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        std::cerr << "Framebuffer setup failed!\n";
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    displayTexture = viewportTexture;
}

void Renderer::ensureRenderTarget(RenderTarget& target, int w, int h) {
    ensureRenderTarget(target, w, h, false, false);
}

void Renderer::ensureRenderTarget(RenderTarget& target, int w, int h, bool alpha) {
    ensureRenderTarget(target, w, h, alpha, false);
}

void Renderer::ensureRenderTarget(RenderTarget& target, int w, int h, bool alpha, bool hdr) {
    ensureRenderTarget(target, w, h, alpha, hdr, true);
}

void Renderer::ensureRenderTarget(RenderTarget& target, int w, int h, bool alpha, bool hdr, bool depth) {
    RenderTargetOptions options;
    options.alpha = alpha;
    options.hdr = hdr;
    options.depth = depth;
    ensureRenderTarget(target, w, h, options);
}

void Renderer::ensureRenderTarget(RenderTarget& target, int w, int h, const RenderTargetOptions& options) {
    bool alpha = options.alpha;
    bool hdr = options.hdr;
    const bool depth = options.depth;
    const bool depthSampleable = options.depthSampleable && depth;
    if (w <= 0 || h <= 0) return;

    if (colorPrecision == RendererColorPrecision::SDR8) hdr = false;

    if (target.fbo == 0) {
        glGenFramebuffers(1, &target.fbo);
        glGenTextures(1, &target.texture);
    }
    if (depth && !depthSampleable && target.rbo == 0) {
        glGenRenderbuffers(1, &target.rbo);
    }
    if (depthSampleable && target.depthTexture == 0) {
        glGenTextures(1, &target.depthTexture);
    }

    if (target.width == w && target.height == h && target.hasAlpha == alpha && target.hdr == hdr &&
        target.hasDepth == depth && target.depthSampleable == depthSampleable &&
        target.rg16f == options.rg16f) return;

    target.width = w;
    target.height = h;
    target.hasAlpha = alpha;
    target.hdr = hdr;
    target.hasDepth = depth;
    target.depthSampleable = depthSampleable;
    target.rg16f = options.rg16f;

    // (Re)allocation binds textures on whatever unit is active. Callers often allocate
    // after binding their inputs (a pass resized mid-frame), so put the binding back
    // instead of silently swapping one of their inputs for this target's texture.
    GLint previousTexture2D = 0;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &previousTexture2D);
    struct RestoreTexture2D {
        GLint texture;
        ~RestoreTexture2D() {
            // The allocation may have deleted the previously bound texture.
            const GLuint name = static_cast<GLuint>(texture);
            glBindTexture(GL_TEXTURE_2D, (name == 0 || glIsTexture(name)) ? name : 0u);
        }
    } restoreTexture2D{previousTexture2D};

    glBindFramebuffer(GL_FRAMEBUFFER, target.fbo);

    glBindTexture(GL_TEXTURE_2D, target.texture);
    GLenum internalFormat = GL_RGB8;
    GLenum dataFormat = GL_RGB;
    GLenum dataType = GL_UNSIGNED_BYTE;
    if (hdr) {
        internalFormat = alpha ? GL_RGBA16F : GL_RGBA16F;
        dataFormat = alpha ? GL_RGBA : GL_RGBA;
        dataType = GL_FLOAT;
    } else if (alpha) {
        internalFormat = GL_RGBA8;
        dataFormat = GL_RGBA;
    }
    if (options.rg16f) {
        internalFormat = GL_RG16F;
        dataFormat = GL_RG;
        dataType = GL_FLOAT;
    }
    glTexImage2D(GL_TEXTURE_2D, 0, internalFormat, target.width, target.height, 0, dataFormat, dataType, NULL);
    bool isSelectionMask = (&target == &selectionMaskTarget);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, isSelectionMask ? GL_NEAREST : GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, isSelectionMask ? GL_NEAREST : GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    target.textureFilter = isSelectionMask ? MaterialProperties::TextureFilter::Point
                                           : MaterialProperties::TextureFilter::Bilinear;
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, target.texture, 0);

    if (depth && depthSampleable) {
        glBindTexture(GL_TEXTURE_2D, target.depthTexture);
        allocateDepthStencilTexture(target.width, target.height);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, 0);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D,
                               target.depthTexture, 0);
        if (target.rbo != 0) {
            glDeleteRenderbuffers(1, &target.rbo);
            target.rbo = 0;
        }
    } else if (depth) {
        glBindRenderbuffer(GL_RENDERBUFFER, target.rbo);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, target.width, target.height);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, 0, 0);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, target.rbo);
        if (target.depthTexture != 0) {
            glDeleteTextures(1, &target.depthTexture);
            target.depthTexture = 0;
        }
    } else {
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, 0, 0);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, 0);
        if (target.rbo != 0) {
            glDeleteRenderbuffers(1, &target.rbo);
            target.rbo = 0;
        }
        if (target.depthTexture != 0) {
            glDeleteTextures(1, &target.depthTexture);
            target.depthTexture = 0;
        }
    }

    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        std::cerr << "Preview framebuffer setup failed!\n";
    }

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

void Renderer::releaseRenderTarget(RenderTarget& target) {
    if (target.texture) {
        glDeleteTextures(1, &target.texture);
    }
    if (target.rbo) {
        glDeleteRenderbuffers(1, &target.rbo);
    }
    if (target.depthTexture) {
        glDeleteTextures(1, &target.depthTexture);
    }
    if (target.fbo) {
        glDeleteFramebuffers(1, &target.fbo);
    }
    target = {};
}

bool Renderer::giSupported() const {
    return giUnsupportedReason().empty();
}

std::string Renderer::giUnsupportedReason() const {
#if MODULARITY_OPENGL_ES
    return "the OpenGL ES backend has no geometry stage and no image load/store";
#else
    const auto& info = Modularity::HardwareProfile::Static();
    if (info.glMajor <= 0) {
        return "no OpenGL context yet";
    }
    if (!Modularity::HardwareProfile::HasGL(4, 3)) {
        return "needs an OpenGL 4.3 context; this driver granted " +
               std::to_string(info.glMajor) + "." + std::to_string(info.glMinor);
    }
    if (info.maxTextureImageUnits < 17) {
        return "needs 17 fragment texture units; this driver reports " +
               std::to_string(info.maxTextureImageUnits);
    }
    return std::string();
#endif
}

void Renderer::ensureSurfaceTarget(int w, int h, unsigned int depthTexture) {
    if (w <= 0 || h <= 0 || depthTexture == 0) return;

    if (surfaceTarget.fbo == 0) {
        glGenFramebuffers(1, &surfaceTarget.fbo);
        glGenTextures(1, &surfaceTarget.texture);
    }
    const bool sizeChanged = (surfaceTarget.width != w || surfaceTarget.height != h);
    const bool depthChanged = (surfaceTarget.attachedDepth != depthTexture);
    if (!sizeChanged && !depthChanged) return;

    GLint previousTexture2D = 0;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &previousTexture2D);
    struct RestoreTexture2D {
        GLint texture;
        ~RestoreTexture2D() {
            // The allocation may have deleted the previously bound texture.
            const GLuint name = static_cast<GLuint>(texture);
            glBindTexture(GL_TEXTURE_2D, (name == 0 || glIsTexture(name)) ? name : 0u);
        }
    } restoreTexture2D{previousTexture2D};

    glBindFramebuffer(GL_FRAMEBUFFER, surfaceTarget.fbo);

    if (sizeChanged) {
        surfaceTarget.width = w;
        surfaceTarget.height = h;
        glBindTexture(GL_TEXTURE_2D, surfaceTarget.texture);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16F, w, h, 0, GL_RGBA, GL_FLOAT, NULL);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                               surfaceTarget.texture, 0);
    }

    surfaceTarget.attachedDepth = depthTexture;
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D,
                           depthTexture, 0);

    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        std::cerr << "Surface (G-buffer) framebuffer setup failed!\n";
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

Renderer::XREyePreviewResult Renderer::renderXREyePreview(
    const Camera& camera, const std::vector<SceneObject>& sceneObjects, int eyeIndex,
    int width, int height, const glm::mat4& projection, float nearPlane, float farPlane) {
    XREyePreviewResult result;
    if (width <= 0 || height <= 0) return result;
    eyeIndex = std::clamp(eyeIndex, 0, 1);
    XREyePreview& eye = xrEyePreview[eyeIndex];

    ensureRenderTarget(eye.target, width, height, false, true, true);
    if (eye.target.fbo == 0 || eye.target.texture == 0) return result;

#if !MODULARITY_OPENGL_ES
    const bool timersUsable = (GLAD_GL_VERSION_3_3 != 0);
    if (timersUsable && eye.startQuery[0] == 0) {
        glGenQueries(2, eye.startQuery);
        glGenQueries(2, eye.endQuery);
    }

    const int writeSlot = eye.writeSlot;
    const int readSlot = 1 - writeSlot;
    if (timersUsable && eye.pending[readSlot]) {
        GLint available = 0;
        glGetQueryObjectiv(eye.endQuery[readSlot], GL_QUERY_RESULT_AVAILABLE, &available);
        if (available) {
            GLuint64 began = 0;
            GLuint64 ended = 0;
            glGetQueryObjectui64v(eye.startQuery[readSlot], GL_QUERY_RESULT, &began);
            glGetQueryObjectui64v(eye.endQuery[readSlot], GL_QUERY_RESULT, &ended);
            eye.lastGpuMs = (ended >= began) ? static_cast<double>(ended - began) / 1.0e6 : -1.0;
            eye.pending[readSlot] = false;
        }
    }
    if (timersUsable && eye.startQuery[writeSlot] != 0) {
        glQueryCounter(eye.startQuery[writeSlot], GL_TIMESTAMP);
    }
#endif

    const RenderStats savedViewportStats = viewportStats;
    renderSceneToTarget(camera, sceneObjects, eye.target.fbo, width, height, projection,
                        nearPlane, farPlane, true);
    result.stats = viewportStats;
    viewportStats = savedViewportStats;

#if !MODULARITY_OPENGL_ES
    if (timersUsable && eye.endQuery[writeSlot] != 0) {
        glQueryCounter(eye.endQuery[writeSlot], GL_TIMESTAMP);
        eye.pending[writeSlot] = true;
        eye.writeSlot = readSlot;
    }
#endif

    result.texture = eye.target.texture;
    result.gpuMs = eye.lastGpuMs;
    return result;
}

void Renderer::releaseXREyePreviews() {
    for (XREyePreview& eye : xrEyePreview) {
        releaseRenderTarget(eye.target);
#if !MODULARITY_OPENGL_ES
        if (eye.startQuery[0] != 0) {
            glDeleteQueries(2, eye.startQuery);
            glDeleteQueries(2, eye.endQuery);
        }
#endif
        eye = XREyePreview{};
    }
}

void Renderer::releaseSurfaceTarget() {
    if (surfaceTarget.texture) glDeleteTextures(1, &surfaceTarget.texture);
    if (surfaceTarget.fbo) glDeleteFramebuffers(1, &surfaceTarget.fbo);
    surfaceTarget = SurfaceBufferTarget{};
}

void Renderer::releaseReflectionCastTarget(ReflectionCastTarget& target) {
    if (target.depth) {
        glDeleteRenderbuffers(1, &target.depth);
    }
    if (target.cube) {
        glDeleteTextures(1, &target.cube);
    }
    if (target.fbo) {
        glDeleteFramebuffers(1, &target.fbo);
    }
    target = {};
}

void Renderer::releaseSkyboxReflectionTarget(SkyboxReflectionTarget& target) {
    if (target.depth) {
        glDeleteRenderbuffers(1, &target.depth);
    }
    if (target.cube) {
        glDeleteTextures(1, &target.cube);
    }
    if (target.fbo) {
        glDeleteFramebuffers(1, &target.fbo);
    }
    target = {};
}

// A cube's whole mip chain is what image-based lighting samples by roughness
// (and its smallest levels as diffuse irradiance). Regenerated only when the cube
// is recaptured, never per frame. GLES 3 cannot generate mips for an RGB16F
// target without extensions, so ES keeps the single level and frag.glsl reads
// maxLod 0 as "no chain".
static float GenerateCubeMipChain(unsigned int cube, int resolution) {
#if MODULARITY_OPENGL_ES
    (void)cube; (void)resolution;
    return 0.0f;
#else
    if (cube == 0 || resolution <= 1) return 0.0f;
    glBindTexture(GL_TEXTURE_CUBE_MAP, cube);
    glGenerateMipmap(GL_TEXTURE_CUBE_MAP);
    glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    glBindTexture(GL_TEXTURE_CUBE_MAP, 0);
    return std::floor(std::log2(static_cast<float>(resolution)));
#endif
}

// Image-based lighting reads the captured sky cube on its own unit, so a
// reflection probe can keep unit 11. 22 is the first unit nothing else claims
// (20 and 21 hold the project shader texture arrays).
constexpr int kEnvironmentCubeUnit = 22;
static bool EnvironmentLightingSupported() {
    // Also rules out the ES 2 profile (8 units), whose shader has no such sampler.
    return Modularity::HardwareProfile::Static().maxTextureImageUnits > kEnvironmentCubeUnit;
}

void Renderer::updateSurfaceWetness() {
    const double nowSec = glfwGetTime();
    float dt = surfaceWetnessLastSec >= 0.0 ? static_cast<float>(nowSec - surfaceWetnessLastSec) : 0.0f;
    surfaceWetnessLastSec = nowSec;
    dt = std::clamp(dt, 0.0f, 0.25f);
    // Rain soaks surfaces over ~20 s and they dry over ~60 s. The target follows
    // the rain amount so a drizzle never reaches full puddles.
    const float rain = weatherDrive.active ? std::clamp(weatherDrive.rainAmount, 0.0f, 1.0f) : 0.0f;
    const float target = std::clamp(rain * 1.25f, 0.0f, 1.0f);
    if (target > weatherWetness) {
        weatherWetness = std::min(target, weatherWetness + dt / 20.0f);
    } else {
        weatherWetness = std::max(target, weatherWetness - dt / 60.0f);
    }
    float wet = weatherWetness;
    if (skybox) {
        const float manual = skybox->getSettings().wetness;
        if (manual >= 0.0f) wet = std::min(manual, 1.0f);
    }
    surfaceWetness = std::isfinite(wet) ? std::clamp(wet, 0.0f, 1.0f) : 0.0f;
}

void Renderer::updateSkyboxReflectionTarget() {
    if (!skybox) return;
    const SkyboxSettings& settings = skybox->getSettings();
    const bool wantsEnvironmentLighting =
        settings.environmentLightingIntensity > 0.001f && EnvironmentLightingSupported();
    if ((!settings.environmentReflections || settings.environmentReflectionIntensity <= 0.001f) &&
        !wantsEnvironmentLighting) {
        if (skyboxReflectionTarget.fbo || skyboxReflectionTarget.cube || skyboxReflectionTarget.depth) {
            releaseSkyboxReflectionTarget(skyboxReflectionTarget);
        }
        return;
    }

    uint64_t signature = 1469598103934665603ull;
    auto mix = [&](uint64_t v) {
        signature ^= v;
        signature *= 1099511628211ull;
    };
    auto mixFloat = [&](float value) {
        uint32_t bits = 0;
        std::memcpy(&bits, &value, sizeof(bits));
        mix(bits);
    };
    mix(static_cast<uint64_t>(settings.mode));
    mixFloat(skybox->getTimeOfDay());
    mixFloat(settings.scrollingRepeatX);
    mixFloat(settings.scrollingRepeatY);
    mixFloat(settings.scrollingLookSensitivity);
    mixFloat(settings.scrollingVerticalInfluence);
    for (char c : settings.sunTexturePath) mix(static_cast<unsigned char>(c));
    for (char c : settings.moonTexturePath) mix(static_cast<unsigned char>(c));
    for (char c : settings.scrollingTexturePath) mix(static_cast<unsigned char>(c));
    // Weather changes what the sky looks like (overcast, rain darkening), and the
    // cube now lights the scene, so a storm rolling in has to reach it. Quantised
    // so the slow blend recaptures a handful of times rather than every 0.25 s.
    if (weatherDrive.active) {
        mix(static_cast<uint64_t>(std::lround(weatherDrive.cloudCoverage * 20.0f)));
        mix(static_cast<uint64_t>(std::lround(weatherDrive.cloudDarkness * 20.0f)));
        mix(static_cast<uint64_t>(std::lround(weatherDrive.rainAmount * 20.0f)));
    }

    constexpr int resolution = 128;
    const bool targetMissing = skyboxReflectionTarget.fbo == 0 || skyboxReflectionTarget.cube == 0 || skyboxReflectionTarget.depth == 0;
    const bool mustCapture = targetMissing ||
        skyboxReflectionTarget.resolution != resolution ||
        !skyboxReflectionTarget.hasCapture;
    if (!mustCapture && skyboxReflectionTarget.signature == signature) return;

    constexpr double kMinRecaptureIntervalSec = 0.25;
    const double nowSec = glfwGetTime();
    if (!mustCapture &&
        skyboxReflectionTarget.lastCaptureSec >= 0.0 &&
        nowSec - skyboxReflectionTarget.lastCaptureSec < kMinRecaptureIntervalSec) {
        return;
    }

    if (targetMissing || skyboxReflectionTarget.resolution != resolution) {
        releaseSkyboxReflectionTarget(skyboxReflectionTarget);
        skyboxReflectionTarget.resolution = resolution;
        glGenFramebuffers(1, &skyboxReflectionTarget.fbo);
        glGenTextures(1, &skyboxReflectionTarget.cube);
        glBindTexture(GL_TEXTURE_CUBE_MAP, skyboxReflectionTarget.cube);
        for (int face = 0; face < 6; ++face) {
            glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + face, 0, GL_RGB16F,
                         resolution, resolution, 0, GL_RGB, GL_FLOAT, nullptr);
        }
        glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_R, GL_CLAMP_TO_EDGE);
        glGenRenderbuffers(1, &skyboxReflectionTarget.depth);
        glBindRenderbuffer(GL_RENDERBUFFER, skyboxReflectionTarget.depth);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, resolution, resolution);
        glBindRenderbuffer(GL_RENDERBUFFER, 0);
        glBindTexture(GL_TEXTURE_CUBE_MAP, 0);
    }

    GLint prevFBO = 0;
    GLint prevViewport[4] = {0, 0, currentWidth, currentHeight};
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prevFBO);
    glGetIntegerv(GL_VIEWPORT, prevViewport);

    const glm::vec3 faceDirs[6] = {
        glm::vec3(1.0f, 0.0f, 0.0f),
        glm::vec3(-1.0f, 0.0f, 0.0f),
        glm::vec3(0.0f, 1.0f, 0.0f),
        glm::vec3(0.0f, -1.0f, 0.0f),
        glm::vec3(0.0f, 0.0f, 1.0f),
        glm::vec3(0.0f, 0.0f, -1.0f),
    };
    const glm::vec3 faceUps[6] = {
        glm::vec3(0.0f, -1.0f, 0.0f),
        glm::vec3(0.0f, -1.0f, 0.0f),
        glm::vec3(0.0f, 0.0f, 1.0f),
        glm::vec3(0.0f, 0.0f, -1.0f),
        glm::vec3(0.0f, -1.0f, 0.0f),
        glm::vec3(0.0f, -1.0f, 0.0f),
    };
    const glm::mat4 proj = glm::perspective(glm::radians(90.0f), 1.0f, 0.1f, 10.0f);
    for (int face = 0; face < 6; ++face) {
        glBindFramebuffer(GL_FRAMEBUFFER, skyboxReflectionTarget.fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                               GL_TEXTURE_CUBE_MAP_POSITIVE_X + face,
                               skyboxReflectionTarget.cube, 0);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT,
                                  GL_RENDERBUFFER, skyboxReflectionTarget.depth);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
            break;
        }
        glViewport(0, 0, resolution, resolution);
        glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        const glm::mat4 view = glm::lookAt(glm::vec3(0.0f), faceDirs[face], faceUps[face]);
        renderSkybox(view, proj);
    }

    glBindFramebuffer(GL_FRAMEBUFFER, prevFBO);
    glViewport(prevViewport[0], prevViewport[1], prevViewport[2], prevViewport[3]);
    skyboxReflectionTarget.maxLod = GenerateCubeMipChain(skyboxReflectionTarget.cube, resolution);
    skyboxReflectionTarget.signature = signature;
    skyboxReflectionTarget.hasCapture = true;
    skyboxReflectionTarget.lastCaptureSec = nowSec;
}

void Renderer::updateReflectionCastTargets(const std::vector<SceneObject>& sceneObjects, float nearPlane, float farPlane) {
    if (sceneObjects.empty() || reflectionCapturePass) return;
    const bool useBakedReflections = skybox != nullptr && bakedGIActive(skybox->getSettings());

    std::unordered_set<int> active;
    GLint prevFBO = 0;
    GLint prevViewport[4] = {0, 0, currentWidth, currentHeight};
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prevFBO);
    glGetIntegerv(GL_VIEWPORT, prevViewport);

    const glm::vec3 faceDirs[6] = {
        glm::vec3(1.0f, 0.0f, 0.0f),
        glm::vec3(-1.0f, 0.0f, 0.0f),
        glm::vec3(0.0f, 1.0f, 0.0f),
        glm::vec3(0.0f, -1.0f, 0.0f),
        glm::vec3(0.0f, 0.0f, 1.0f),
        glm::vec3(0.0f, 0.0f, -1.0f),
    };
    const glm::vec3 faceUps[6] = {
        glm::vec3(0.0f, -1.0f, 0.0f),
        glm::vec3(0.0f, -1.0f, 0.0f),
        glm::vec3(0.0f, 0.0f, 1.0f),
        glm::vec3(0.0f, 0.0f, -1.0f),
        glm::vec3(0.0f, -1.0f, 0.0f),
        glm::vec3(0.0f, -1.0f, 0.0f),
    };

    for (const SceneObject& obj : sceneObjects) {
        if (!IsObjectEnabledInHierarchy(obj) || !obj.hasReflectionCast || !obj.reflectionCast.enabled) continue;
        active.insert(obj.id);

        ReflectionCastTarget& target = reflectionCastTargets[obj.id];
        const int resolution = std::clamp(obj.reflectionCast.resolution, 32, 1024);

        // Baked capture (from the GI bake): used instead of rendering the probe unless it is
        // set to update every frame. When the bake goes away, fall back to a live capture.
        const GIBakeReflection* bakedRefl =
            (useBakedReflections && obj.reflectionCast.updateMode != ReflectionCastUpdateMode::EveryFrame)
                ? findBakedReflection(obj.id, resolution) : nullptr;
        if (bakedRefl) {
            if (!target.fromBake || target.bakeRevision != bakedGI.reflectionRevision ||
                target.resolution != resolution || target.cube == 0) {
                if (uploadBakedReflection(target, *bakedRefl)) {
                    target.fromBake = true;
                    target.bakeRevision = bakedGI.reflectionRevision;
                    const_cast<SceneObject&>(obj).reflectionCast.baked = true;
                }
            }
        } else if (target.fromBake) {
            releaseReflectionCastTarget(target);
        }
        target.probePos = obj.position;
        {
            const glm::vec3 half = glm::max(obj.reflectionCast.boxSize * 0.5f, glm::vec3(0.01f));
            target.boxMin = obj.position - half;
            target.boxMax = obj.position + half;
        }
        target.boxProjection = obj.reflectionCast.boxProjection;
        if (target.fromBake) continue;
        const bool targetMissing = target.fbo == 0 || target.cube == 0 || target.depth == 0;
        const bool sizeChanged = target.resolution != resolution;
        const bool shouldCapture = targetMissing ||
            sizeChanged ||
            obj.reflectionCast.updateMode == ReflectionCastUpdateMode::EveryFrame ||
            !obj.reflectionCast.baked ||
            !target.hasCapture;
        if (!shouldCapture) continue;
        // The capture is drawn from the probe, not the view, so a second view in the same
        // frame would render the identical six faces again.
        if (!targetMissing && !sizeChanged && target.hasCapture && frameSerial != 0 &&
            target.capturedFrame == frameSerial) {
            continue;
        }

        if (targetMissing || sizeChanged) {
            releaseReflectionCastTarget(target);
            target.resolution = resolution;
            glGenFramebuffers(1, &target.fbo);
            glGenTextures(1, &target.cube);
            glBindTexture(GL_TEXTURE_CUBE_MAP, target.cube);
            for (int face = 0; face < 6; ++face) {
                glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + face, 0, GL_RGB16F,
                             resolution, resolution, 0, GL_RGB, GL_FLOAT, nullptr);
            }
            glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_R, GL_CLAMP_TO_EDGE);
            glGenRenderbuffers(1, &target.depth);
            glBindRenderbuffer(GL_RENDERBUFFER, target.depth);
            glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, resolution, resolution);
            glBindTexture(GL_TEXTURE_CUBE_MAP, 0);
            glBindRenderbuffer(GL_RENDERBUFFER, 0);
        }
        if (target.fbo == 0 || target.cube == 0 || target.depth == 0) continue;

        reflectionCapturePass = true;
        for (int face = 0; face < 6; ++face) {
            glBindFramebuffer(GL_FRAMEBUFFER, target.fbo);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_CUBE_MAP_POSITIVE_X + face, target.cube, 0);
            glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, target.depth);
            if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
                break;
            }
            glViewport(0, 0, resolution, resolution);
            glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
            glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
            Camera captureCamera;
            captureCamera.position = obj.position;
            captureCamera.front = faceDirs[face];
            captureCamera.up = faceUps[face];
            renderSceneInternal(captureCamera, sceneObjects, resolution, resolution, false, 90.0f, nearPlane, farPlane, false, true);
        }
        reflectionCapturePass = false;
        target.maxLod = GenerateCubeMipChain(target.cube, resolution);
        target.hasCapture = true;
        target.capturedFrame = frameSerial;
        const_cast<SceneObject&>(obj).reflectionCast.baked = true;
    }

    glBindFramebuffer(GL_FRAMEBUFFER, prevFBO);
    glViewport(prevViewport[0], prevViewport[1], prevViewport[2], prevViewport[3]);

    for (auto it = reflectionCastTargets.begin(); it != reflectionCastTargets.end(); ) {
        if (active.find(it->first) == active.end()) {
            releaseReflectionCastTarget(it->second);
            it = reflectionCastTargets.erase(it);
        } else {
            ++it;
        }
    }
}

// ---- Mirrors: port of MirrorV2's MirrorRenderer -------------------------------------------
// For every mirror facing the view the scene is rendered again through the reflection matrix,
// with the projection's near plane moved onto the mirror (oblique frustum) so nothing behind
// it leaks in. The result is in the view's own screen space, so frag.glsl samples it at the
// fragment's projected position. Mirrors seen inside a reflection recurse (depth-first, the
// deepest level first) until the root mirror's recursion count; past that, or past the
// surface's max distance, a mirror shows its fade colour.
struct Renderer::MirrorView {
    Camera camera;               // (reflected) eye: lighting, fog, billboards
    glm::mat4 view{1.0f};        // camera view * reflections so far
    glm::mat4 projection{1.0f};  // oblique for reflections
};

struct Renderer::MirrorTreeContext {
    struct Entry {
        const SceneObject* obj = nullptr;
        MirrorPlane plane;
        glm::vec3 boundsCenter{0.0f};
        float boundsRadius = 0.0f;
        bool hasBounds = false;
    };
    const std::vector<SceneObject>* sceneObjects = nullptr;
    std::vector<Entry> mirrors;
    glm::mat4 baseProjection{1.0f};  // the eye's own projection; every level clips from it
    int width = 0;
    int height = 0;
    float nearPlane = 0.1f;
    float farPlane = 100.0f;
    int eye = 0;
    int renderBudget = 0;
};

namespace {
// Upper bound on reflection renders per eye and view: N mutually visible mirrors grow as
// N*(N-1)^(depth-1), which no frame budget survives.
constexpr int kMaxMirrorRendersPerView = 24;
// Pool entries of a size no view asked for in this many updates are released.
constexpr uint64_t kMirrorPoolIdleUpdates = 240;
}

void Renderer::applyFrontFace(bool ccw) const {
    glFrontFace((ccw != invertFrontFace) ? GL_CCW : GL_CW);
}

void Renderer::releaseMirrorTargets() {
    for (auto& entry : mirrorTexturePool) {
        releaseRenderTarget(entry.target);
        releaseRenderTarget(entry.post);
    }
    mirrorTexturePool.clear();
    mirrorBindings.clear();
    releaseRenderTarget(mirrorVolumetricTarget);
    releaseRenderTarget(mirrorVolumetricBlurTarget);
    releaseBloomChain(mirrorBloomChain);
}

void Renderer::updateMirrorTargets(const Camera& camera, const std::vector<SceneObject>& sceneObjects, int width, int height, float fovDeg, float nearPlane, float farPlane) {
    if (camera.orthographic || width <= 0 || height <= 0) {
        mirrorBindingEye = 0;
        for (auto& binding : mirrorBindings) binding.second = MirrorBinding{};
        return;
    }
    const glm::mat4 projection = sceneProjectionOverride
        ? *sceneProjectionOverride
        : BuildCameraProjection(camera, width, height, fovDeg, nearPlane, farPlane);
    updateMirrorTargets(&camera, &projection, 1, sceneObjects, width, height, nearPlane, farPlane);
}

void Renderer::updateMirrorTargets(const Camera* cameras, const glm::mat4* projections, int eyeCount,
                                   const std::vector<SceneObject>& sceneObjects, int width, int height,
                                   float nearPlane, float farPlane) {
    mirrorBindingEye = 0;
    for (auto& binding : mirrorBindings) binding.second = MirrorBinding{};
    if (!cameras || !projections || eyeCount <= 0 || width <= 0 || height <= 0) return;
    eyeCount = std::min(eyeCount, 2);

    MirrorTreeContext ctx;
    ctx.sceneObjects = &sceneObjects;
    for (const auto& obj : sceneObjects) {
        if (!IsObjectEnabledInHierarchy(obj) || !obj.hasRenderer || obj.renderType != RenderType::Mirror) continue;
        MirrorTreeContext::Entry entry;
        entry.obj = &obj;
        const glm::mat4 model = BuildSceneObjectModelMatrix(obj);
        if (!BuildMirrorPlane(model, entry.plane)) continue;
        entry.hasBounds = TryComputeObjectCullSphere(obj, model, entry.boundsCenter, entry.boundsRadius);
        ctx.mirrors.push_back(entry);
    }
    if (ctx.mirrors.empty()) {
        if (!mirrorTexturePool.empty() || !mirrorBindings.empty()) releaseMirrorTargets();
        return;
    }
    ++mirrorUpdateSerial;
    for (auto& entry : mirrorTexturePool) entry.inUse = false;

    GLint prevFBO = 0;
    GLint prevViewport[4] = {0, 0, width, height};
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prevFBO);
    glGetIntegerv(GL_VIEWPORT, prevViewport);
    const bool prevCapturePass = reflectionCapturePass;
    const glm::mat4* prevProjectionOverride = sceneProjectionOverride;
    const glm::mat4* prevViewOverride = sceneViewOverride;
    const glm::mat4* prevSkyProjection = skyProjectionOverride;
    const unsigned int prevDepthTexture = sceneDepthTextureForPass;
    const unsigned int prevColorTexture = sceneColorTextureForPass;
    const bool prevHiZ = optimizationSettings.hiZOcclusionCulling;
    // Reflections are secondary captures: no probe/sky-capture updates, SSR, GI tracing,
    // volumetrics or rain of their own (the same contract as reflection probe captures),
    // and no Hi-Z, whose pyramid belongs to the primary view.
    reflectionCapturePass = true;
    sceneDepthTextureForPass = 0;
    sceneColorTextureForPass = 0;
    optimizationSettings.hiZOcclusionCulling = false;

    ctx.width = width;
    ctx.height = height;
    ctx.nearPlane = nearPlane;
    ctx.farPlane = farPlane;
    for (int eye = 0; eye < eyeCount; ++eye) {
        ctx.eye = eye;
        ctx.baseProjection = projections[eye];
        ctx.renderBudget = kMaxMirrorRendersPerView;
        mirrorBindingEye = eye;
        MirrorView root;
        root.camera = cameras[eye];
        root.view = cameras[eye].getViewMatrix();
        root.projection = projections[eye];
        renderMirrorLevel(ctx, root, 1, 0, -1);
    }

    reflectionCapturePass = prevCapturePass;
    sceneProjectionOverride = prevProjectionOverride;
    sceneViewOverride = prevViewOverride;
    skyProjectionOverride = prevSkyProjection;
    sceneDepthTextureForPass = prevDepthTexture;
    sceneColorTextureForPass = prevColorTexture;
    optimizationSettings.hiZOcclusionCulling = prevHiZ;
    invertFrontFace = false;
    mirrorPassSkipId = -1;
    mirrorBindingEye = 0;
    glFrontFace(GL_CCW);
    glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(prevFBO));
    glViewport(prevViewport[0], prevViewport[1], prevViewport[2], prevViewport[3]);

    for (auto it = mirrorTexturePool.begin(); it != mirrorTexturePool.end();) {
        if (!it->inUse && mirrorUpdateSerial - it->lastUsedSerial > kMirrorPoolIdleUpdates) {
            releaseRenderTarget(it->target);
            releaseRenderTarget(it->post);
            it = mirrorTexturePool.erase(it);
        } else {
            ++it;
        }
    }
}

void Renderer::renderMirrorLevel(MirrorTreeContext& ctx, const MirrorView& view, int depth,
                                 int rootRecursions, int parentId) {
    const int eye = ctx.eye;
    // Every mirror starts this level showing its fade colour; the ones rendered below get
    // their textures once their own reflections exist.
    auto resetBindings = [&]() {
        for (const auto& entry : ctx.mirrors) {
            MirrorBinding& binding = mirrorBindings[entry.obj->id];
            binding.texture[eye] = 0;
            binding.blend[eye] = 0.0f;
        }
    };
    resetBindings();

    struct Pending {
        int id;
        unsigned int texture;
        float blend;
    };
    std::vector<Pending> pending;
    const FrustumPlanes frustum = BuildFrustumPlanes(view.projection * view.view);
    const glm::vec3 eyePos = view.camera.position;

    for (const auto& entry : ctx.mirrors) {
        const SceneObject& obj = *entry.obj;
        const MirrorSettings& settings = obj.mirror;
        if (obj.id == parentId) continue;
        // MirrorSurface.VisibleFromCamera: facing the eye and inside its frustum.
        if (glm::dot(entry.plane.normal, eyePos - entry.plane.point) <= 1e-4f) continue;
        if (entry.hasBounds && !SphereInsideFrustum(frustum, entry.boundsCenter, entry.boundsRadius)) continue;
        if ((view.camera.cullingMask & (1u << (static_cast<uint32_t>(obj.layer) & 31u))) == 0u) continue;
        const float distance = MirrorQuadDistance(entry.plane, eyePos);
        if (depth == 1 && distance > settings.maxRenderDistance) continue;
        const int recursions = depth == 1 ? std::clamp(settings.recursions, 1, 8) : rootRecursions;
        const bool tooFar = distance > settings.maxRenderDistance && !settings.recursiveDarkening;
        if (depth > recursions || tooFar || ctx.renderBudget <= 0) continue;
        --ctx.renderBudget;

        const glm::vec3 n = entry.plane.normal;
        const float planeD = -glm::dot(n, entry.plane.point) - settings.clipPlaneOffset;
        const glm::mat4 reflection = MirrorReflectionMatrix(n, planeD);
        MirrorView child;
        child.view = view.view * reflection;
        child.camera = view.camera;
        child.camera.position = glm::vec3(reflection * glm::vec4(eyePos, 1.0f));
        child.camera.front = glm::normalize(glm::reflect(view.camera.front, n));
        child.camera.up = glm::normalize(glm::reflect(view.camera.up, n));
        child.camera.renderShadows = view.camera.renderShadows && settings.renderShadows;
        child.camera.cullingMask = settings.cullingMask;
        child.camera.solidBackground = settings.useClearColor || view.camera.solidBackground;
        if (settings.useClearColor) child.camera.backgroundColor = settings.clearColor;
        {
            const glm::vec3 clipPoint = entry.plane.point + n * settings.clipPlaneOffset;
            const glm::vec3 cpos = glm::vec3(child.view * glm::vec4(clipPoint, 1.0f));
            glm::vec3 cnormal = glm::mat3(child.view) * n;
            const float cnLen = glm::length(cnormal);
            if (!(cnLen > 1e-6f)) continue;
            cnormal /= cnLen;
            child.projection = MirrorObliqueProjection(ctx.baseProjection,
                                                       glm::vec4(cnormal, -glm::dot(cpos, cnormal)));
        }

        // Deeper mirrors first: their textures are what this reflection shows.
        renderMirrorLevel(ctx, child, depth + 1, recursions, obj.id);

        const float scale = glm::clamp(settings.resolutionScale, 0.05f, 2.0f);
        const int targetWidth = std::clamp(static_cast<int>(std::lround(ctx.width * scale)), 16, 8192);
        const int targetHeight = std::clamp(static_cast<int>(std::lround(ctx.height * scale)), 16, 8192);
        // SDR8 renderers allocate 8-bit regardless; compare what the target will really be.
        const bool wantHdr = settings.hdr && colorPrecision != RendererColorPrecision::SDR8;
        MirrorPoolEntry* slot = nullptr;
        for (auto& candidate : mirrorTexturePool) {
            if (!candidate.inUse && candidate.target.width == targetWidth &&
                candidate.target.height == targetHeight && candidate.target.hdr == wantHdr &&
                candidate.target.fbo != 0) {
                slot = &candidate;
                break;
            }
        }
        if (!slot) {
            mirrorTexturePool.emplace_back();
            slot = &mirrorTexturePool.back();
            // Sampleable depth: volumetrics and post FX (AO, depth of field) read it.
            RenderTargetOptions options;
            options.hdr = wantHdr;
            options.depth = true;
            options.depthSampleable = true;
            ensureRenderTarget(slot->target, targetWidth, targetHeight, options);
        }
        if (slot->target.fbo == 0 || slot->target.texture == 0) continue;
        slot->inUse = true;
        slot->lastUsedSerial = mirrorUpdateSerial;
        // TextureWrapMode.Mirror: refraction near the edges folds back into the image.
        // Filtering is per mirror and pool entries are shared, so set it on every use.
        auto applyMirrorSampling = [&](unsigned int texture) {
            if (texture == 0) return;
            const GLint filter = settings.filtering ? GL_LINEAR : GL_NEAREST;
            glBindTexture(GL_TEXTURE_2D, texture);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_MIRRORED_REPEAT);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_MIRRORED_REPEAT);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
            glBindTexture(GL_TEXTURE_2D, 0);
        };

        glBindFramebuffer(GL_FRAMEBUFFER, slot->target.fbo);
        glViewport(0, 0, targetWidth, targetHeight);
        glDisable(GL_SCISSOR_TEST);
        glDepthMask(GL_TRUE);
        const glm::vec3 clearColor = child.camera.solidBackground ? child.camera.backgroundColor : glm::vec3(0.0f);
        glClearColor(clearColor.r, clearColor.g, clearColor.b, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

        sceneViewOverride = &child.view;
        sceneProjectionOverride = &child.projection;
        skyProjectionOverride = &ctx.baseProjection;
        invertFrontFace = (depth % 2) == 1;   // an odd number of reflections reverses winding
        mirrorPassSkipId = obj.id;            // the mirror sits on the near plane of its own view
        mirrorPassEnv.active = true;
        mirrorPassEnv.fog = settings.envFog;
        mirrorPassEnv.particles = settings.envParticles;
        mirrorPassEnv.rain = settings.envRain;
        mirrorPassEnv.volumetrics = settings.envVolumetrics;
        mirrorPassEnv.gi = settings.envGlobalIllumination;
        // Volumetrics read the pass's depth; nothing else in a reflection pass does.
        sceneDepthTextureForPass = settings.envVolumetrics ? slot->target.depthTexture : 0u;
        renderSceneInternal(child.camera, *ctx.sceneObjects, targetWidth, targetHeight, false,
                            FOV, ctx.nearPlane, ctx.farPlane, true, !child.camera.solidBackground);
        sceneDepthTextureForPass = 0;
        mirrorPassEnv = MirrorPassEnvironment{};
        sceneViewOverride = nullptr;
        sceneProjectionOverride = nullptr;
        skyProjectionOverride = nullptr;
        invertFrontFace = false;
        mirrorPassSkipId = -1;
        glFrontFace(GL_CCW);

        unsigned int reflectionTexture = slot->target.texture;
        if (settings.postProcessing) {
            // Own output target and bloom chain: the shared preview ones would be resized
            // back and forth between the reflection and the views every frame.
            postFxTargetOverride = &slot->post;
            postFxBloomChainOverride = &mirrorBloomChain;
            const unsigned int processed =
                applyPostProcessing(child.camera, *ctx.sceneObjects, slot->target.texture,
                                    targetWidth, targetHeight, false, slot->target.depthTexture,
                                    &child.projection);
            postFxTargetOverride = nullptr;
            postFxBloomChainOverride = nullptr;
            if (processed != 0) reflectionTexture = processed;
            glBindFramebuffer(GL_FRAMEBUFFER, slot->target.fbo);
        }
        applyMirrorSampling(reflectionTexture);

        pending.push_back({obj.id, reflectionTexture,
                           MirrorDistanceBlend(settings, depth, recursions, distance)});
    }

    // The sibling subtrees above rebound mirrors for their own reflections; restore this
    // level's view of the world.
    resetBindings();
    for (const Pending& p : pending) {
        MirrorBinding& binding = mirrorBindings[p.id];
        binding.texture[eye] = p.texture;
        binding.blend[eye] = p.blend;
    }
}

Renderer::UiTargetInfo Renderer::ensureUiTarget(int id,
                                                int width,
                                                int height,
                                                int layer,
                                                MaterialProperties::TextureFilter filter,
                                                bool allowAtlas) {
    if (!moduRenderContextLive()) {
        return {};
    }

    width = std::clamp(width, 16, 4096);
    height = std::clamp(height, 16, 4096);
    const GLint glFilter = ToGLTextureFilter(filter);

    auto setTargetFilter = [&](RenderTarget& target, bool force = false) {
        if (target.texture == 0) return;
        if (!force && target.textureFilter == filter) return;
        glBindTexture(GL_TEXTURE_2D, target.texture);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, glFilter);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, glFilter);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        target.textureFilter = filter;
    };

    auto makeView = [&](RenderTarget& target, bool invalidated) {
        UiTargetInfo view;
        view.fbo = target.fbo;
        view.texture = target.texture;
        view.width = width;
        view.height = height;
        view.framebufferWidth = target.width;
        view.framebufferHeight = target.height;
        view.clearWidth = width;
        view.clearHeight = height;
        view.uvTransform = glm::vec4(1.0f, 1.0f, 0.0f, 0.0f);
        view.invalidated = invalidated;
        return view;
    };

    auto ensureDedicated = [&](bool preserveInvalidated) {
        RenderTarget& target = uiTargets[id];
        const bool targetInvalidated =
            target.fbo == 0 || target.texture == 0 || target.width != width ||
            target.height != height || !target.hasAlpha || target.hasDepth || target.hdr;
        ensureRenderTarget(target, width, height, true, false, false);
        setTargetFilter(target, targetInvalidated);

        UiTargetInfo view = makeView(target, targetInvalidated);
        view.framebufferWidth = width;
        view.framebufferHeight = height;
        view.clearX = 0;
        view.clearY = 0;
        view.usesAtlas = false;
        auto prev = uiTargetViews.find(id);
        if (prev != uiTargetViews.end()) {
            view.invalidated = view.invalidated || preserveInvalidated ||
                               prev->second.invalidated ||
                               prev->second.texture != view.texture ||
                               prev->second.usesAtlas;
        } else {
            view.invalidated = true;
        }
        uiTargetViews[id] = view;
        return view;
    };

    const int clearWidth = width + kUiAtlasPadding * 2;
    const int clearHeight = height + kUiAtlasPadding * 2;
    if (!allowAtlas || clearWidth > uiAtlasMaxSize || clearHeight > uiAtlasMaxSize) {
        return ensureDedicated(false);
    }

    const uint64_t atlasKey = BuildUiAtlasKey(layer, filter);
    UiAtlasTarget& atlas = uiTargetAtlases[atlasKey];
    bool atlasInvalidated = false;

    auto allocateSlot = [&](UiAtlasSlot& slot) -> bool {
        if (atlas.size <= 0) return false;
        if (slot.clearWidth > atlas.size || slot.clearHeight > atlas.size) return false;
        if (atlas.cursorX + slot.clearWidth > atlas.size) {
            atlas.cursorX = 0;
            atlas.cursorY += atlas.rowHeight;
            atlas.rowHeight = 0;
        }
        if (atlas.cursorY + slot.clearHeight > atlas.size) return false;
        slot.clearX = atlas.cursorX;
        slot.clearY = atlas.cursorY;
        slot.x = slot.clearX + kUiAtlasPadding;
        slot.y = slot.clearY + kUiAtlasPadding;
        atlas.cursorX += slot.clearWidth;
        atlas.rowHeight = std::max(atlas.rowHeight, slot.clearHeight);
        return true;
    };

    auto repackAtlas = [&](int requestedSize) -> bool {
        std::vector<std::pair<int, UiAtlasSlot>> slots;
        slots.reserve(atlas.slots.size());
        for (const auto& entry : atlas.slots) {
            slots.push_back(entry);
        }
        std::sort(slots.begin(), slots.end(),
                  [](const auto& a, const auto& b) {
                      if (a.second.clearHeight != b.second.clearHeight) {
                          return a.second.clearHeight > b.second.clearHeight;
                      }
                      return a.first < b.first;
                  });

        int size = std::max(1024, NextPowerOfTwoAtLeast(requestedSize));
        size = std::max(size, atlas.size);
        while (size <= uiAtlasMaxSize) {
            UiAtlasTarget packed;
            packed.size = size;
            bool fits = true;
            for (auto& entry : slots) {
                UiAtlasSlot slot = entry.second;
                if (slot.clearWidth > packed.size || slot.clearHeight > packed.size) {
                    fits = false;
                    break;
                }
                if (packed.cursorX + slot.clearWidth > packed.size) {
                    packed.cursorX = 0;
                    packed.cursorY += packed.rowHeight;
                    packed.rowHeight = 0;
                }
                if (packed.cursorY + slot.clearHeight > packed.size) {
                    fits = false;
                    break;
                }
                slot.clearX = packed.cursorX;
                slot.clearY = packed.cursorY;
                slot.x = slot.clearX + kUiAtlasPadding;
                slot.y = slot.clearY + kUiAtlasPadding;
                packed.cursorX += slot.clearWidth;
                packed.rowHeight = std::max(packed.rowHeight, slot.clearHeight);
                packed.slots[entry.first] = slot;
            }
            if (fits) {
                atlas.size = packed.size;
                atlas.cursorX = packed.cursorX;
                atlas.cursorY = packed.cursorY;
                atlas.rowHeight = packed.rowHeight;
                atlas.slots = std::move(packed.slots);
                atlasInvalidated = true;
                return true;
            }
            if (size >= uiAtlasMaxSize) break;
            size = std::min(uiAtlasMaxSize, size * 2);
        }
        return false;
    };

    bool slotInvalidated = false;
    auto slotIt = atlas.slots.find(id);
    if (slotIt == atlas.slots.end()) {
        UiAtlasSlot slot;
        slot.contentWidth = width;
        slot.contentHeight = height;
        slot.clearWidth = clearWidth;
        slot.clearHeight = clearHeight;

        if (atlas.size <= 0) {
            atlas.size = std::min(uiAtlasMaxSize, std::max(1024, NextPowerOfTwoAtLeast(std::max(clearWidth, clearHeight))));
        }
        if (!allocateSlot(slot)) {
            auto oldSlots = atlas.slots;
            atlas.slots[id] = slot;
            if (!repackAtlas(std::max(atlas.size * 2, std::max(clearWidth, clearHeight)))) {
                atlas.slots = std::move(oldSlots);
                return ensureDedicated(false);
            }
        } else {
            atlas.slots[id] = slot;
        }
        slotInvalidated = true;
    } else if (slotIt->second.contentWidth != width ||
               slotIt->second.contentHeight != height) {
        auto oldSlots = atlas.slots;
        slotIt->second.contentWidth = width;
        slotIt->second.contentHeight = height;
        slotIt->second.clearWidth = clearWidth;
        slotIt->second.clearHeight = clearHeight;
        if (!repackAtlas(std::max(atlas.size, std::max(clearWidth, clearHeight)))) {
            atlas.slots = std::move(oldSlots);
            atlas.slots.erase(id);
            repackAtlas(std::max(1024, atlas.size));
            return ensureDedicated(false);
        }
        slotInvalidated = true;
    }

    const bool targetInvalidated =
        atlas.target.fbo == 0 || atlas.target.texture == 0 ||
        atlas.target.width != atlas.size || atlas.target.height != atlas.size ||
        !atlas.target.hasAlpha || atlas.target.hasDepth || atlas.target.hdr;
    ensureRenderTarget(atlas.target, atlas.size, atlas.size, true, false, false);
    setTargetFilter(atlas.target, targetInvalidated);
    atlasInvalidated = atlasInvalidated || targetInvalidated;

    if (atlasInvalidated) {
        for (const auto& entry : atlas.slots) {
            auto viewIt = uiTargetViews.find(entry.first);
            if (viewIt != uiTargetViews.end()) {
                viewIt->second.invalidated = true;
            }
        }
    }

    const UiAtlasSlot& slot = atlas.slots[id];
    UiTargetInfo view;
    view.fbo = atlas.target.fbo;
    view.texture = atlas.target.texture;
    view.width = width;
    view.height = height;
    view.framebufferWidth = atlas.target.width;
    view.framebufferHeight = atlas.target.height;
    view.x = slot.x;
    view.y = slot.y;
    view.clearX = slot.clearX;
    view.clearY = slot.clearY;
    view.clearWidth = slot.clearWidth;
    view.clearHeight = slot.clearHeight;
    view.uvTransform = BuildUiTargetUvTransform(slot.x, slot.y, width, height,
                                                atlas.target.width, atlas.target.height);
    view.usesAtlas = true;
    view.atlasKey = atlasKey;
    auto prev = uiTargetViews.find(id);
    view.invalidated = slotInvalidated || atlasInvalidated;
    if (prev != uiTargetViews.end()) {
        view.invalidated = view.invalidated || prev->second.invalidated ||
                           prev->second.texture != view.texture ||
                           !prev->second.usesAtlas ||
                           prev->second.atlasKey != atlasKey ||
                           prev->second.x != view.x ||
                           prev->second.y != view.y;
    } else {
        view.invalidated = true;
    }
    uiTargetViews[id] = view;
    return view;
}

Renderer::UiTargetInfo Renderer::getUiTargetInfo(int id) const {
    auto it = uiTargetViews.find(id);
    return (it != uiTargetViews.end()) ? it->second : UiTargetInfo{};
}

void Renderer::markUiTargetRendered(int id) {
    auto it = uiTargetViews.find(id);
    if (it != uiTargetViews.end()) {
        it->second.invalidated = false;
    }
}

void Renderer::cleanupUiTargets(const std::unordered_set<int>& active) {
    if (!moduRenderContextLive()) {
        uiTargets.clear();
        uiTargetViews.clear();
        uiTargetAtlases.clear();
        return;
    }

    for (auto it = uiTargetViews.begin(); it != uiTargetViews.end();) {
        if (active.find(it->first) == active.end()) {
            it = uiTargetViews.erase(it);
        } else {
            ++it;
        }
    }

    for (auto it = uiTargets.begin(); it != uiTargets.end();) {
        auto viewIt = uiTargetViews.find(it->first);
        if (active.find(it->first) == active.end() ||
            viewIt == uiTargetViews.end() ||
            viewIt->second.usesAtlas) {
            releaseRenderTarget(it->second);
            it = uiTargets.erase(it);
        } else {
            ++it;
        }
    }

    for (auto atlasIt = uiTargetAtlases.begin(); atlasIt != uiTargetAtlases.end();) {
        UiAtlasTarget& atlas = atlasIt->second;
        for (auto slotIt = atlas.slots.begin(); slotIt != atlas.slots.end();) {
            auto viewIt = uiTargetViews.find(slotIt->first);
            if (active.find(slotIt->first) == active.end() ||
                viewIt == uiTargetViews.end() ||
                !viewIt->second.usesAtlas ||
                viewIt->second.atlasKey != atlasIt->first) {
                slotIt = atlas.slots.erase(slotIt);
            } else {
                ++slotIt;
            }
        }
        if (atlas.slots.empty()) {
            releaseRenderTarget(atlas.target);
            atlasIt = uiTargetAtlases.erase(atlasIt);
        } else {
            ++atlasIt;
        }
    }
}

bool Renderer::isObjectVisibleInCapturedFrustums(const SceneObject& obj, float radiusMargin) const {
    if (capturedSceneFrustums.empty()) {
        return true;
    }
    glm::vec3 center(0.0f);
    float radius = 0.0f;
    if (!TryComputeObjectCullSphere(obj, BuildSceneObjectModelMatrix(obj), center, radius)) {
        return true;
    }
    radius *= std::max(1.0f, radiusMargin);
    for (const auto& planes : capturedSceneFrustums) {
        FrustumPlanes frustum{planes};
        if (SphereInsideFrustum(frustum, center, radius)) {
            return true;
        }
    }
    return false;
}

bool Renderer::measureObjectScreenSizePx(const SceneObject& obj, glm::vec2& outSizePx,
                                         bool& outUnbounded) const {
    outSizePx = glm::vec2(0.0f);
    outUnbounded = false;
    if (capturedSceneViews.empty()) {
        return false;
    }
    // Sprite quads span -0.5..0.5 in local X/Y, so the model axes are the
    // world-space edge lengths.
    const glm::mat4 model = BuildSceneObjectModelMatrix(obj);
    const glm::vec3 center(model[3]);
    const float worldWidth = glm::length(glm::vec3(model[0]));
    const float worldHeight = glm::length(glm::vec3(model[1]));
    glm::vec3 cullCenter(0.0f);
    float cullRadius = 0.0f;
    const bool hasCullSphere = TryComputeObjectCullSphere(obj, model, cullCenter, cullRadius);
    bool seen = false;
    for (size_t i = 0; i < capturedSceneViews.size(); ++i) {
        const CapturedSceneView& captured = capturedSceneViews[i];
        if (captured.width <= 0 || captured.height <= 0) {
            continue;
        }
        if (hasCullSphere && i < capturedSceneFrustums.size() &&
            !SphereInsideFrustum(FrustumPlanes{capturedSceneFrustums[i]}, cullCenter, cullRadius)) {
            continue;
        }
        seen = true;
        const float pxPerUnitAtUnitDepth =
            0.5f * std::max(std::abs(captured.proj[0][0]) * static_cast<float>(captured.width),
                            std::abs(captured.proj[1][1]) * static_cast<float>(captured.height));
        float pxPerUnit = pxPerUnitAtUnitDepth;
        const bool perspective = std::abs(captured.proj[3][3]) < 0.5f;
        if (perspective) {
            const float depth = -(captured.view * glm::vec4(center, 1.0f)).z;
            if (!(depth > 1e-3f)) {
                // Centre at or behind the eye while the quad is still in view.
                outUnbounded = true;
                return true;
            }
            pxPerUnit /= depth;
        }
        if (!std::isfinite(pxPerUnit)) {
            outUnbounded = true;
            return true;
        }
        outSizePx.x = std::max(outSizePx.x, worldWidth * pxPerUnit);
        outSizePx.y = std::max(outSizePx.y, worldHeight * pxPerUnit);
    }
    return seen;
}

void Renderer::ensureQuad() {
    if (quadVAO != 0) return;

    float quadVertices[] = {
        // positions   // texcoords
        -1.0f,  1.0f, 0.0f, 1.0f,
        -1.0f, -1.0f, 0.0f, 0.0f,
         1.0f, -1.0f, 1.0f, 0.0f,

        -1.0f,  1.0f, 0.0f, 1.0f,
         1.0f, -1.0f, 1.0f, 0.0f,
         1.0f,  1.0f, 1.0f, 1.0f
    };

    glGenVertexArrays(1, &quadVAO);
    glGenBuffers(1, &quadVBO);
    glBindVertexArray(quadVAO);
    glBindBuffer(GL_ARRAY_BUFFER, quadVBO);
    glBufferData(GL_ARRAY_BUFFER, sizeof(quadVertices), quadVertices, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), (void*)0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), (void*)(2 * sizeof(float)));
    glBindVertexArray(0);
}

void Renderer::drawFullscreenQuad() {
    recordFullscreenDraw();
    if (quadVAO == 0) ensureQuad();
    glBindVertexArray(quadVAO);
    glDrawArrays(GL_TRIANGLES, 0, 6);
    glBindVertexArray(0);
}

void Renderer::resetStats(RenderStats& stats) {
    stats = RenderStats{};
}

void Renderer::recordDrawCall() {
    if (!activeStats) return;
    activeStats->drawCalls += 1;
}

void Renderer::recordMeshDraw() {
    if (!activeStats) return;
    activeStats->drawCalls += 1;
    activeStats->meshDraws += 1;
}

void Renderer::recordFullscreenDraw() {
    if (!activeStats) return;
    activeStats->drawCalls += 1;
    activeStats->fullscreenDraws += 1;
}

void Renderer::clearHistory() {
    viewportMotionHistory.valid = false;
}

unsigned int Renderer::renderAmbientOcclusion(unsigned int depthTexture, int width, int height,
                                               const glm::mat4& projection, float radius) {
    if (!aoShader || !aoBlurShader || depthTexture == 0) return 0;
    RenderTargetOptions options;
    options.depth = false;
    options.rg16f = true;
    const int aoWidth = (width + 1) / 2, aoHeight = (height + 1) / 2;
    // Keep the largest storage seen. XR, desktop and preview views have different
    // sizes, and resizing these shared buffers back and forth would allocate every frame.
    ensureRenderTarget(aoTarget, std::max(aoWidth, aoTarget.width),
                       std::max(aoHeight, aoTarget.height), options);
    ensureRenderTarget(aoBlurTarget, aoTarget.width, aoTarget.height, options);
    if (!aoTarget.fbo || !aoBlurTarget.fbo) return 0;
    const glm::vec2 fullTexel(1.0f / width, 1.0f / height);
    const glm::vec2 aoTexel(1.0f / aoTarget.width, 1.0f / aoTarget.height);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);
    aoShader->use();
    aoShader->setInt("sceneDepth", 0);
    aoShader->setMat4("inverseProjection", glm::inverse(projection));
    aoShader->setMat4("projection", projection);
    aoShader->setVec2("depthTexelSize", fullTexel);
    aoShader->setFloat("radius", radius);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, depthTexture);
    glBindFramebuffer(GL_FRAMEBUFFER, aoTarget.fbo);
    glViewport(0, 0, aoWidth, aoHeight);
    drawFullscreenQuad();
    Modu2DStats::CountPostFxPass();

    aoBlurShader->use();
    aoBlurShader->setInt("sourceTex", 0);
    aoBlurShader->setFloat("radius", radius);
    aoBlurShader->setVec2("sourceScale", glm::vec2(aoWidth, aoHeight) * aoTexel);
    aoBlurShader->setVec2("sourceTexelSize", aoTexel);
    for (int axis = 0; axis < 2; ++axis) {
        glBindFramebuffer(GL_FRAMEBUFFER, axis == 0 ? aoBlurTarget.fbo : aoTarget.fbo);
        glBindTexture(GL_TEXTURE_2D, axis == 0 ? aoTarget.texture : aoBlurTarget.texture);
        aoBlurShader->setVec2("stepUv", axis == 0 ? glm::vec2(aoTexel.x, 0.0f)
                                                                : glm::vec2(0.0f, aoTexel.y));
        drawFullscreenQuad();
        Modu2DStats::CountPostFxPass();
    }
    return aoTarget.texture;
}

int Renderer::ensureBloomChain(BloomChain& chain, int width, int height) {
    int count = 0;
    int w = width / 2;
    int h = height / 2;
    while (count < kMaxBloomMips && w >= 2 && h >= 2) {
        ensureRenderTarget(chain.down[count], w, h, false, true, false);
        if (chain.down[count].fbo == 0 || chain.down[count].texture == 0) break;
        ++count;
        w /= 2;
        h /= 2;
    }
    int upCount = 0;
    while (upCount + 1 < count) {
        RenderTarget& up = chain.up[upCount];
        ensureRenderTarget(up, chain.down[upCount].width, chain.down[upCount].height, false, true, false);
        if (up.fbo == 0 || up.texture == 0) break;
        ++upCount;
    }
    count = std::min(count, upCount + 1);
    // Levels a larger size used would otherwise hold their memory until shutdown.
    for (int i = count; i < kMaxBloomMips; ++i) {
        if (chain.down[i].fbo != 0) releaseRenderTarget(chain.down[i]);
    }
    for (int i = count > 0 ? count - 1 : 0; i < kMaxBloomMips; ++i) {
        if (chain.up[i].fbo != 0) releaseRenderTarget(chain.up[i]);
    }
    return count;
}

unsigned int Renderer::renderBloom(BloomChain& chain, unsigned int sourceTexture, int width, int height,
                                   const PostFXSettings& settings, PostProcessStats& postStats) {
    using Clock = std::chrono::steady_clock;
    const int mipCount = ensureBloomChain(chain, width, height);
    if (mipCount <= 0) return 0;

    glDisable(GL_DEPTH_TEST);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    {
        MODU_PROFILE_SCOPE("Bloom Extract", ProfilerSampleCategory::RenderDetail);
        const auto bloomExtractStart = Clock::now();
        bloomDownShader->use();
        bloomDownShader->setFloat("threshold", settings.bloomThreshold);
        bloomDownShader->setFloat("softKnee", settings.bloomSoftKnee);
        glActiveTexture(GL_TEXTURE0);
        unsigned int readTexture = sourceTexture;
        int readWidth = width;
        int readHeight = height;
        for (int i = 0; i < mipCount; ++i) {
            RenderTarget& dst = chain.down[i];
            bloomDownShader->setBool("prefilter", i == 0);
            bloomDownShader->setVec2("sourceTexelSize", glm::vec2(1.0f / readWidth, 1.0f / readHeight));
            glBindTexture(GL_TEXTURE_2D, readTexture);
            glBindFramebuffer(GL_FRAMEBUFFER, dst.fbo);
            glViewport(0, 0, dst.width, dst.height);
            glClear(GL_COLOR_BUFFER_BIT);
            drawFullscreenQuad();
            Modu2DStats::CountPostFxPass();
            readTexture = dst.texture;
            readWidth = dst.width;
            readHeight = dst.height;
        }
        postStats.bloomExtractDestinationTextureId = chain.down[0].texture;
        postStats.bloomExtractDestinationFramebufferId = chain.down[0].fbo;
        postStats.bloomExtractMs = std::chrono::duration<float, std::milli>(Clock::now() - bloomExtractStart).count();
    }

    unsigned int bloomTex = chain.down[0].texture;
    if (mipCount > 1) {
        MODU_PROFILE_SCOPE("Bloom Blur", ProfilerSampleCategory::RenderDetail);
        const auto bloomBlurStart = Clock::now();
        // Spread (0.5..4.5 in the inspector) picks how much of the wider levels
        // survives into the final glow.
        const float spread = glm::clamp((settings.bloomRadius - 0.5f) / 4.0f, 0.0f, 1.0f);
        bloomUpShader->use();
        bloomUpShader->setFloat("scatter", glm::mix(0.5f, 0.92f, spread));
        for (int i = mipCount - 2; i >= 0; --i) {
            const RenderTarget& low = (i == mipCount - 2) ? chain.down[i + 1] : chain.up[i + 1];
            RenderTarget& dst = chain.up[i];
            bloomUpShader->setVec2("lowTexelSize", glm::vec2(1.0f / low.width, 1.0f / low.height));
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, low.texture);
            glActiveTexture(GL_TEXTURE1);
            glBindTexture(GL_TEXTURE_2D, chain.down[i].texture);
            glBindFramebuffer(GL_FRAMEBUFFER, dst.fbo);
            glViewport(0, 0, dst.width, dst.height);
            glClear(GL_COLOR_BUFFER_BIT);
            drawFullscreenQuad();
            Modu2DStats::CountPostFxPass();
        }
        glActiveTexture(GL_TEXTURE0);
        bloomTex = chain.up[0].texture;
        postStats.bloomBlurMs = std::chrono::duration<float, std::milli>(Clock::now() - bloomBlurStart).count();
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glEnable(GL_DEPTH_TEST);
    postStats.bloomMipCount = mipCount;
    postStats.bloomBlurTextureId = bloomTex;
    postStats.bloomBlurFramebufferId = findFramebufferForTexture(bloomTex);
    postStats.bloomUsed = true;
    return bloomTex;
}

void Renderer::releaseBloomChain(BloomChain& chain) {
    for (int i = 0; i < kMaxBloomMips; ++i) {
        releaseRenderTarget(chain.down[i]);
        releaseRenderTarget(chain.up[i]);
    }
}

int Renderer::beginPostGpuTimer(PostGpuTimer& timer) {
#if MODULARITY_OPENGL_ES
    (void)timer;
    return -1;
#else
    if (GLAD_GL_VERSION_3_3 == 0 || timer.recording) return -1;
    if (timer.queries[0][0] == 0) {
        glGenQueries(PostGpuTimer::kSlots * 3, &timer.queries[0][0]);
    }
    for (int slot = 0; slot < PostGpuTimer::kSlots; ++slot) {
        if (!timer.pending[slot]) continue;
        // Timestamps complete in order: the last stamp landing means all three have.
        GLint available = 0;
        glGetQueryObjectiv(timer.queries[slot][2], GL_QUERY_RESULT_AVAILABLE, &available);
        if (!available) continue;
        GLuint64 stamps[3] = {0, 0, 0};
        for (int i = 0; i < 3; ++i) {
            glGetQueryObjectui64v(timer.queries[slot][i], GL_QUERY_RESULT, &stamps[i]);
        }
        auto elapsedMs = [](GLuint64 began, GLuint64 ended) {
            return ended >= began ? static_cast<float>(static_cast<double>(ended - began) / 1.0e6) : -1.0f;
        };
        timer.bloomMs = elapsedMs(stamps[0], stamps[1]);
        timer.compositeMs = elapsedMs(stamps[1], stamps[2]);
        timer.totalMs = elapsedMs(stamps[0], stamps[2]);
        timer.pending[slot] = false;
    }
    // Every slot still in flight means the GPU is several post calls behind;
    // skip timing this one rather than overwrite an unread result.
    const int slot = timer.writeSlot;
    if (timer.pending[slot]) return -1;
    glQueryCounter(timer.queries[slot][0], GL_TIMESTAMP);
    timer.recording = true;
    return slot;
#endif
}

void Renderer::stampPostGpuTimer(PostGpuTimer& timer, int slot, int stamp) {
#if MODULARITY_OPENGL_ES
    (void)timer;
    (void)slot;
    (void)stamp;
#else
    if (slot < 0 || stamp < 1 || stamp > 2) return;
    glQueryCounter(timer.queries[slot][stamp], GL_TIMESTAMP);
    if (stamp == 2) {
        timer.pending[slot] = true;
        timer.writeSlot = (slot + 1) % PostGpuTimer::kSlots;
        timer.recording = false;
    }
#endif
}

void Renderer::releasePostGpuTimer(PostGpuTimer& timer) {
#if !MODULARITY_OPENGL_ES
    if (timer.queries[0][0] != 0) {
        glDeleteQueries(PostGpuTimer::kSlots * 3, &timer.queries[0][0]);
    }
#endif
    timer = PostGpuTimer{};
}

void Renderer::clearTarget(RenderTarget& target) {
    if (target.fbo == 0 || target.width <= 0 || target.height <= 0) return;
    glBindFramebuffer(GL_FRAMEBUFFER, target.fbo);
    glViewport(0, 0, target.width, target.height);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

unsigned int Renderer::findFramebufferForTexture(unsigned int texture) const {
    if (texture == 0) return 0;
    if (texture == viewportTexture) return framebuffer;
    if (stereoState) for (const auto& target : stereoState->eyeTargets)
        if (texture == target.texture) return target.fbo;

    auto findTargetMatch = [texture](const RenderTarget& target) -> unsigned int {
        return (target.texture == texture) ? target.fbo : 0u;
    };

    if (unsigned int match = findTargetMatch(previewTarget)) return match;
    if (unsigned int match = findTargetMatch(externalSceneTarget)) return match;
    if (unsigned int match = findTargetMatch(postTarget)) return match;
    if (unsigned int match = findTargetMatch(previewPostTarget)) return match;
    if (unsigned int match = findTargetMatch(externalPostTarget)) return match;
    for (const BloomChain* chain : {&viewportBloomChain, &auxBloomChain}) {
        for (int i = 0; i < kMaxBloomMips; ++i) {
            if (unsigned int match = findTargetMatch(chain->down[i])) return match;
            if (unsigned int match = findTargetMatch(chain->up[i])) return match;
        }
    }
    if (unsigned int match = findTargetMatch(selectionMaskTarget)) return match;

    for (const auto& [id, target] : extraPreviewTargets) {
        (void)id;
        if (unsigned int match = findTargetMatch(target)) return match;
    }
    for (const auto& entry : mirrorTexturePool) {
        if (unsigned int match = findTargetMatch(entry.target)) return match;
    }
    for (const auto& [id, target] : uiTargets) {
        (void)id;
        if (unsigned int match = findTargetMatch(target)) return match;
    }
    for (const auto& [key, atlas] : uiTargetAtlases) {
        (void)key;
        if (unsigned int match = findTargetMatch(atlas.target)) return match;
    }

    return 0;
}

void Renderer::logPostFxDebug(const PostProcessStats& stats, bool allowHistory) const {
    (void)stats;
    (void)allowHistory;
}

void Renderer::resize(int w, int h) {
    {
        ModuRenderer::ResizeRequest request;
        request.width = w;
        request.height = h;
        request.currentWidth = currentWidth;
        request.currentHeight = currentHeight;
        request.initialized = (framebuffer != 0 && viewportTexture != 0 && sceneDepthTexture != 0);
        request.resizeInProgress = resizeInProgress;
        request.shuttingDown = rendererShuttingDown;

        const ModuRenderer::ResizeDecision decision =
            ModuRenderer::EvaluateResizeRequest(request);
        if (decision != ModuRenderer::ResizeDecision::Accept) {
            if (decision == ModuRenderer::ResizeDecision::RejectNotInitialized &&
                framebuffer != 0) {
                static bool warned = false;
                if (!warned) {
                    warned = true;
                    std::cerr << "Renderer::resize rejected as not-initialized while the "
                                 "framebuffer exists - the viewport will not follow its "
                                 "panel size.\n";
                }
            }
            return;
        }
    }

#ifndef __ANDROID__
    if (glfwGetCurrentContext() == nullptr) {
        return;
    }
#endif

    {
        GLint maxTexture = 0;
        GLint maxRenderbuffer = 0;
        glGetIntegerv(GL_MAX_TEXTURE_SIZE, &maxTexture);
        glGetIntegerv(GL_MAX_RENDERBUFFER_SIZE, &maxRenderbuffer);
        const GLint limit = std::min(maxTexture > 0 ? maxTexture : 16384,
                                     maxRenderbuffer > 0 ? maxRenderbuffer : 16384);
        ModuRenderer::ClampResizeToLimit(w, h, static_cast<int>(limit));
        if (w == currentWidth && h == currentHeight) return;
    }

    struct ResizeGuard {
        bool& flag;
        explicit ResizeGuard(bool& f) : flag(f) { flag = true; }
        ~ResizeGuard() { flag = false; }
    } resizeGuard(resizeInProgress);

    currentWidth = w;
    currentHeight = h;

    GLint previousFramebuffer = 0;
    GLint previousTexture = 0;
    GLint previousRenderbuffer = 0;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &previousFramebuffer);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &previousTexture);
    glGetIntegerv(GL_RENDERBUFFER_BINDING, &previousRenderbuffer);

    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);

    glBindTexture(GL_TEXTURE_2D, viewportTexture);
    {
        const bool sdr = (colorPrecision == RendererColorPrecision::SDR8);
        glTexImage2D(GL_TEXTURE_2D, 0, sdr ? GL_RGBA8 : GL_RGBA16F, currentWidth, currentHeight,
                     0, GL_RGBA, sdr ? GL_UNSIGNED_BYTE : GL_FLOAT, NULL);
    }
    glBindTexture(GL_TEXTURE_2D, sceneDepthTexture);
    allocateDepthStencilTexture(currentWidth, currentHeight);

    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        std::cerr << "Framebuffer incomplete after resize!\n";
    }

    // Same options applyPostProcessing asks for, so the first post frame after a
    // resize doesn't reallocate them again.
    ensureRenderTarget(postTarget, currentWidth, currentHeight, true, true, false);
    ensureRenderTarget(selectionMaskTarget, currentWidth, currentHeight);
    clearHistory();
    displayTexture = viewportTexture;

    glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(previousFramebuffer));
    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(previousTexture));
    glBindRenderbuffer(GL_RENDERBUFFER, static_cast<GLuint>(previousRenderbuffer));
}

void Renderer::beginRender(const glm::mat4& view, const glm::mat4& proj, const glm::vec3& cameraPos) {
    (void)view;
    (void)proj;
    (void)cameraPos;
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    Runtime2DCountStateBind();
    glViewport(0, 0, currentWidth, currentHeight);
    glClearColor(0.1f, 0.1f, 0.1f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    displayTexture = viewportTexture;
}

void Renderer::renderSkybox(const glm::mat4& view, const glm::mat4& proj) {
    if (skybox) {
        const glm::mat4 invView = glm::inverse(view);
        skybox->setCameraPosition(glm::vec3(invView[3]), frameSerial);
        glDepthFunc(GL_LEQUAL);
        skybox->draw(glm::value_ptr(view), glm::value_ptr(proj));
        glDepthFunc(GL_LESS);

        shader->use();
        shader->setMat4("view", view);
        shader->setMat4("projection", proj);
    }
}

void Renderer::renderObject(const SceneObject& obj) {
    glm::mat4 model = BuildSceneObjectModelMatrix(obj);

    const bool mirroredTransform = glm::determinant(glm::mat3(model)) < 0.0f;
    GLint restoreFrontFace = GL_CCW;
    if (mirroredTransform) {
        glGetIntegerv(GL_FRONT_FACE, &restoreFrontFace);
        glFrontFace(restoreFrontFace == GL_CCW ? GL_CW : GL_CCW);
    }
    struct FrontFaceRestore {
        bool active;
        GLint value;
        ~FrontFaceRestore() { if (active) glFrontFace(value); }
    } frontFaceRestore{mirroredTransform, restoreFrontFace};

    const bool hasRuntimeAlbedoOverride =
        obj.runtimeHasAlbedoTextureOverride && obj.runtimeAlbedoTextureOverrideId != 0;
    bool hasMaterialAsset = !obj.materialPath.empty();
    bool hasCustomShader = !obj.vertexShaderPath.empty() || !obj.fragmentShaderPath.empty();
    bool hasAnySurfaceInput = hasRuntimeAlbedoOverride ||
                              !obj.albedoTexturePath.empty() ||
                              !obj.overlayTexturePath.empty() ||
                              !obj.normalMapPath.empty();
    // Nothing assigned: plain lit material colour, or the purple placeholder when the project
    // asks for it (Graphics > Missing Material Placeholder).
    const bool untexturedDefault = !hasMaterialAsset && !hasCustomShader && !hasAnySurfaceInput;
    bool missingMaterialAndShader = untexturedDefault && missingMaterialPlaceholder;

    shader->setMat4("model", model);
    shader->setVec3("materialColor", missingMaterialAndShader ? glm::vec3(1.0f) : obj.material.color);
    shader->setFloat("materialAlpha", missingMaterialAndShader ? 1.0f : obj.material.alpha);
    shader->setFloat("ambientStrength", obj.material.ambientStrength);
    shader->setFloat("specularStrength", obj.material.specularStrength);
    shader->setBool("specularEnabled", specularEnabled);
    shader->setFloat("shininess", obj.material.shininess);
    shader->setFloat("normalMapIntensity", obj.material.normalMapIntensity);
    shader->setFloat("mixAmount", obj.material.textureMix);
    shader->setFloat("uScrollSpeed", obj.material.scrollSpeed);
    shader->setVec2("uScrollDir", obj.material.scrollDirection);
    shader->setVec3("uCloudColor", obj.material.cloudColor);
    shader->setVec3("uCloudSkyColor", obj.material.cloudSkyColor);
    shader->setFloat("uCloudScale", obj.material.cloudScale);
    shader->setFloat("uCloudCoverage", obj.material.cloudCoverage);
    shader->setFloat("uCloudSoftness", obj.material.cloudSoftness);
    shader->setInt("uCloudDetail", obj.material.cloudDetail);
    shader->setFloat("uCloudSpeed", obj.material.cloudSpeed);
    shader->setFloat("uCloudWarp", obj.material.cloudWarp);
    shader->setFloat("uCloudHighlight", obj.material.cloudHighlight);
    shader->setFloat("uCloudStars", obj.material.cloudStars);
    shader->setFloat("uCloudHorizon", obj.material.cloudHorizon);
    shader->setVec4("uvTransform", BuildSurfaceUvTransform(&obj, obj.material));
    shader->setVec4("uvRect", BuildSpriteUvRect(obj));
    shader->setBool("unlit", obj.renderType == RenderType::Sprite || missingMaterialAndShader);
    // This single-object path binds no environment cube and no weather; clear
    // what the scene pass may have left on the shared program.
    shader->setFloat("clearcoat", obj.material.pbrEnabled ? std::clamp(obj.material.clearcoat, 0.0f, 1.0f) : 0.0f);
    shader->setFloat("clearcoatRoughness", std::clamp(obj.material.clearcoatRoughness, 0.0f, 1.0f));
    shader->setBool("hasEnvironmentCube", false);
    shader->setInt("environmentCube", 11);
    shader->setFloat("surfaceWetness", 0.0f);

    Texture* baseTex = texture1;
    if (missingMaterialAndShader && missingMaterialFallbackTexture != 0) {
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, missingMaterialFallbackTexture);
    } else if (untexturedDefault && debugWhiteTexture != 0) {
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, debugWhiteTexture);
    } else if (hasRuntimeAlbedoOverride) {
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, obj.runtimeAlbedoTextureOverrideId);
    } else {
        if (!obj.albedoTexturePath.empty()) {
            if (auto* t = getTexture(obj.albedoTexturePath, obj.material.textureFilter)) baseTex = t;
        }
        if (baseTex) baseTex->Bind(GL_TEXTURE0);
    }

    bool overlayUsed = false;
    const bool mirrorDraw = obj.renderType == RenderType::Mirror;
    shader->setBool("mirrorSurface", mirrorDraw);
    if (mirrorDraw) {
        auto it = mirrorBindings.find(obj.id);
        const unsigned int texture = it != mirrorBindings.end() ? it->second.texture[0] : 0u;
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, texture ? texture : debugWhiteTexture);
        shader->setBool("unlit", false);
        shader->setInt("mirrorMode", static_cast<int>(obj.mirror.surfaceMode));
        shader->setVec3("mirrorReflectionTint", obj.mirror.reflectionTint);
        shader->setVec3("mirrorFadeColor", obj.mirror.fadeColor);
        const float blend = texture ? it->second.blend[0] : 0.0f;
        shader->setVec2("mirrorBlend", glm::vec2(blend, blend));
        shader->setFloat("mirrorSpecular", obj.mirror.specular);
        shader->setFloat("mirrorRefraction", obj.mirror.refraction);
        shader->setFloat("mirrorNormalToAlbedo", obj.mirror.normalToAlbedo);
        shader->setVec4("mirrorNormalTransform", obj.mirror.normalTilingOffset);
        shader->setVec2("mirrorNormalScroll", glm::vec2(0.0f));
        shader->setFloat("mirrorBlur", glm::clamp(obj.mirror.blur, 0.0f, 2.0f) / 100.0f);
        shader->setBool("mirrorHasAlbedo", hasRuntimeAlbedoOverride || !obj.albedoTexturePath.empty());
    }
    if (!mirrorDraw && obj.useOverlay && !obj.overlayTexturePath.empty()) {
        if (auto* t = getTexture(obj.overlayTexturePath, obj.material.textureFilter)) {
            t->Bind(GL_TEXTURE1);
            overlayUsed = true;
        }
    }
    if (!mirrorDraw && !overlayUsed && texture2) {
        texture2->Bind(GL_TEXTURE1);
    }
    shader->setBool("hasOverlay", overlayUsed);

    bool normalUsed = false;
    if (!obj.normalMapPath.empty()) {
        if (auto* t = getTexture(obj.normalMapPath, obj.material.textureFilter, true)) {
            t->Bind(GL_TEXTURE2);
            normalUsed = true;
        }
    }
    shader->setBool("hasNormalMap", normalUsed);
    if (skybox) {
        const SkyboxSettings& skySettings = skybox->getSettings();
        shader->setFloat("reflectionFadeStart", skySettings.reflectionDistanceFadeStart);
        shader->setFloat("reflectionFadeEnd", skySettings.reflectionDistanceFadeEnd);
        shader->setBool("fogEnabled", skySettings.fogEnabled);
        shader->setInt("fogMode", skySettings.fogMode);
        shader->setVec3("fogColor", skybox->sceneFogColor());
        shader->setFloat("fogStart", skySettings.fogStart);
        shader->setFloat("fogEnd", skySettings.fogEnd);
        shader->setFloat("fogDensity", skySettings.fogDensity);
        shader->setFloat("fogHeight", skySettings.fogHeight);
        shader->setFloat("fogHeightFalloff", skySettings.fogHeightFalloff);
    } else {
        shader->setBool("fogEnabled", false);
    }

    switch (obj.renderType) {
        case RenderType::Cube:
            cubeMesh->draw();
            break;
        case RenderType::Sphere:
            sphereMesh->draw();
            break;
        case RenderType::Capsule:
            capsuleMesh->draw();
            break;
        case RenderType::Plane:
            if (planeMesh) planeMesh->draw();
            break;
        case RenderType::Mirror:
            if (planeMesh) planeMesh->draw();
            break;
        case RenderType::Sprite:
            if (planeMesh) planeMesh->draw();
            break;
        case RenderType::Torus:
            if (torusMesh) torusMesh->draw();
            break;
        case RenderType::OBJMesh:
            if (obj.meshId >= 0) {
                Mesh* objMesh = g_objLoader.getMesh(obj.meshId);
                if (objMesh) {
                    objMesh->draw();
                }
            }
            break;
        case RenderType::Model:
            if (obj.meshId >= 0) {
                Mesh* modelMesh = modelMeshFor(obj);
                if (modelMesh) {
                    modelMesh->draw();
                }
            }
            break;
        case RenderType::None:
        default:
            break;
    }
}

namespace {
bool MainDirectionalSunDirection(const std::vector<SceneObject>& sceneObjects,
                                 glm::vec3& outDirection) {
    for (const auto& obj : sceneObjects) {
        if (!IsObjectEnabledInHierarchy(obj)) continue;
        if (!obj.hasLight || !obj.light.enabled) continue;
        if (obj.light.type != LightType::Directional) continue;

        glm::mat4 rotation(1.0f);
        rotation = glm::rotate(rotation, glm::radians(obj.rotation.x), glm::vec3(1.0f, 0.0f, 0.0f));
        rotation = glm::rotate(rotation, glm::radians(obj.rotation.y), glm::vec3(0.0f, 1.0f, 0.0f));
        rotation = glm::rotate(rotation, glm::radians(obj.rotation.z), glm::vec3(0.0f, 0.0f, 1.0f));
        const glm::vec3 forward = glm::vec3(rotation * glm::vec4(0.0f, 0.0f, 1.0f, 0.0f));
        if (glm::dot(forward, forward) < 1e-6f) continue;
        if (!std::isfinite(forward.x) || !std::isfinite(forward.y) || !std::isfinite(forward.z)) continue;

        outDirection = -glm::normalize(forward);
        return true;
    }
    return false;
}
} // namespace

// =====================================================================================
// Optimized render path, scene-aware half (Project Settings > Graphics Manager >
// Optimization). The GL half is RenderOptimization.cpp and the shared state is in
// RenderOptimizationInternal.h. None of this runs unless an optimization is enabled.
// =====================================================================================

namespace {

const std::string kEmptyRenderPath;
const std::string kMultiDrawVertPath = "Resources/Shaders/vert_mdi.glsl";
const std::string kShadowDirectionalMultiDrawVertPath =
    "Resources/Shaders/shadow_directional_depth_mdi_vert.glsl";
const std::string kShadowCubeMultiDrawVertPath = "Resources/Shaders/shadow_depth_mdi_vert.glsl";

// Surface features a pass needs compiled in; anything not listed becomes a constant.
enum SurfaceFeature : uint32_t {
    kSurfaceFog = 1u, kSurfaceAreaLights = 2u, kSurfaceContactHardening = 4u,
    kSurfaceLiveGI = 8u, kSurfaceWet = 16u, kSurfaceBakedDetail = 32u,
    kSurfaceLights = 64u, kSurfaceReflections = 128u
};
// The setting has to hold for a few passes before a variant is compiled for it.
constexpr int kSurfaceFeatureSettlePasses = 8;
// A flickering lamp must not keep switching variants: lights count as used this much longer.
constexpr int kSurfaceLightsHoldPasses = 600;

// MODULARITY_SURFACE_VARIANTS=0 draws everything with the full surface shader.
bool SurfaceVariantsEnabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("MODULARITY_SURFACE_VARIANTS");
        return !(value && value[0] == '0');
    }();
    return enabled;
}

// Low quality soft cube shadows through the GPU's filtered depth test. MODULARITY_SHADOW_COMPARE=0 turns it off.
// The maps are bound a second time for it, because project shaders read them as plain depth.
constexpr int kShadowCompareUnit = 26;   // first of four
bool ShadowCompareSupported() {
#if MODULARITY_OPENGL_ES
    return false;
#else
    static const bool enabled = [] {
        const char* value = std::getenv("MODULARITY_SHADOW_COMPARE");
        return !(value && value[0] == '0');
    }();
    return enabled && Modularity::HardwareProfile::Static().maxTextureImageUnits >= kShadowCompareUnit + 4;
#endif
}

// Cross-frame shadow map reuse. MODULARITY_SHADOW_CACHE=0 turns it off (A/B validation).
bool ShadowCacheEnabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("MODULARITY_SHADOW_CACHE");
        return !(value && value[0] == '0');
    }();
    return enabled;
}

// Static/changing split of point-light shadow maps. MODULARITY_SHADOW_LAYERS=0 turns it off.
bool ShadowLayersEnabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("MODULARITY_SHADOW_LAYERS");
        return !(value && value[0] == '0');
    }();
    return enabled && ShadowCacheEnabled();
}

// How often a point light whose only changing casters are swaying trees redraws them. Anything
// else that moves in its range still updates it every frame. MODULARITY_SHADOW_WIND_HZ
// overrides it; 0 redraws the trees every frame.
double ShadowWindInterval() {
    static const double interval = [] {
        const char* value = std::getenv("MODULARITY_SHADOW_WIND_HZ");
        const double hz = value ? std::atof(value) : 60.0;
        return hz > 0.0 ? 1.0 / hz : 0.0;
    }();
    return ShadowCacheEnabled() ? interval : 0.0;
}

// Metres any point of a caster may drift before its shadow is redrawn: around a hundredth of a
// shadow map texel at room scale.
constexpr float kShadowCasterStillDistance = 0.0001f;

// Frames an object must hold still before its shadow moves to the static layer.
constexpr uint64_t kShadowCasterSettleFrames = 30;

// FNV-1a over 64-bit words with an extra fold; raw bit patterns, so any change at all
// (even -0.0 vs 0.0) reads as different and only costs a re-render.
struct ShadowSignature {
    uint64_t hash = 1469598103934665603ull;
    // False once a caster's depth output cannot be derived from hashed inputs.
    bool valid = true;
    void u64(uint64_t value) {
        hash ^= value;
        hash *= 1099511628211ull;
        hash ^= hash >> 32;
    }
    void f32(float value) { u64(HashFloat64(value)); }
    void floats(const float* values, size_t count) {
        size_t i = 0;
        for (; i + 1 < count; i += 2) {
            uint64_t word = 0;
            std::memcpy(&word, values + i, sizeof(word));
            u64(word);
        }
        if (i < count) f32(values[i]);
    }
    void mat4(const glm::mat4& m) { floats(&m[0][0], 16); }
    void vec3(const glm::vec3& v) { floats(&v.x, 3); }
    void vec4(const glm::vec4& v) { floats(&v.x, 4); }
};

uint64_t ShaderPairHash(const std::string& vert, const std::string& frag) {
    return HashCombine64(HashString64(vert), HashString64(frag));
}

uint64_t TextureSetHash(const std::string* const* paths, size_t count,
                        MaterialProperties::TextureFilter filter, bool useOverlay) {
    uint64_t hash = 1469598103934665603ull;
    for (size_t i = 0; i < count; ++i) {
        hash = HashCombine64(hash, HashString64(*paths[i]));
    }
    hash = HashCombine64(hash, static_cast<uint64_t>(filter));
    return HashCombine64(hash, useOverlay ? 2u : 1u);
}

uint64_t HashCachedMaterial(const RenderOpt::CachedRenderable& entry) {
    HashKeyVisitor visitor{1469598103934665603ull};
    for (const std::string& path : entry.paths) {
        visitor.str(path);
    }
    visitor.flag(entry.useOverlay);
    VisitMaterialPropertiesKey(entry.material, visitor);
    // A per-draw uniform, so batches must split on it. (The static merge key predates
    // it and does not include it.)
    visitor.num(entry.material.alphaCutoff);
    return visitor.hash;
}

uint32_t InternGroup(std::unordered_map<uint64_t, uint32_t>& table, uint64_t key) {
    auto found = table.find(key);
    if (found != table.end()) {
        return found->second;
    }
    const uint32_t id = static_cast<uint32_t>(table.size() + 1);
    table.emplace(key, id);
    return id;
}

// Opaque draw order: program first (a switch re-sends every light uniform), then the
// texture set, then material values, then cull/front-face state, and last a coarse
// front-to-back bucket so draws that share all of that still get early depth rejection.
// The bucket is deliberately coarse: within one the sort is stable, so objects keep scene
// order, and the draw loop reads each SceneObject (kilobytes apiece) close to sequentially.
// A fine depth key scattered those reads across the whole scene array; in a 4900-object
// test the cache misses cost more than the state changes the sort saved.
uint64_t OpaqueSortKey(uint32_t shaderGroup, uint32_t textureGroup, uint64_t materialKey,
                       uint32_t stateBits, float depth, float farPlane) {
    float normalized = depth / std::max(farPlane, 1e-3f);
    if (!(normalized > 0.0f)) normalized = 0.0f;
    if (normalized > 1.0f) normalized = 1.0f;
    const uint64_t depthBits = static_cast<uint64_t>(normalized * 7.0f);
    return (static_cast<uint64_t>(shaderGroup & 0xFFFu) << 52) |
           (static_cast<uint64_t>(textureGroup & 0xFFFFFu) << 32) |
           ((materialKey & 0xFFFull) << 20) |
           (static_cast<uint64_t>(stateBits & 0xFu) << 16) |
           depthBits;
}

float FiniteOr(float value, float fallback) {
    return std::isfinite(value) ? value : fallback;
}

bool IsUiCanvas3DObject(const SceneObject& obj) {
    return obj.hasUI && obj.ui.type == UIElementType::Canvas && obj.ui.renderIn3D;
}

float MillisecondsSince(std::chrono::steady_clock::time_point start) {
    return std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - start).count();
}

} // namespace

Mesh* Renderer::OptimizationState::meshFor(Renderer& renderer, const SceneObject& obj, bool applyBlendShapes) {
    switch (obj.renderType) {
        case RenderType::Cube: return renderer.cubeMesh;
        case RenderType::Sphere: return renderer.sphereMesh;
        case RenderType::Capsule: return renderer.capsuleMesh;
        case RenderType::Plane:
        case RenderType::Mirror:
        case RenderType::Sprite: return renderer.planeMesh;
        case RenderType::Torus: return renderer.torusMesh;
        case RenderType::OBJMesh:
            return obj.meshId != -1 ? g_objLoader.getMesh(obj.meshId) : nullptr;
        case RenderType::Model:
            if (obj.meshId == -1) return nullptr;
            return applyBlendShapes ? renderer.modelMeshFor(obj) : getModelLoader().getMesh(obj.meshId);
        case RenderType::None:
            break;
    }
    return nullptr;
}

void Renderer::OptimizationState::refreshTransforms(const RenderableList& sceneObjects,
                                                    const Camera& camera, bool forceRecompute) {
    if (cache.size() != sceneObjects.size()) {
        cache.resize(sceneObjects.size());
        bounds.resize(sceneObjects.size());
    }
    for (size_t i = 0; i < sceneObjects.size(); ++i) {
        const SceneObject& obj = sceneObjects[i];
        if (!IsObjectEnabledInHierarchy(obj) || !DrawsOwnMesh(obj)) {
            continue;
        }
        RenderOpt::CachedRenderable& entry = cache[i];
        if (entry.objectId != obj.id) {
            // A different object now sits at this index (insertions, deletions, a new
            // scene): nothing cached here describes it.
            entry.objectId = obj.id;
            entry.transformValid = false;
            entry.materialValid = false;
            entry.materialCheckedFrame = UINT64_MAX;
            entry.alphaTextureGeneration = UINT64_MAX;
            entry.staticMergeFlagGeneration = UINT64_MAX;
        }
        glm::vec3 localCenter(0.0f);
        glm::vec3 localExtents(0.0f);
        // "Never Cull" rigs report no bounds; passesCulling always draws an object without them.
        const bool hasLocalBounds = !IsNeverCulled(obj) && TryGetObjectLocalBounds(obj, localCenter, localExtents);
        // A camera-facing sprite's matrix depends on the camera, so it never stays valid.
        const bool cameraDependent = obj.renderType == RenderType::Sprite && obj.faceCamera;
        const bool windPadded = obj.material.usesProjectShader();
        if (!forceRecompute && !cameraDependent && entry.transformValid &&
            entry.position == obj.position && entry.rotation == obj.rotation &&
            entry.scale == obj.scale && entry.renderType == obj.renderType &&
            entry.meshId == obj.meshId && entry.faceCamera == obj.faceCamera &&
            entry.windPadded == windPadded &&
            entry.hasLocalBounds == hasLocalBounds &&
            (!hasLocalBounds || (entry.localCenter == localCenter &&
                                 entry.localExtents == localExtents))) {
            continue;
        }
        entry.position = obj.position;
        entry.rotation = obj.rotation;
        entry.scale = obj.scale;
        entry.renderType = obj.renderType;
        entry.meshId = obj.meshId;
        entry.faceCamera = obj.faceCamera;
        entry.windPadded = windPadded;
        entry.hasLocalBounds = hasLocalBounds;
        entry.localCenter = localCenter;
        entry.localExtents = localExtents;
        entry.model = BuildSceneObjectModelMatrix(obj, &camera.position, &camera.up);
        entry.mirrored = glm::determinant(glm::mat3(entry.model)) < 0.0f;
        entry.transformVersion = ++versionCounter;
        if (entry.transformVersion == 0) {
            entry.transformVersion = ++versionCounter;   // 0 means "never uploaded"
        }
        entry.transformValid = true;

        RenderOpt::CullBounds& b = bounds[i];
        b.hasBounds = 0;
        if (hasLocalBounds) {
            RenderOpt::ComputeWorldBounds(entry.model, localCenter, localExtents, b);
            if (windPadded) {
                // Same growth as TryComputeObjectCullSphere gives the legacy sphere.
                const float padded = ProjectWindPaddedRadius(b.radius);
                const float pad = padded - b.radius;
                b.radius = padded;
                b.extents += glm::vec3(pad);
            }
        }
    }
}

void Renderer::OptimizationState::refreshMaterials(const RenderableList& sceneObjects,
                                                   uint64_t frameSerial, bool forceRecompute) {
    for (size_t i = 0; i < sceneObjects.size() && i < cache.size(); ++i) {
        const SceneObject& obj = sceneObjects[i];
        if (!IsObjectEnabledInHierarchy(obj) || !DrawsOwnMesh(obj)) {
            continue;
        }
        RenderOpt::CachedRenderable& entry = cache[i];
        if (entry.objectId != obj.id) {
            continue;
        }
        if (!forceRecompute && entry.materialCheckedFrame == frameSerial) {
            continue;
        }
        entry.materialCheckedFrame = frameSerial;
        const std::string* current[RenderOpt::kPathCount] = {
            &obj.vertexShaderPath, &obj.fragmentShaderPath, &obj.materialPath,
            &obj.albedoTexturePath, &obj.overlayTexturePath, &obj.normalMapPath,
            &obj.metallicRoughnessMapPath, &obj.metallicMapPath, &obj.roughnessMapPath,
            &obj.opacityMapPath, &obj.emissiveMapPath, &obj.occlusionMapPath, &obj.heightMapPath};
        // Byte comparison can report a change that is not one (padding, -0.0), which only
        // costs a recompute; it can never miss a real change.
        bool unchanged = !forceRecompute && entry.materialValid &&
                         entry.useOverlay == obj.useOverlay &&
                         std::memcmp(&entry.material, &obj.material, sizeof(MaterialProperties)) == 0;
        for (int p = 0; unchanged && p < RenderOpt::kPathCount; ++p) {
            unchanged = entry.paths[static_cast<size_t>(p)] == *current[p];
        }
        if (unchanged) {
            continue;
        }
        entry.material = obj.material;
        entry.useOverlay = obj.useOverlay;
        for (int p = 0; p < RenderOpt::kPathCount; ++p) {
            entry.paths[static_cast<size_t>(p)] = *current[p];
        }
        entry.materialKey = HashCachedMaterial(entry);
        // The program a project shader material resolves to is part of its identity: hash that pair
        // instead of the (empty) object paths so project shader and Standard objects never interleave.
        const ProjectModel projectModel = ResolveProjectModel(obj);
        if (projectModel != ProjectModel::None) {
            const ProjectPrograms& projectPrograms = GetProjectPrograms(projectModel);
            entry.shaderGroup = InternGroup(shaderGroups, ShaderPairHash(projectPrograms.vert, projectPrograms.frag));
        } else {
            entry.shaderGroup = InternGroup(shaderGroups,
                                            ShaderPairHash(entry.paths[RenderOpt::kPathVert],
                                                           entry.paths[RenderOpt::kPathFrag]));
        }
        entry.textureGroup = InternGroup(textureGroups,
                                         TextureSetHash(&current[RenderOpt::kPathAlbedo], 10,
                                                        obj.material.textureFilter, obj.useOverlay));
        entry.materialVersion = ++versionCounter;
        entry.materialValid = true;
    }
}

bool Renderer::OptimizationState::resolveAlphaBlend(Renderer& renderer, uint32_t objectIndex,
                                                    const SceneObject& obj) {
    RenderOpt::CachedRenderable& entry = cache[objectIndex];
    if (entry.alphaMaterialVersion == entry.materialVersion &&
        entry.alphaTextureGeneration == renderer.textureCacheGeneration) {
        return entry.albedoAlphaBlend;
    }
    entry.albedoAlphaBlend = false;
    entry.overlayAlphaBlend = false;
    if (!obj.albedoTexturePath.empty()) {
        if (Texture* tex = renderer.getTexture(obj.albedoTexturePath, obj.material.textureFilter)) {
            entry.albedoAlphaBlend = tex->UsesAlphaBlending();
        }
    }
    if (obj.useOverlay && !obj.overlayTexturePath.empty()) {
        if (Texture* tex = renderer.getTexture(obj.overlayTexturePath, obj.material.textureFilter)) {
            entry.overlayAlphaBlend = tex->UsesAlphaBlending();
        }
    }
    entry.alphaMaterialVersion = entry.materialVersion;
    // Read after the lookups: a lookup that loaded the texture bumped the generation.
    entry.alphaTextureGeneration = renderer.textureCacheGeneration;
    return entry.albedoAlphaBlend;
}

bool Renderer::OptimizationState::albedoNeedsShadowAlpha(Renderer& renderer, const SceneObject& obj) {
    Texture* albedo = obj.albedoTexturePath.empty() ? renderer.texture1
        : renderer.getTexture(obj.albedoTexturePath, obj.material.textureFilter);
    return albedo && (albedo->HasBinaryAlpha() || albedo->UsesAlphaBlending());
}

bool Renderer::OptimizationState::shadowNeedsAlphaSampling(Renderer& renderer, uint32_t objectIndex,
                                                           const SceneObject& obj) {
    // Inputs that are not part of the cached material record are checked fresh; they are
    // plain field reads.
    if (!obj.opacityMapPath.empty() || obj.runtimeHasAlbedoTextureOverride ||
        obj.material.alpha < 0.999f) {
        return true;
    }
    if (objectIndex >= cache.size()) return albedoNeedsShadowAlpha(renderer, obj);
    RenderOpt::CachedRenderable& entry = cache[objectIndex];
    if (entry.objectId != obj.id || !entry.materialValid) return albedoNeedsShadowAlpha(renderer, obj);
    if (entry.shadowAlphaMaterialVersion == entry.materialVersion &&
        entry.shadowAlphaTextureGeneration == renderer.textureCacheGeneration) {
        return entry.shadowNeedsAlpha;
    }
    entry.shadowNeedsAlpha = albedoNeedsShadowAlpha(renderer, obj);
    entry.shadowAlphaMaterialVersion = entry.materialVersion;
    // Read after the lookup: a lookup that loaded the texture bumped the generation.
    entry.shadowAlphaTextureGeneration = renderer.textureCacheGeneration;
    return entry.shadowNeedsAlpha;
}

void Renderer::OptimizationState::refreshStaticMerge(Renderer& renderer,
                                                     const RenderableList& sceneObjects,
                                                     bool useCachedSignature) {
    if (!useCachedSignature) {
        renderer.rebuildStaticMergeBatches(sceneObjects);
        return;
    }
    if (staticMergeCheckedFrame == renderer.frameSerial) {
        return;
    }
    staticMergeCheckedFrame = renderer.frameSerial;
    // The legacy check hashes every material field and path of every candidate each
    // frame to notice edits. The cache already knows what changed, so combine its
    // versions instead, and only hand over to the legacy builder when this moves.
    uint64_t signature = 1469598103934665603ull;
    uint64_t candidates = 0;
    for (uint32_t i = 0; i < sceneObjects.size() && i < cache.size(); ++i) {
        const SceneObject& obj = sceneObjects[i];
        if (!IsStaticMergeCandidate(obj)) continue;
        if (obj.material.alpha < 0.999f) continue;
        if (obj.renderType == RenderType::Sprite && !HasDefaultSpriteUvRect(obj)) continue;
        const RenderOpt::CachedRenderable& entry = cache[i];
        if (entry.objectId != obj.id || !entry.transformValid || !entry.materialValid) {
            signature = HashCombine64(signature, ~static_cast<uint64_t>(i));
            continue;
        }
        resolveAlphaBlend(renderer, i, obj);
        if (entry.albedoAlphaBlend || entry.overlayAlphaBlend) continue;
        ++candidates;
        signature = HashCombine64(signature, static_cast<uint64_t>(static_cast<uint32_t>(obj.id)));
        signature = HashCombine64(signature, static_cast<uint64_t>(obj.meshId + 1));
        signature = HashCombine64(signature, entry.transformVersion);
        signature = HashCombine64(signature, entry.materialVersion);
        signature = HashCombine64(signature, renderer.bakeBatchKey(obj));
    }
    signature = HashCombine64(signature, candidates);
    signature = HashCombine64(signature, static_cast<uint64_t>(sceneObjects.size() < 8 ? 1u : 2u));
    if (staticMergeCacheValid && signature == staticMergeCacheSignature) {
        return;
    }
    staticMergeCacheSignature = signature;
    staticMergeCacheValid = true;
    renderer.lastStaticMergeCheckFrameSerial = std::numeric_limits<uint64_t>::max();
    renderer.rebuildStaticMergeBatches(sceneObjects);
}

bool Renderer::OptimizationState::isMultiDrawEligible(Renderer& renderer, const Pass& pass,
                                                      uint32_t objectIndex, const SceneObject& obj,
                                                      Mesh* mesh) {
    // A batch shares every uniform but the model matrix, so anything that sets a
    // per-object uniform or texture the batch cannot vary keeps drawing on its own.
    if (!mesh || mesh->isDynamic() || mesh->usesBones()) return false;
    if (obj.renderType == RenderType::Mirror) return false;
    if (obj.renderType == RenderType::Sprite && (obj.faceCamera || !HasDefaultSpriteUvRect(obj))) {
        return false;
    }
    if (IsUiCanvas3DObject(obj)) return false;
    if (!obj.vertexShaderPath.empty()) return false;
    // project shader picks its own vertex stage (wind, extra vertex streams the arena does not hold).
    if (ResolveProjectModel(obj) != ProjectModel::None) return false;
    if (obj.hasSkeletalAnimation && obj.skeletal.enabled) return false;
    if (obj.runtimeHasAlbedoTextureOverride && obj.runtimeAlbedoTextureOverrideId != 0) return false;
    if (obj.material.alpha < 0.999f) return false;
    const RenderOpt::CachedRenderable& entry = cache[objectIndex];
    if (!entry.transformValid || !entry.materialValid) return false;
    if (!obj.albedoTexturePath.empty() && resolveAlphaBlend(renderer, objectIndex, obj)) return false;
    // Reflection probes blend by distance, so every object in range gets its own intensity.
    for (const ProbeRef& probe : pass.probes) {
        const glm::vec3 delta = obj.position - probe.position;
        if (glm::dot(delta, delta) <= probe.range * probe.range) return false;
    }
    return true;
}

void Renderer::OptimizationState::updateMultiDrawMembership(Renderer& renderer, const Pass& pass,
                                                            const RenderableList& sceneObjects) {
    MultiDrawState& md = multiDraw;
    const uint32_t objectCount = static_cast<uint32_t>(sceneObjects.size());
    if (md.membershipFrame == renderer.frameSerial && md.objectSlot.size() == objectCount &&
        md.builtArenaGeneration == md.arenaGeneration) {
        return;
    }
    md.membershipFrame = renderer.frameSerial;

    md.eligible.clear();
    uint64_t signature = 1469598103934665603ull;
    for (uint32_t i = 0; i < objectCount && i < cache.size(); ++i) {
        const SceneObject& obj = sceneObjects[i];
        if (!IsObjectEnabledInHierarchy(obj) || !DrawsOwnMesh(obj)) continue;
        if (cache[i].objectId != obj.id) continue;
        Mesh* mesh = meshFor(renderer, obj);
        if (!isMultiDrawEligible(renderer, pass, i, obj, mesh)) continue;
        const RenderOpt::CachedRenderable& entry = cache[i];
        uint64_t key = HashCombine64(entry.materialKey, obj.renderType == RenderType::Sprite ? 2u : 1u);
        key = HashCombine64(key, entry.mirrored ? 2u : 1u);
        key = HashCombine64(key, renderer.bakeBatchKey(obj));
        md.eligible.emplace_back(key, i);
        signature = HashCombine64(signature, key);
        signature = HashCombine64(signature, i);
        signature = HashCombine64(signature, static_cast<uint64_t>(static_cast<uint32_t>(obj.id)));
        signature = HashCombine64(signature, mesh->getSerial());
        signature = HashCombine64(signature, static_cast<uint64_t>(static_cast<uint32_t>(obj.layer)));
    }
    signature = HashCombine64(signature, static_cast<uint64_t>(md.eligible.size()));
    if (md.membershipValid && signature == md.membershipSignature &&
        md.objectSlot.size() == objectCount && md.builtArenaGeneration == md.arenaGeneration) {
        return;
    }

    // Rebuild: equal keys form a batch, each member takes a slot, and a batch's slots are
    // contiguous so one multi-draw covers it. Only happens when membership changed.
    std::sort(md.eligible.begin(), md.eligible.end());
    for (int attempt = 0; attempt < 2; ++attempt) {
        beginArenaRegistration(false);
        md.batches.clear();
        md.slotObject.clear();
        md.slotFirst.clear();
        md.slotCount.clear();
        md.slotTemplates.clear();
        md.objectSlot.assign(objectCount, UINT32_MAX);
        for (const auto& [key, objectIndex] : md.eligible) {
            if (md.slotObject.size() >= RenderOpt::kMaxMultiDrawSlots) break;
            const SceneObject& obj = sceneObjects[objectIndex];
            GLint first = 0;
            GLsizei vertexCount = 0;
            if (!ensureArenaMesh(meshFor(renderer, obj), first, vertexCount, false)) continue;
            if (md.batches.empty() || md.batches.back().key != key) {
                MultiDrawBatch batch;
                batch.key = key;
                batch.firstSlot = static_cast<uint32_t>(md.slotObject.size());
                batch.representative = objectIndex;
                batch.shaderGroup = InternGroup(
                    shaderGroups,
                    ShaderPairHash(kMultiDrawVertPath, cache[objectIndex].paths[RenderOpt::kPathFrag]));
                md.batches.push_back(batch);
            }
            MultiDrawBatch& batch = md.batches.back();
            const uint32_t slot = static_cast<uint32_t>(md.slotObject.size());
            md.slotObject.push_back(objectIndex);
            md.slotFirst.push_back(first);
            md.slotCount.push_back(vertexCount);
            md.slotTemplates.emplace_back(static_cast<GLuint>(vertexCount), static_cast<GLuint>(first),
                                          1u << (static_cast<uint32_t>(obj.layer) & 31u), 0u);
            md.objectSlot[objectIndex] = slot;
            ++batch.slotCount;
            batch.triangles += vertexCount / 3;
        }
        if (!compactArenaIfWasteful()) break;   // emptied a wasteful arena: register again
    }

    const size_t slots = md.slotObject.size();
    md.slotVersion.assign(slots, 0u);
    md.slotMatrices.resize(slots);
    md.slotBounds.resize(slots * 2);
    md.passCommands.resize(slots);
    md.templatesDirty = true;
    const int regions = support.computeCulling ? RenderOpt::kGpuCommandRegions : 1;
    if (slots == 0 || !ensureMultiDrawCapacity(slots, regions)) {
        md.batches.clear();
        md.slotObject.clear();
        md.objectSlot.assign(objectCount, UINT32_MAX);
    }
    md.membershipSignature = signature;
    md.membershipValid = true;
    md.builtArenaGeneration = md.arenaGeneration;
}

bool Renderer::OptimizationState::prepareShadowBatch(Renderer& renderer, Pass& pass,
                                                     const RenderableList& sceneObjects) {
    OptimizationState& state = *renderer.optState;
    if (!pass.plan.multiDraw || state.multiDrawFailed) {
        return false;
    }
    collectShadowCasters(renderer, pass, sceneObjects);
    ShadowBatchState& sb = state.shadowBatch;
    MultiDrawState& md = state.multiDraw;
    const uint32_t objectCount = static_cast<uint32_t>(sceneObjects.size());
    const bool checkedThisFrame = sb.membershipFrame == renderer.frameSerial &&
                                  sb.objectSlot.size() == objectCount &&
                                  sb.builtArenaGeneration == md.arenaGeneration;
    // they never join the depth-only batch. The predicate is cached per material version
    // and texture generation instead of costing a texture lookup per caster per frame.
    const auto excludedFromShadowBatch = [&](uint32_t objectIndex) {
        const SceneObject& obj = sceneObjects[objectIndex];
        return ResolveProjectModel(obj) != ProjectModel::None ||
               state.shadowNeedsAlphaSampling(renderer, objectIndex, obj);
    };
    if (!checkedThisFrame) {
        sb.membershipFrame = renderer.frameSerial;
        // Opaque static casters share the depth-only batch, including opaque textures.
        // The signature walks exactly the members, so a caster gaining a cutout texture,
        // an opacity map, translucency or a project shader shading model drops out and re-forms it.
        uint64_t signature = 1469598103934665603ull;
        for (const auto& caster : pass.shadowCasters) {
            if (caster.second->isDynamic() || caster.second->usesBones()) continue;
            if (excludedFromShadowBatch(caster.first)) continue;
            signature = HashCombine64(signature, caster.first);
            signature = HashCombine64(signature,
                                      static_cast<uint64_t>(static_cast<uint32_t>(sceneObjects[caster.first].id)));
            signature = HashCombine64(signature, caster.second->getSerial());
        }
        signature = HashCombine64(signature, static_cast<uint64_t>(pass.shadowCasters.size()));
        if (!sb.membershipValid || signature != sb.membershipSignature ||
            sb.objectSlot.size() != objectCount || sb.builtArenaGeneration != md.arenaGeneration) {
            for (int attempt = 0; attempt < 2; ++attempt) {
                state.beginArenaRegistration(true);
                sb.slotObject.clear();
                sb.slotFirst.clear();
                sb.slotCount.clear();
                sb.objectSlot.assign(objectCount, UINT32_MAX);
                for (const auto& caster : pass.shadowCasters) {
                    if (caster.second->isDynamic() || caster.second->usesBones()) continue;
                    if (excludedFromShadowBatch(caster.first)) continue;
                    if (sb.slotObject.size() >= RenderOpt::kMaxMultiDrawSlots) break;
                    GLint first = 0;
                    GLsizei vertexCount = 0;
                    if (!state.ensureArenaMesh(caster.second, first, vertexCount, true)) continue;
                    sb.objectSlot[caster.first] = static_cast<uint32_t>(sb.slotObject.size());
                    sb.slotObject.push_back(caster.first);
                    sb.slotFirst.push_back(first);
                    sb.slotCount.push_back(vertexCount);
                }
                if (!state.compactArenaIfWasteful()) break;
            }
            const size_t slots = sb.slotObject.size();
            sb.slotVersion.assign(slots, 0u);
            sb.slotMatrices.resize(slots);
            sb.commands.resize(slots);
            if (slots == 0 || !state.ensureShadowBatchCapacity(slots)) {
                sb.slotObject.clear();
                sb.objectSlot.assign(objectCount, UINT32_MAX);
            }
            sb.membershipSignature = signature;
            sb.membershipValid = true;
            sb.builtArenaGeneration = md.arenaGeneration;
        }
    }
    if (sb.slotObject.empty()) {
        return false;
    }
    state.uploadShadowSlots();
    return true;
}

Renderer::OptimizationState::Pass* Renderer::OptimizationState::beginPass(
    Renderer& renderer, const Camera& camera, const RenderableList& sceneObjects,
    const glm::mat4& view, const glm::mat4& proj, const std::array<glm::vec4, 6>& planes,
    int width, int height, float farPlane, bool drawMirrorObjects) {
    const RenderOptimizationSettings& settings = renderer.optimizationSettings;
    const bool anyEnabled = settings.cpuFrustumCulling || settings.multiDrawIndirect ||
                            settings.gpuDrivenCulling || settings.lodOptimization ||
                            settings.hiZOcclusionCulling || settings.materialSorting ||
                            settings.staticObjectCaching;
    if (!anyEnabled) {
        return nullptr;
    }
    if (!renderer.optState) {
        renderer.optState = std::make_unique<OptimizationState>();
    }
    OptimizationState& state = *renderer.optState;
    if (state.passDepth >= static_cast<int>(state.passes.size())) {
        return nullptr;
    }
    if (!state.supportQueried) {
        state.support = querySupport();
        state.supportQueried = true;
    }
    if (renderer.frameSerial >= state.readbackPollFrame + 4) {
        state.readbackPollFrame = renderer.frameSerial;
        state.pollReadbacks();
    }

    int candidateCount = 0;
    if (settings.strategy == RenderOptimizationStrategy::Automatic) {
        for (const SceneObject& obj : sceneObjects) {
            if (IsObjectEnabledInHierarchy(obj) && DrawsOwnMesh(obj)) ++candidateCount;
        }
    }
    const PassPlan plan = state.resolvePlan(settings, state.support, candidateCount,
                                            renderer.reflectionCapturePass);
    if (!plan.active) {
        return nullptr;
    }

    Pass& pass = state.passes[static_cast<size_t>(state.passDepth++)];
    pass.plan = plan;
    pass.frameSerial = renderer.frameSerial;
    pass.view = view;
    pass.proj = proj;
    pass.planes = planes;
    pass.cameraPosition = camera.position;
    pass.cameraForward = -glm::vec3(view[0][2], view[1][2], view[2][2]);
    pass.viewDepthRow = -glm::vec4(view[0][2], view[1][2], view[2][2], view[3][2]);
    pass.perspective = std::abs(proj[3][3]) < 0.5f;
    pass.lodPxPerUnit = 0.5f * std::max(std::abs(proj[0][0]) * static_cast<float>(width),
                                        std::abs(proj[1][1]) * static_cast<float>(height));
    pass.farPlane = farPlane;
    pass.width = width;
    pass.height = height;
    pass.cullingMask = camera.cullingMask;
    pass.drawMirrorObjects = drawMirrorObjects;
    pass.reflectionCapture = renderer.reflectionCapturePass;
    pass.multiview = renderer.stereoState && renderer.stereoState->rendering && !renderer.reflectionCapturePass;
    pass.depthTexture = renderer.reflectionCapturePass ? 0 : renderer.sceneDepthTextureForPass;
    pass.shadowCastersBuilt = false;
    pass.gpuCommandRegion = -1;
    pass.multiDrawUsed = false;
    pass.multiDrawCpuCullMs = 0.0f;
    {
        MODU_PROFILE_SCOPE("Renderer::BuildRenderQueue", ProfilerSampleCategory::RenderDetail);
        state.refreshTransforms(sceneObjects, camera, !plan.staticCache);
    }
    return &pass;
}

void Renderer::OptimizationState::collectShadowCasters(Renderer& renderer, Pass& pass,
                                                       const RenderableList& sceneObjects) {
    if (pass.shadowCastersBuilt) {
        return;
    }
    pass.shadowCastersBuilt = true;
    pass.shadowCasters.clear();
    // The shadow loops' own filters, applied once per pass instead of per light and face.
    for (uint32_t i = 0; i < sceneObjects.size(); ++i) {
        const SceneObject& obj = sceneObjects[i];
        if (!IsObjectEnabledInHierarchy(obj) || !DrawsOwnMesh(obj)) continue;
        if (obj.renderType == RenderType::Mirror || obj.renderType == RenderType::Sprite) continue;
        if (IsUiCanvas3DObject(obj)) continue;
        if (obj.hasSkeletalAnimation && obj.skeletal.enabled) continue;
        Mesh* mesh = meshFor(renderer, obj);
        if (!mesh) continue;
        pass.shadowCasters.emplace_back(i, mesh);
    }
}

void Renderer::OptimizationState::buildQueue(Renderer& renderer, Pass& pass,
                                             const RenderableList& sceneObjects,
                                             RenderStats& passStats) {
    using Clock = std::chrono::steady_clock;
    OptimizationState& state = *renderer.optState;
    const PassPlan& plan = pass.plan;
    const RenderOptimizationSettings& settings = renderer.optimizationSettings;
    MultiDrawState& md = state.multiDraw;
    const auto queueStart = Clock::now();

    pass.candidates.clear();
    pass.opaque.clear();
    pass.transparent.clear();
    pass.items.clear();
    pass.shaders.clear();
    pass.probes.clear();

    // Batches are chosen by layer on the GPU, which cannot tell 2.5D objects apart.
    bool multiDrawPlanned = plan.multiDraw && !renderer.texelSplatIsolating;
    {
        MODU_PROFILE_SCOPE("Renderer::BuildRenderQueue", ProfilerSampleCategory::RenderDetail);
        state.refreshMaterials(sceneObjects, renderer.frameSerial, !plan.staticCache);
        if (!renderer.reflectionCastTargets.empty()) {
            for (const SceneObject& probeObj : sceneObjects) {
                if (!IsObjectEnabledInHierarchy(probeObj) || !probeObj.hasReflectionCast ||
                    !probeObj.reflectionCast.enabled) {
                    continue;
                }
                auto target = renderer.reflectionCastTargets.find(probeObj.id);
                if (target == renderer.reflectionCastTargets.end() || target->second.cube == 0 ||
                    !target->second.hasCapture) {
                    continue;
                }
                ProbeRef probe;
                probe.position = probeObj.position;
                probe.range = std::max(0.01f, probeObj.reflectionCast.blendDistance);
                probe.intensity = probeObj.reflectionCast.intensity;
                probe.cube = target->second.cube;
                pass.probes.push_back(probe);
            }
        }
        if (multiDrawPlanned) {
            // Batches need their own vertex stage. If it does not build, draw everything one
            // at a time rather than put every batched object at one object's matrix.
            Shader* batchProgram = renderer.getShader(kMultiDrawVertPath, renderer.defaultFragPath);
            if (!batchProgram || batchProgram == renderer.defaultShader || batchProgram->ID == 0) {
                if (!state.multiDrawFailed) {
                    std::cerr << "[Renderer] " << kMultiDrawVertPath
                              << " did not build; multi-draw batching is off.\n";
                }
                state.multiDrawFailed = true;
                state.multiDrawFailure =
                    "Resources/Shaders/vert_mdi.glsl did not build, so objects draw one at a "
                    "time. The log has the compiler error.";
                multiDrawPlanned = false;
            }
        }
        if (multiDrawPlanned) {
            state.updateMultiDrawMembership(renderer, pass, sceneObjects);
        } else {
            state.refreshStaticMerge(renderer, sceneObjects, plan.staticCache);
        }
    }

    const bool cullingMaskAllowsAll = (pass.cullingMask == 0xFFFFFFFFu) &&
                                      renderer.texelSplatPass == TexelSplatPass::None;
    const bool multiDrawActive = multiDrawPlanned && !md.batches.empty() &&
                                 md.objectSlot.size() == sceneObjects.size();
    const bool useStaticMerge = !multiDrawPlanned;
    const bool skipStaticSources = useStaticMerge && cullingMaskAllowsAll &&
                                   !renderer.staticMergeSourceIds.empty();
    const bool gpuCulling = multiDrawActive && plan.gpuCulling && state.ensureComputePrograms();
    const float lodMinPx = settings.lodMinScreenSizePx;
    int submitted = 0;
    int culled = 0;
    int lodCulled = 0;
    int batchedVisible = 0;
    int indirectCommands = 0;
    long long batchedTriangles = 0;

    // False when the object is rejected, counting why.
    const auto passesCulling = [&](const RenderOpt::CullBounds& b) {
        if (!b.hasBounds) {
            return true;   // unknown extent: always drawn, as the legacy path does
        }
        if (plan.cpuCulling &&
            (!RenderOpt::SphereInsidePlanes(pass.planes, b.center, b.radius) ||
             !RenderOpt::AabbInsidePlanes(pass.planes, b.center, b.extents))) {
            ++culled;
            return false;
        }
        if (plan.lod && !RenderOpt::PassesLodScreenSize(pass.viewDepthRow, pass.perspective,
                                                        pass.lodPxPerUnit, lodMinPx, b.center,
                                                        b.radius)) {
            ++lodCulled;
            return false;
        }
        return true;
    };
    const auto layerVisible = [&](const SceneObject& obj) {
        return (cullingMaskAllowsAll ||
                (pass.cullingMask & (1u << (static_cast<uint32_t>(obj.layer) & 31u))) != 0u) &&
               renderer.texelSplatAllowsObject(obj);
    };

    const auto cullStart = Clock::now();
    {
        MODU_PROFILE_SCOPE("Renderer::FrustumCulling", ProfilerSampleCategory::RenderDetail);
        const uint32_t objectCount = static_cast<uint32_t>(sceneObjects.size());
        for (uint32_t i = 0; i < objectCount; ++i) {
            const SceneObject& obj = sceneObjects[i];
            if (!IsObjectEnabledInHierarchy(obj)) continue;
            if (!layerVisible(obj)) continue;
            if (obj.hasRenderer && obj.renderType == RenderType::Mirror &&
                (!pass.drawMirrorObjects || obj.id == renderer.mirrorPassSkipId)) continue;
            if (!DrawsOwnMesh(obj)) continue;
            if (multiDrawActive && md.objectSlot[i] != UINT32_MAX) continue;   // its batch draws it
            RenderOpt::CachedRenderable& entry = state.cache[i];
            if (skipStaticSources) {
                if (entry.staticMergeFlagGeneration != state.staticMergeGeneration) {
                    entry.staticMergeSource = renderer.staticMergeSourceIds.count(obj.id) != 0;
                    entry.staticMergeFlagGeneration = state.staticMergeGeneration;
                }
                if (entry.staticMergeSource) continue;
            }
            if (!meshFor(renderer, obj)) continue;
            ++submitted;
            if (!passesCulling(state.bounds[i])) continue;
            pass.candidates.push_back(i);
        }

        if (multiDrawActive && !gpuCulling) {
            // CPU culling for batched objects: each batch's visible commands are packed at
            // the start of its slot range, so the batch draws exactly its visible count.
            const auto batchedStart = Clock::now();
            for (MultiDrawBatch& batch : md.batches) {
                batch.visibleCount = 0;
                const uint32_t endSlot = batch.firstSlot + batch.slotCount;
                for (uint32_t slot = batch.firstSlot; slot < endSlot; ++slot) {
                    const uint32_t objectIndex = md.slotObject[slot];
                    if (!layerVisible(sceneObjects[objectIndex])) continue;
                    ++submitted;
                    if (!passesCulling(state.bounds[objectIndex])) continue;
                    RenderOpt::DrawArraysIndirectCommand& command =
                        md.passCommands[batch.firstSlot + batch.visibleCount++];
                    command.count = static_cast<GLuint>(md.slotCount[slot]);
                    command.instanceCount = 1;
                    command.first = static_cast<GLuint>(md.slotFirst[slot]);
                    command.baseInstance = slot;
                    ++batchedVisible;
                    batchedTriangles += md.slotCount[slot] / 3;
                }
                indirectCommands += static_cast<int>(batch.visibleCount);
            }
            pass.multiDrawCpuCullMs = MillisecondsSince(batchedStart);
        } else if (gpuCulling) {
            for (const MultiDrawBatch& batch : md.batches) {
                submitted += static_cast<int>(batch.slotCount);
                indirectCommands += static_cast<int>(batch.slotCount);
                batchedTriangles += batch.triangles;   // an upper bound: the GPU decides
            }
        }
    }
    passStats.cpuCullingMs += MillisecondsSince(cullStart);

    if (multiDrawActive) {
        MODU_PROFILE_SCOPE("Renderer::IndirectCommandGeneration", ProfilerSampleCategory::RenderDetail);
        state.uploadMultiDrawSlots();
        if (!gpuCulling) {
            state.uploadPassCommands();
        }
    }

    uint32_t order = 0;
    {
        MODU_PROFILE_SCOPE("Renderer::BuildRenderQueue", ProfilerSampleCategory::RenderDetail);
        for (uint32_t objectIndex : pass.candidates) {
            const SceneObject& obj = sceneObjects[objectIndex];
            const RenderOpt::CachedRenderable& entry = state.cache[objectIndex];
            const RenderOpt::CullBounds& b = state.bounds[objectIndex];
            const bool isCanvas = IsUiCanvas3DObject(obj);
            const ProjectModel projectModel = ResolveProjectModel(obj);
            bool requiresBlending = (projectModel == ProjectModel::None && obj.material.alpha < 0.999f) || isCanvas;
            if (!requiresBlending && projectModel == ProjectModel::None && !obj.albedoTexturePath.empty()) {
                requiresBlending = state.resolveAlphaBlend(renderer, objectIndex, obj);
            }
            const glm::vec3 depthCenter = b.hasBounds ? b.center : obj.position;
            const float cameraDepth = FiniteOr(-(pass.view * glm::vec4(depthCenter, 1.0f)).z, 0.0f);
            if (!requiresBlending) {
                OpaqueEntry opaque;
                opaque.ref = objectIndex;
                opaque.order = order++;
                if (plan.sorting) {
                    const bool doubleSided = obj.renderType == RenderType::Sprite ||
                                             obj.renderType == RenderType::Mirror ||
                                             ProfileTwoSided(projectModel);
                    const bool gpuSkinned = obj.hasSkeletalAnimation && obj.skeletal.enabled &&
                                            obj.skeletal.useGpuSkinning;
                    const uint32_t stateBits = (doubleSided ? 1u : 0u) | (entry.mirrored ? 2u : 0u) |
                                               (gpuSkinned ? 4u : 0u);
                    opaque.key = OpaqueSortKey(entry.shaderGroup, entry.textureGroup,
                                               entry.materialKey, stateBits, cameraDepth,
                                               pass.farPlane);
                }
                pass.opaque.push_back(opaque);
            } else {
                TransparentEntry transparent;
                transparent.cameraDepth = cameraDepth;
                const glm::vec3 toCamera = depthCenter - pass.cameraPosition;
                transparent.cameraDistanceSq = FiniteOr(glm::dot(toCamera, toCamera), 0.0f);
                transparent.objectId = obj.id;
                transparent.ref = objectIndex;
                transparent.isUiCanvas3D = isCanvas;
                transparent.uiSortingOrder = isCanvas ? obj.ui.sortingOrder : 0;
                transparent.order = order++;
                pass.transparent.push_back(transparent);
            }
        }

        if (useStaticMerge && cullingMaskAllowsAll) {
            for (uint32_t k = 0; k < renderer.staticMergeBatches.size(); ++k) {
                const StaticMergeBatch& batch = renderer.staticMergeBatches[k];
                if (!batch.mesh) continue;
                if (plan.cpuCulling && batch.boundsRadius > 0.0f &&
                    !RenderOpt::SphereInsidePlanes(pass.planes, batch.boundsCenter, batch.boundsRadius)) {
                    continue;
                }
                bool requiresBlending = batch.material.alpha < 0.999f;
                if (!requiresBlending && !batch.albedoTexturePath.empty()) {
                    if (Texture* tex = renderer.getTexture(batch.albedoTexturePath,
                                                           batch.material.textureFilter)) {
                        requiresBlending = tex->UsesAlphaBlending();
                    }
                }
                const float cameraDepth =
                    FiniteOr(-(pass.view * glm::vec4(batch.boundsCenter, 1.0f)).z, 0.0f);
                if (!requiresBlending) {
                    OpaqueEntry opaque;
                    opaque.ref = kRefStaticBatch | k;
                    opaque.order = order++;
                    if (plan.sorting) {
                        const std::string* texturePaths[10] = {
                            &batch.albedoTexturePath, &batch.overlayTexturePath, &batch.normalMapPath,
                            &batch.metallicRoughnessMapPath, &batch.metallicMapPath,
                            &batch.roughnessMapPath, &batch.opacityMapPath, &batch.emissiveMapPath,
                            &batch.occlusionMapPath, &batch.heightMapPath};
                        const uint32_t shaderGroup =
                            InternGroup(state.shaderGroups, ShaderPairHash(batch.vertPath, batch.fragPath));
                        const uint32_t textureGroup = InternGroup(
                            state.textureGroups,
                            TextureSetHash(texturePaths, 10, batch.material.textureFilter, batch.useOverlay));
                        opaque.key = OpaqueSortKey(shaderGroup, textureGroup, 0,
                                                   batch.doubleSided ? 1u : 0u, cameraDepth,
                                                   pass.farPlane);
                    }
                    pass.opaque.push_back(opaque);
                } else {
                    TransparentEntry transparent;
                    transparent.cameraDepth = cameraDepth;
                    const glm::vec3 toCamera = batch.boundsCenter - pass.cameraPosition;
                    transparent.cameraDistanceSq = FiniteOr(glm::dot(toCamera, toCamera), 0.0f);
                    transparent.objectId = -1;
                    transparent.ref = kRefStaticBatch | k;
                    transparent.order = order++;
                    pass.transparent.push_back(transparent);
                }
            }
        }

        if (multiDrawActive) {
            for (uint32_t k = 0; k < md.batches.size(); ++k) {
                const MultiDrawBatch& batch = md.batches[k];
                if (gpuCulling ? batch.slotCount == 0 : batch.visibleCount == 0) continue;
                OpaqueEntry opaque;
                opaque.ref = kRefMultiDraw | k;
                opaque.order = order++;
                if (plan.sorting) {
                    const RenderOpt::CachedRenderable& representative = state.cache[batch.representative];
                    const bool sprite = sceneObjects[batch.representative].renderType == RenderType::Sprite;
                    opaque.key = OpaqueSortKey(batch.shaderGroup, representative.textureGroup,
                                               representative.materialKey,
                                               (sprite ? 1u : 0u) | (representative.mirrored ? 2u : 0u) | 8u,
                                               0.0f, pass.farPlane);
                }
                pass.opaque.push_back(opaque);
            }
        }
    }

    const auto sortStart = Clock::now();
    {
        MODU_PROFILE_SCOPE("Renderer::MaterialSorting", ProfilerSampleCategory::RenderDetail);
        if (plan.sorting && pass.opaque.size() > 1 && pass.opaque.size() < 256) {
            std::sort(pass.opaque.begin(), pass.opaque.end(),
                      [](const OpaqueEntry& a, const OpaqueEntry& b) {
                          if (a.key != b.key) return a.key < b.key;
                          return a.order < b.order;
                      });
        } else if (plan.sorting && pass.opaque.size() > 1) {
            // Entries arrive in gather order, so the stable radix sort ties the same way
            // the comparison sort above does, in a few linear passes instead.
            RenderOpt::RadixSortByKey(pass.opaque, pass.opaqueScratch);
        }
        // Transparent order is about correctness, so it ignores the sorting setting: back
        // to front exactly as the legacy path does (its stable sort ties on gather order).
        if (pass.transparent.size() > 1) {
            std::sort(pass.transparent.begin(), pass.transparent.end(),
                      [](const TransparentEntry& a, const TransparentEntry& b) {
                          if (a.cameraDepth != b.cameraDepth) return a.cameraDepth > b.cameraDepth;
                          if (a.cameraDistanceSq != b.cameraDistanceSq) {
                              return a.cameraDistanceSq > b.cameraDistanceSq;
                          }
                          if (a.objectId != b.objectId) return a.objectId < b.objectId;
                          return a.order < b.order;
                      });
            // 3D UI canvases then reorder among the slots they occupy by sorting order.
            pass.canvasPositions.clear();
            pass.canvasEntries.clear();
            for (uint32_t k = 0; k < pass.transparent.size(); ++k) {
                if (!pass.transparent[k].isUiCanvas3D) continue;
                pass.canvasPositions.push_back(k);
                pass.canvasEntries.push_back(pass.transparent[k]);
                pass.canvasEntries.back().order = static_cast<uint32_t>(pass.canvasEntries.size() - 1);
            }
            if (pass.canvasEntries.size() > 1) {
                std::sort(pass.canvasEntries.begin(), pass.canvasEntries.end(),
                          [](const TransparentEntry& a, const TransparentEntry& b) {
                              if (a.uiSortingOrder != b.uiSortingOrder) {
                                  return a.uiSortingOrder < b.uiSortingOrder;
                              }
                              return a.order < b.order;
                          });
                for (size_t k = 0; k < pass.canvasPositions.size(); ++k) {
                    pass.transparent[pass.canvasPositions[k]] = pass.canvasEntries[k];
                }
            }
        }
    }
    passStats.sortingMs += MillisecondsSince(sortStart);

    {
        MODU_PROFILE_SCOPE("Renderer::BuildRenderQueue", ProfilerSampleCategory::RenderDetail);
        // Mirrors the legacy gather field for field, so the draw loop cannot tell the paths
        // apart except by what was culled and the order.
        const auto fillObjectItem = [&](SceneRenderItem& item, uint32_t objectIndex) {
            const SceneObject& obj = sceneObjects[objectIndex];
            const RenderOpt::CullBounds& b = state.bounds[objectIndex];
            item.obj = &obj;
            item.mesh = meshFor(renderer, obj);
            item.model = state.cache[objectIndex].model;
            item.sortCenter = obj.position;
            item.depthSortCenter = b.hasBounds ? b.center : obj.position;
            item.vertPath = &obj.vertexShaderPath;
            item.fragPath = &obj.fragmentShaderPath;
            item.material = obj.material;
            item.materialPath = &obj.materialPath;
            item.albedoTexturePath = &obj.albedoTexturePath;
            item.overlayTexturePath = &obj.overlayTexturePath;
            item.normalMapPath = &obj.normalMapPath;
            item.metallicRoughnessMapPath = &obj.metallicRoughnessMapPath;
            item.metallicMapPath = &obj.metallicMapPath;
            item.roughnessMapPath = &obj.roughnessMapPath;
            item.opacityMapPath = &obj.opacityMapPath;
            item.emissiveMapPath = &obj.emissiveMapPath;
            item.occlusionMapPath = &obj.occlusionMapPath;
            item.heightMapPath = &obj.heightMapPath;
            item.useOverlay = obj.useOverlay;
            item.boneLimit = obj.skeletal.maxBones;
            item.availableBones = static_cast<int>(obj.skeletal.finalMatrices.size());
            const bool needsFallback = obj.hasSkeletalAnimation && obj.skeletal.enabled &&
                                       obj.skeletal.allowCpuFallback &&
                                       item.boneLimit > 0 && item.availableBones > item.boneLimit;
            item.wantsGpuSkinning = obj.hasSkeletalAnimation && obj.skeletal.enabled &&
                                    obj.skeletal.useGpuSkinning && !needsFallback;
            if (item.wantsGpuSkinning && item.vertPath->empty()) {
                item.vertPath = &renderer.skinnedVertPath;
            }
            // The legacy gather does the same; keep both in step.
            const ProjectModel projectModel = ResolveProjectModel(obj);
            if (projectModel != ProjectModel::None) {
                const ProjectPrograms& projectPrograms = GetProjectPrograms(projectModel);
                item.vertPath = &projectPrograms.vert;
                item.fragPath = &projectPrograms.frag;
                item.projectModel = static_cast<uint8_t>(projectModel);
            }
            item.isUiCanvas3D = IsUiCanvas3DObject(obj);
            item.uiSortingOrder = item.isUiCanvas3D ? obj.ui.sortingOrder : 0;
            item.unlit = obj.renderType == RenderType::Mirror || obj.renderType == RenderType::Sprite ||
                         item.isUiCanvas3D;
            item.doubleSided = obj.renderType == RenderType::Sprite || obj.renderType == RenderType::Mirror ||
                               ProfileTwoSided(projectModel);
            const glm::vec3 viewSpaceCenter = glm::vec3(pass.view * glm::vec4(item.depthSortCenter, 1.0f));
            item.cameraDepth = -viewSpaceCenter.z;
            const glm::vec3 toCamera = item.depthSortCenter - pass.cameraPosition;
            item.cameraDistanceSq = glm::dot(toCamera, toCamera);
        };
        const auto emit = [&](uint32_t ref, bool opaque) {
            pass.items.emplace_back();
            SceneRenderItem& item = pass.items.back();
            if (ref & kRefStaticBatch) {
                const StaticMergeBatch& batch = renderer.staticMergeBatches[ref & kRefIndexMask];
                item.staticBatch = &batch;
                item.mesh = batch.mesh.get();
                item.model = glm::mat4(1.0f);
                item.sortCenter = batch.boundsCenter;
                item.depthSortCenter = batch.boundsCenter;
                item.vertPath = &batch.vertPath;
                item.fragPath = &batch.fragPath;
                item.material = batch.material;
                item.materialPath = &batch.materialPath;
                item.albedoTexturePath = &batch.albedoTexturePath;
                item.overlayTexturePath = &batch.overlayTexturePath;
                item.normalMapPath = &batch.normalMapPath;
                item.metallicRoughnessMapPath = &batch.metallicRoughnessMapPath;
                item.metallicMapPath = &batch.metallicMapPath;
                item.roughnessMapPath = &batch.roughnessMapPath;
                item.opacityMapPath = &batch.opacityMapPath;
                item.emissiveMapPath = &batch.emissiveMapPath;
                item.occlusionMapPath = &batch.occlusionMapPath;
                item.heightMapPath = &batch.heightMapPath;
                item.useOverlay = batch.useOverlay;
                item.unlit = batch.unlit;
                item.doubleSided = batch.doubleSided;
                const glm::vec3 viewSpaceCenter = glm::vec3(pass.view * glm::vec4(item.depthSortCenter, 1.0f));
                item.cameraDepth = -viewSpaceCenter.z;
                const glm::vec3 toCamera = item.depthSortCenter - pass.cameraPosition;
                item.cameraDistanceSq = glm::dot(toCamera, toCamera);
            } else if (ref & kRefMultiDraw) {
                const uint32_t batchIndex = ref & kRefIndexMask;
                fillObjectItem(item, md.batches[batchIndex].representative);
                item.mesh = nullptr;
                item.multiDrawBatch = static_cast<int>(batchIndex);
            } else {
                fillObjectItem(item, ref);
            }
            item.requiresBlending = !opaque;
            item.sortOpaque = opaque;
        };
        pass.items.reserve(pass.opaque.size() + pass.transparent.size());
        for (const OpaqueEntry& entry : pass.opaque) {
            emit(entry.ref, true);
        }
        for (const TransparentEntry& entry : pass.transparent) {
            emit(entry.ref, false);
        }

        // Resolve each shader pair once per pass instead of building its cache key per draw,
        // and each item's reflection probe once instead of scanning the scene per draw.
        const auto resolveShader = [&](const std::string& vert, const std::string& frag) {
            for (const ShaderSlot& slot : pass.shaders) {
                if (*slot.vert == vert && *slot.frag == frag) return slot.shader;
            }
            Shader* shader = renderer.getShader(vert, frag);
            pass.shaders.push_back({&vert, &frag, shader});
            return shader;
        };
        for (SceneRenderItem& item : pass.items) {
            const std::string& frag = item.fragPath ? *item.fragPath : kEmptyRenderPath;
            if (item.multiDrawBatch >= 0) {
                Shader* shader = resolveShader(kMultiDrawVertPath, frag);
                // A material shader that fails to build falls back to the default program,
                // whose vertex stage reads the per-draw model uniform. Keep the batch vertex
                // stage and fall back only the fragment half.
                if (shader == renderer.defaultShader) {
                    shader = resolveShader(kMultiDrawVertPath, renderer.defaultFragPath);
                }
                item.shader = shader;
            } else {
                item.shader = resolveShader(item.vertPath ? *item.vertPath : kEmptyRenderPath, frag);
            }
            item.reflectionResolved = true;
            item.reflectionCube = 0;
            item.reflectionIntensity = 0.0f;
            float bestDistSq = std::numeric_limits<float>::max();
            for (const ProbeRef& probe : pass.probes) {
                const glm::vec3 delta = item.sortCenter - probe.position;
                const float distSq = glm::dot(delta, delta);
                if (distSq > probe.range * probe.range || distSq >= bestDistSq) continue;
                bestDistSq = distSq;
                item.reflectionCube = probe.cube;
                const float distance = std::sqrt(std::max(0.0f, distSq));
                item.reflectionIntensity =
                    probe.intensity * glm::clamp(1.0f - distance / probe.range, 0.0f, 1.0f);
            }
        }
    }

    if (gpuCulling) {
        MODU_PROFILE_SCOPE("Renderer::GPUCulling", ProfilerSampleCategory::RenderDetail);
        pass.gpuCommandRegion = state.dispatchGpuCulling(pass, settings, plan.hiZ, renderer.activeStats);
        if (pass.gpuCommandRegion < 0) {
            // The dispatch could not run; draw every batched object rather than none.
            for (MultiDrawBatch& batch : md.batches) {
                batch.visibleCount = batch.slotCount;
                for (uint32_t slot = batch.firstSlot; slot < batch.firstSlot + batch.slotCount; ++slot) {
                    RenderOpt::DrawArraysIndirectCommand& command = md.passCommands[slot];
                    command.count = static_cast<GLuint>(md.slotCount[slot]);
                    command.instanceCount = 1;
                    command.first = static_cast<GLuint>(md.slotFirst[slot]);
                    command.baseInstance = slot;
                }
            }
            state.uploadPassCommands();
        }
    }

    pass.multiDrawUsed = multiDrawActive;
    passStats.objectsSubmitted += submitted;
    passStats.objectsCulled += culled;
    passStats.objectsLodCulled += lodCulled;
    passStats.visibleRenderables += static_cast<int>(pass.candidates.size()) + batchedVisible;
    passStats.triangles += batchedTriangles;
    passStats.indirectDrawCommands += indirectCommands;
    if (multiDrawActive) {
        passStats.mdiObjects += static_cast<int>(md.slotObject.size());
        passStats.mdiBatches += static_cast<int>(md.batches.size());
    }
    passStats.queueBuildMs += MillisecondsSince(queueStart);
}

void Renderer::OptimizationState::finishPass(Renderer& renderer, Pass& pass, RenderStats& passStats) {
    OptimizationState& state = *renderer.optState;
    const PassPlan& plan = pass.plan;
    // Next frame's Hi-Z test reads this frame's finished depth.
    if (plan.hiZ && pass.depthTexture != 0 && !pass.reflectionCapture && state.ensureComputePrograms()) {
        MODU_PROFILE_SCOPE("Renderer::GPUCulling", ProfilerSampleCategory::RenderDetail);
        state.buildHiZ(pass);
    }
    const GpuResult gpu = state.latestGpuResult(renderer.activeStats);
    if (pass.gpuCommandRegion >= 0) {
        passStats.gpuCullingMs = gpu.ms;
        passStats.gpuVisible = gpu.visible;
    }
    uint32_t features = 0;
    if (plan.cpuCulling) features |= kRenderOptCpuCulling;
    if (plan.staticCache) features |= kRenderOptStaticCache;
    if (plan.sorting) features |= kRenderOptSorting;
    if (plan.lod) features |= kRenderOptLod;
    if (pass.multiDrawUsed) features |= kRenderOptMultiDraw;
    if (pass.gpuCommandRegion >= 0) features |= kRenderOptGpuCulling;
    if (pass.gpuCommandRegion >= 0 && plan.hiZ) features |= kRenderOptHiZ;
    passStats.optimizationFeatures = features;
    passStats.optimizationAutomatic = plan.automatic;
    state.notePassCosts(plan, passStats.mdiObjects, passStats.mdiBatches, pass.multiDrawCpuCullMs,
                        pass.gpuCommandRegion >= 0 ? gpu.ms : -1.0f);

    // MODULARITY_RENDER_OPT_LOG=1 prints one main view's pass every 5 s: the numbers the
    // stats overlay shows, for builds and players that have no overlay.
    static const bool logPasses = [] {
        const char* value = std::getenv("MODULARITY_RENDER_OPT_LOG");
        return value && value[0] == '1';
    }();
    static double lastLogSec[2] = {0.0, 0.0};
    const int logView = renderer.activeStats == &renderer.viewportStats ? 0
                      : renderer.activeStats == &renderer.previewStats ? 1 : -1;
    if (logPasses && logView >= 0 && !pass.reflectionCapture) {
        const double now = glfwGetTime();
        if (now - lastLogSec[logView] >= 5.0) {
            lastLogSec[logView] = now;
            std::fprintf(stderr,
                         "[RenderOpt] %s%s: features 0x%02x | submitted %d culled %d lod %d visible %d | "
                         "multi-draw %d obj %d batches %d cmds | queue %.3f ms "
                         "(cull %.3f, sort %.3f, batched cull %.3f) | gpu cull %.3f ms %d visible | "
                         "shadow maps %d drawn %d reused\n",
                         logView == 0 ? "viewport" : "preview", plan.automatic ? " (auto)" : "",
                         features, passStats.objectsSubmitted, passStats.objectsCulled,
                         passStats.objectsLodCulled, passStats.visibleRenderables,
                         passStats.mdiObjects, passStats.mdiBatches, passStats.indirectDrawCommands,
                         passStats.queueBuildMs, passStats.cpuCullingMs,
                         passStats.sortingMs, pass.multiDrawCpuCullMs, passStats.gpuCullingMs,
                         passStats.gpuVisible,
                         // Counted on the view's stats directly, so these are frame-to-date.
                         renderer.activeStats->shadowMapUpdates, renderer.activeStats->shadowMapReuses);
        }
    }

    if (RenderStats* stats = renderer.activeStats) {
        stats->objectsSubmitted += passStats.objectsSubmitted;
        stats->objectsCulled += passStats.objectsCulled;
        stats->objectsLodCulled += passStats.objectsLodCulled;
        stats->visibleRenderables += passStats.visibleRenderables;
        stats->mdiObjects += passStats.mdiObjects;
        stats->mdiBatches += passStats.mdiBatches;
        stats->indirectDrawCommands += passStats.indirectDrawCommands;
        stats->triangles += passStats.triangles;
        stats->cpuCullingMs += passStats.cpuCullingMs;
        stats->queueBuildMs += passStats.queueBuildMs;
        stats->sortingMs += passStats.sortingMs;
        stats->optimizationFeatures |= passStats.optimizationFeatures;
        stats->optimizationAutomatic = stats->optimizationAutomatic || passStats.optimizationAutomatic;
        if (pass.gpuCommandRegion >= 0) {
            stats->gpuCullingMs = passStats.gpuCullingMs;
            stats->gpuVisible = passStats.gpuVisible;
        }
    }
}

bool Renderer::texelSplatAllowsObject(const SceneObject& obj) const {
    if (texelSplatPass == TexelSplatPass::None) return true;
    return IsTexelSplatSpriteObject(obj) == (texelSplatPass == TexelSplatPass::Sprites);
}

void Renderer::renderSceneView(const Camera& camera, const std::vector<SceneObject>& sceneObjects, int width, int height, bool unbindFramebuffer, float fovDeg, float nearPlane, float farPlane, bool drawMirrorObjects, bool drawSkybox) {
    const bool stereoActive = stereoState && stereoState->rendering;
    if (camera.texelSplat.enabled && !camera.orthographic && !stereoActive && !reflectionCapturePass &&
        renderTexelSplatScene(camera, sceneObjects, width, height, unbindFramebuffer, fovDeg, nearPlane, farPlane)) {
        return;
    }
    renderSceneInternal(camera, sceneObjects, width, height, unbindFramebuffer, fovDeg, nearPlane, farPlane, drawMirrorObjects, drawSkybox);
}

namespace {
// MODULARITY_OVERDRAW_PROBE=1: counts the samples that pass the depth test during each pass's
// opaque phase (GL_SAMPLES_PASSED) and prints shaded-fragments-per-pixel every ~2 s. Read back
// a few frames late so it never stalls. Diagnostic only; desktop GL only.
struct OverdrawProbe {
    bool enabled = false;
    bool active = false;
#if !MODULARITY_OPENGL_ES
    static constexpr int kSlots = 6;
    GLuint queries[kSlots] = {};
    double pixels[kSlots] = {};
    bool pending[kSlots] = {};
    int writeSlot = 0;
#endif
    double sumRatio = 0.0;
    double sumPixels = 0.0;
    int samples = 0;
    std::chrono::steady_clock::time_point windowStart = std::chrono::steady_clock::now();
};
OverdrawProbe& overdrawProbe() {
    static OverdrawProbe probe = [] {
        OverdrawProbe p;
        const char* env = std::getenv("MODULARITY_OVERDRAW_PROBE");
        p.enabled = env && env[0] && !(env[0] == '0' && env[1] == '\0');
        return p;
    }();
    return probe;
}
void overdrawProbeBegin(int width, int height) {
#if !MODULARITY_OPENGL_ES
    OverdrawProbe& p = overdrawProbe();
    if (!p.enabled || p.active || width <= 0 || height <= 0) return;
    // Harvest finished slots first.
    for (int i = 0; i < OverdrawProbe::kSlots; ++i) {
        if (!p.pending[i]) continue;
        GLuint available = GL_FALSE;
        glGetQueryObjectuiv(p.queries[i], GL_QUERY_RESULT_AVAILABLE, &available);
        if (!available) continue;
        GLuint64 passed = 0;
        glGetQueryObjectui64v(p.queries[i], GL_QUERY_RESULT, &passed);
        p.pending[i] = false;
        p.sumRatio += static_cast<double>(passed) / std::max(1.0, p.pixels[i]);
        p.sumPixels += p.pixels[i];
        p.samples += 1;
    }
    const auto now = std::chrono::steady_clock::now();
    if (p.samples > 0 && std::chrono::duration<double>(now - p.windowStart).count() > 2.0) {
        std::fprintf(stdout, "[Overdraw] opaque shaded fragments/pixel=%.3f (avg over %d passes, %.0f px/pass)\n",
                     p.sumRatio / p.samples, p.samples, p.sumPixels / p.samples);
        std::fflush(stdout);
        p.sumRatio = p.sumPixels = 0.0;
        p.samples = 0;
        p.windowStart = now;
    }
    const int slot = p.writeSlot;
    if (p.pending[slot]) return;  // ring full: skip this pass rather than wait
    if (!p.queries[slot]) glGenQueries(1, &p.queries[slot]);
    glBeginQuery(GL_SAMPLES_PASSED, p.queries[slot]);
    p.pixels[slot] = static_cast<double>(width) * static_cast<double>(height);
    p.active = true;
#else
    (void)width; (void)height;
#endif
}
void overdrawProbeEnd() {
#if !MODULARITY_OPENGL_ES
    OverdrawProbe& p = overdrawProbe();
    if (!p.active) return;
    glEndQuery(GL_SAMPLES_PASSED);
    p.pending[p.writeSlot] = true;
    p.writeSlot = (p.writeSlot + 1) % OverdrawProbe::kSlots;
    p.active = false;
#endif
}
}  // namespace

void Renderer::renderSceneInternal(const Camera& inputCamera, const std::vector<SceneObject>& allObjects, int width, int height, bool unbindFramebuffer, float fovDeg, float nearPlane, float farPlane, bool drawMirrorObjects, bool drawSkybox) {
    farPlane = std::max(farPlane, worldFarPlane);
    Camera camera = inputCamera;
    const bool stereoPass = stereoState && stereoState->rendering && !reflectionCapturePass;
    if (!defaultShader || width <= 0 || height <= 0) return;
    const RenderableList sceneObjects = renderables(allObjects);

    if (skybox) {
        glm::vec3 sunDirection(0.0f, 1.0f, 0.0f);
        const bool haveDirectionalLight = MainDirectionalSunDirection(allObjects, sunDirection);
        skybox->setDirectionalLight(sunDirection, haveDirectionalLight);
    }
    if (camera.orthographic && camera.orthoSize <= 0.0f) {
        glViewport(0, 0, width, height);
        glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        if (unbindFramebuffer) {
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
        }
        return;
    }
    // Baked GI: (re)load the scene's bake when its path changes, then decide once per pass
    // whether surfaces sample it. Capture passes use it too so reflections contain the bake.
    if (skybox) ensureBakedGI(skybox->getSettings());
    const bool bakedGiPass = skybox != nullptr && bakedGIActive(skybox->getSettings());
    if (!reflectionCapturePass) {
        updateSkyboxReflectionTarget();
        updateReflectionCastTargets(allObjects, nearPlane, farPlane);
    }

    struct LightUniform {
        int type = 0; // 0 dir,1 point,2 spot,3 area
        int sourceId = -1;
        glm::vec3 dir = glm::vec3(0.0f, -1.0f, 0.0f);
        glm::vec3 pos = glm::vec3(0.0f);
        glm::vec3 color = glm::vec3(1.0f);
        float intensity = 1.0f;
        float range = 10.0f;
        float inner = glm::cos(glm::radians(15.0f));
        float outer = glm::cos(glm::radians(25.0f));
        glm::vec2 areaSize = glm::vec2(1.0f); // width/height for area lights
        float areaFade = 0.0f; // 0 sharp, 1 fully softened
        bool castShadows = false;
        bool volumetric = true;
        int shadowKind = 0; // 0 off, 1 cube, 2 directional
        int shadowMode = 0; // 0 off, 1 hard, 2 soft
        float shadowBias = 0.02f;
        float shadowSoftness = 0.04f;
        float shadowFar = 10.0f;
        int shadowResolution = 512;
        int shadowMapIndex = -1;
        glm::mat4 shadowMatrix = glm::mat4(1.0f);
        // (opacity, outside opacity, min distance, max distance), (fade in, fade out).
        glm::vec4 shadowOpacity = glm::vec4(1.0f, 1.0f, 0.0f, 0.0f);
        glm::vec2 shadowOpacityFade = glm::vec2(0.0f);
    };
    // Directional lights never set this: the distance is measured from the
    // light's position, which a directional light doesn't have.
    auto applyShadowOpacity = [](LightUniform& l, const LightComponent& light) {
        const float opacity = glm::clamp(light.shadowOpacity, 0.0f, 1.0f);
        if (!light.dynamicShadowOpacity) {
            l.shadowOpacity = glm::vec4(opacity, opacity, 0.0f, 0.0f);
            return;
        }
        const float minDistance = glm::max(light.shadowOpacityMinDistance, 0.0f);
        l.shadowOpacity = glm::vec4(opacity,
                                    glm::clamp(light.shadowOpacityOutside, 0.0f, 1.0f),
                                    minDistance,
                                    glm::max(light.shadowOpacityMaxDistance, minDistance));
        l.shadowOpacityFade = glm::vec2(glm::max(light.shadowOpacityFadeIn, 0.0f),
                                        glm::max(light.shadowOpacityFadeOut, 0.0f));
    };
    auto forwardFromRotation = [](const SceneObject& obj) {
        glm::mat4 rotation(1.0f);
        rotation = glm::rotate(rotation, glm::radians(obj.rotation.x), glm::vec3(1.0f, 0.0f, 0.0f));
        rotation = glm::rotate(rotation, glm::radians(obj.rotation.y), glm::vec3(0.0f, 1.0f, 0.0f));
        rotation = glm::rotate(rotation, glm::radians(obj.rotation.z), glm::vec3(0.0f, 0.0f, 1.0f));

        glm::vec3 f = glm::normalize(glm::vec3(rotation * glm::vec4(0.0f, 0.0f, 1.0f, 0.0f)));
        if (glm::length(f) < 1e-3f ||
            !std::isfinite(f.x) || !std::isfinite(f.y) || !std::isfinite(f.z)) {
            f = glm::vec3(0.0f, 0.0f, 1.0f);
        }
        return f;
    };
    auto buildModelMatrix = [&](const SceneObject& obj) {
        return BuildSceneObjectModelMatrix(obj, &camera.position, &camera.up);
    };
    auto selectMeshForObject = [&](const SceneObject& obj) -> Mesh* {
        if (obj.renderType == RenderType::Cube) return cubeMesh;
        if (obj.renderType == RenderType::Sphere) return sphereMesh;
        if (obj.renderType == RenderType::Capsule) return capsuleMesh;
        if (obj.renderType == RenderType::Plane) return planeMesh;
        if (obj.renderType == RenderType::Mirror) return planeMesh;
        if (obj.renderType == RenderType::Sprite) return planeMesh;
        if (obj.renderType == RenderType::Torus) return torusMesh;
        if (obj.renderType == RenderType::OBJMesh && obj.meshId != -1) {
            return g_objLoader.getMesh(obj.meshId);
        }
        if (obj.renderType == RenderType::Model && obj.meshId != -1) {
            return modelMeshFor(obj);
        }
        return nullptr;
    };

    constexpr size_t kMaxLights = static_cast<size_t>(kRendererMaxRealtimeLights);
    const size_t activeLightLimit = static_cast<size_t>(std::clamp(
        std::min(maxRealtimeLights, sceneLightBudget + directionalLightAllowance),
        1, kRendererMaxRealtimeLights));
    const size_t guaranteedDirectionals = static_cast<size_t>(std::clamp(directionalLightAllowance, 1, 4));
    std::vector<LightUniform> lights;
    lights.reserve(activeLightLimit);
    size_t directionalCount = 0;

    struct LightCandidate {
        LightUniform light;
        float distSq = 0.0f;
        int id = 0;
    };
    std::vector<LightCandidate> candidates;
    std::vector<LightCandidate> bakedCandidates;
    bool sceneHasAreaLights = false;   // any enabled one, whether or not it is selected
    candidates.reserve(sceneObjects.size());

    for (const auto& obj : sceneObjects) {
        if (!IsObjectEnabledInHierarchy(obj) || !obj.hasLight || !obj.light.enabled) continue;
        // A Baked light lives entirely in the bake while that is in use: no per-pixel shading
        // and no shadow map for it. Only shaders that cannot sample the bake still get it.
        const bool bakedOnly = bakedGiPass && obj.light.bakeMode == LightBakeMode::Baked &&
                               (bakedGI.valid || bakeAreaLights.count(obj.id));
        if (obj.light.type == LightType::Directional && !mainLightEnabled) continue;
        if (obj.light.type != LightType::Directional && !additionalLightsEnabled) continue;
        if (obj.light.type == LightType::Directional) {
            LightUniform l;
            l.type = 0;
            l.sourceId = obj.id;
            l.pos = obj.position;
            l.dir = forwardFromRotation(obj);
            l.color = obj.light.color;
            l.intensity = obj.light.intensity;
            l.castShadows = obj.light.castShadows;
            l.volumetric = obj.light.volumetric;
            l.shadowMode = obj.light.castShadows ? (obj.light.softShadows ? 2 : 1) : 0;
            l.shadowBias = glm::clamp(obj.light.shadowBias, 0.0001f, 0.2f);
            l.shadowSoftness = glm::clamp(obj.light.shadowSoftness, 0.0f, 0.2f);
            l.shadowFar = glm::max(farPlane, nearPlane + 1.0f);
            l.shadowResolution = (obj.light.shadowResolution > 0)
                ? std::clamp(obj.light.shadowResolution, 128, 8192)
                : shadowMapResolution;
            if (!bakedOnly && directionalCount < guaranteedDirectionals) {
                lights.push_back(l);
                ++directionalCount;
                if (lights.size() >= activeLightLimit) break;
            } else {
                LightCandidate c;
                c.light = l;
                glm::vec3 delta = obj.position - camera.position;
                c.distSq = glm::dot(delta, delta);
                c.id = obj.id;
                (bakedOnly ? bakedCandidates : candidates).push_back(c);
            }
        } else if (obj.light.type == LightType::Spot) {
            LightUniform l;
            l.type = 2;
            l.sourceId = obj.id;
            l.pos = obj.position;
            l.dir = forwardFromRotation(obj);
            l.color = obj.light.color;
            l.intensity = obj.light.intensity;
            l.range = glm::max(obj.light.range, 1.0f);
            l.inner = glm::cos(glm::radians(obj.light.innerAngle));
            l.outer = glm::cos(glm::radians(obj.light.outerAngle));
            l.castShadows = obj.light.castShadows;
            l.volumetric = obj.light.volumetric;
            l.shadowMode = obj.light.castShadows ? (obj.light.softShadows ? 2 : 1) : 0;
            l.shadowBias = glm::clamp(obj.light.shadowBias, 0.0001f, 0.2f);
            l.shadowSoftness = glm::clamp(obj.light.shadowSoftness, 0.0f, 0.2f);
            l.shadowFar = l.range;
            l.shadowResolution = (obj.light.shadowResolution > 0)
                ? std::clamp(obj.light.shadowResolution, 128, 8192)
                : shadowMapResolution;
            applyShadowOpacity(l, obj.light);
            LightCandidate c;
            c.light = l;
            glm::vec3 delta = obj.position - camera.position;
            c.distSq = glm::dot(delta, delta);
            c.id = obj.id;
            (bakedOnly ? bakedCandidates : candidates).push_back(c);
        } else if (obj.light.type == LightType::Point) {
            LightUniform l;
            l.type = 1;
            l.sourceId = obj.id;
            l.pos = obj.position;
            l.color = obj.light.color;
            l.intensity = obj.light.intensity;
            l.range = glm::max(obj.light.range, 1.0f);
            l.castShadows = obj.light.castShadows;
            l.volumetric = obj.light.volumetric;
            l.shadowMode = obj.light.castShadows ? (obj.light.softShadows ? 2 : 1) : 0;
            l.shadowBias = glm::clamp(obj.light.shadowBias, 0.0001f, 0.2f);
            l.shadowSoftness = glm::clamp(obj.light.shadowSoftness, 0.0f, 0.2f);
            l.shadowFar = l.range;
            l.shadowResolution = (obj.light.shadowResolution > 0)
                ? std::clamp(obj.light.shadowResolution, 128, 8192)
                : shadowMapResolution;
            applyShadowOpacity(l, obj.light);
            LightCandidate c;
            c.light = l;
            glm::vec3 delta = obj.position - camera.position;
            c.distSq = glm::dot(delta, delta);
            c.id = obj.id;
            (bakedOnly ? bakedCandidates : candidates).push_back(c);
        } else if (obj.light.type == LightType::Area) {
            LightUniform l;
            sceneHasAreaLights = sceneHasAreaLights || !bakedOnly;
            l.type = 3; // area
            l.sourceId = obj.id;
            l.pos = obj.position;
            l.dir = forwardFromRotation(obj); // plane normal
            l.color = obj.light.color;
            l.intensity = obj.light.intensity;
            float sizeHint = glm::max(obj.light.size.x, obj.light.size.y);
            l.range = (obj.light.range > 0.0f) ? obj.light.range : glm::max(sizeHint * 2.0f, 1.0f);
            l.areaSize = obj.light.size;
            l.areaFade = glm::clamp(obj.light.edgeFade, 0.0f, 1.0f);
            l.castShadows = obj.light.castShadows;
            l.volumetric = obj.light.volumetric;
            l.shadowMode = obj.light.castShadows ? (obj.light.softShadows ? 2 : 1) : 0;
            l.shadowBias = glm::clamp(obj.light.shadowBias, 0.0001f, 0.2f);
            l.shadowSoftness = glm::clamp(obj.light.shadowSoftness, 0.0f, 0.2f);
            l.shadowFar = glm::max(l.range, 1.0f);
            l.shadowResolution = (obj.light.shadowResolution > 0)
                ? std::clamp(obj.light.shadowResolution, 128, 8192)
                : shadowMapResolution;
            applyShadowOpacity(l, obj.light);
            LightCandidate c;
            c.light = l;
            glm::vec3 delta = obj.position - camera.position;
            c.distSq = glm::dot(delta, delta);
            c.id = obj.id;
            (bakedOnly ? bakedCandidates : candidates).push_back(c);
        }
    }

    if (lights.size() < activeLightLimit && !candidates.empty()) {
        // Keep the strongest shadow casters covering the camera ahead of the
        // nearest-light cutoff. Crossing a midpoint between fixtures must not
        // swap their shadow maps (and hence their volumetric shafts).
        auto nearestBegin = candidates.begin();
        if (camera.renderShadows && additionalLightsShadows) {
            const auto coversCamera = [](const LightCandidate& c) {
                const auto& l = c.light;
                return l.type != 0 && l.castShadows && l.sourceId >= 0 && l.intensity > 0.0f &&
                       c.distSq <= l.range * l.range;
            };
            auto coveredEnd = std::partition(candidates.begin(), candidates.end(), coversCamera);
            const size_t reserved = std::min({static_cast<size_t>(coveredEnd - candidates.begin()),
                                              activeLightLimit - lights.size(),
                                              static_cast<size_t>(kMaxShadowMaps)});
            nearestBegin += reserved;
            std::partial_sort(candidates.begin(), nearestBegin, coveredEnd,
                              [](const LightCandidate& a, const LightCandidate& b) {
                if (a.light.intensity != b.light.intensity) return a.light.intensity > b.light.intensity;
                return a.id < b.id;
            });
        }
        const auto candidateLess = [](const LightCandidate& a, const LightCandidate& b) {
            if (a.distSq != b.distSq) return a.distSq < b.distSq;
            return a.id < b.id;
        };
        const size_t take = std::min(candidates.size(), activeLightLimit - lights.size());
        const auto selectedEnd = candidates.begin() + take;
        if (nearestBegin != selectedEnd) {
            std::partial_sort(nearestBegin, selectedEnd, candidates.end(), candidateLess);
        }
        for (size_t i = 0; i < take; ++i) lights.push_back(candidates[i].light);
    }

    for (auto& l : lights) {
        const bool isDirectional = (l.type == 0);
        bool allowShadows = camera.renderShadows &&
                            (isDirectional ? mainLightShadows : additionalLightsShadows);
        if (!allowShadows) {
            l.castShadows = false;
            l.shadowMode = 0;
        } else if (!softShadowsAllowed && l.shadowMode == 2) {
            l.shadowMode = 1;
        }
    }

    glm::mat4 view = sceneViewOverride ? *sceneViewOverride : camera.getViewMatrix();
    glm::mat4 proj = sceneProjectionOverride
        ? *sceneProjectionOverride
        : BuildCameraProjection(camera, width, height, fovDeg, nearPlane, farPlane);
    {
        sunOnScreen = false;
        if (skybox) {
            const glm::vec3 sunDirection = skybox->resolvedSunDirection();
            const glm::vec4 clip = proj * view * glm::vec4(sunDirection, 0.0f);
            if (clip.w > 0.0001f) {
                const glm::vec3 ndc = glm::vec3(clip) / clip.w;
                const glm::vec2 uv = glm::vec2(ndc) * 0.5f + 0.5f;
                if (std::isfinite(uv.x) && std::isfinite(uv.y)) {
                    sunScreenUv = uv;
                    sunOnScreen = uv.x >= 0.0f && uv.x <= 1.0f && uv.y >= 0.0f && uv.y <= 1.0f;
                }
            }
        }
    }

    FrustumPlanes frustum = BuildFrustumPlanes(proj * view);
    TexturePrefetchView prefetchView;
    prefetchView.sceneObjects = &sceneObjects;
    prefetchView.viewProjection = proj * view;
    prefetchView.cameraPosition = camera.position;
    prefetchView.cameraUp = camera.up;
    struct PrefetchViewScope {
        TexturePrefetchView*& slot;
        TexturePrefetchView* previous;
        ~PrefetchViewScope() { slot = previous; }
    } prefetchViewScope{texturePrefetchView, texturePrefetchView};
    texturePrefetchView = &prefetchView;
    capturedSceneFrustums.push_back(frustum.planes);
    capturedSceneViews.push_back({view, proj, width, height});
    const float timeSeconds = static_cast<float>(glfwGetTime());
    (void)ProjectArraysAvailable();   // latch the unit-count answer before any worker gathers items

    // Project Settings > Optimization. Null when nothing is enabled, or when Automatic
    // picked the plain path for this scene: then everything below runs as it always has.
    OptimizationState::Pass* optPass = OptimizationState::beginPass(
        *this, camera, sceneObjects, view, proj, frustum.planes, width, height, farPlane,
        drawMirrorObjects);
    struct OptimizedPassEnd {
        Renderer* renderer = nullptr;
        ~OptimizedPassEnd() {
            if (renderer && renderer->optState) --renderer->optState->passDepth;
        }
    } optimizedPassEnd{optPass ? this : nullptr};
    RenderStats optPassStats;

    auto buildDirectionalShadowMatrix = [&](const glm::vec3& lightDir) {
        glm::mat4 shadowFitProj = proj;
        if (!sceneProjectionOverride && shadowMaxDistance > 0.0f && shadowMaxDistance < farPlane) {
            const float shadowFar = std::max(nearPlane + 0.01f, shadowMaxDistance);
            shadowFitProj = BuildCameraProjection(camera, width, height, fovDeg, nearPlane, shadowFar);
        }
        const glm::mat4 invViewProj = glm::inverse(shadowFitProj * view);
        std::array<glm::vec3, 8> corners;
        int cornerIndex = 0;
        for (int x = 0; x <= 1; ++x) {
            for (int y = 0; y <= 1; ++y) {
                for (int z = 0; z <= 1; ++z) {
                    glm::vec4 corner = invViewProj * glm::vec4(
                        x == 0 ? -1.0f : 1.0f,
                        y == 0 ? -1.0f : 1.0f,
                        z == 0 ? -1.0f : 1.0f,
                        1.0f);
                    corners[cornerIndex++] = glm::vec3(corner) / std::max(corner.w, 0.0001f);
                }
            }
        }

        glm::vec3 center(0.0f);
        for (const glm::vec3& corner : corners) {
            center += corner;
        }
        center /= static_cast<float>(corners.size());

        glm::vec3 dir = glm::normalize(lightDir);
        if (glm::length(dir) < 1e-4f || !std::isfinite(dir.x) || !std::isfinite(dir.y) || !std::isfinite(dir.z)) {
            dir = glm::vec3(0.0f, -1.0f, 0.0f);
        }

        float radius = 0.0f;
        for (const glm::vec3& corner : corners) {
            radius = glm::max(radius, glm::length(corner - center));
        }
        radius = glm::max(radius, 5.0f);

        glm::vec3 up = (std::abs(dir.y) > 0.95f) ? glm::vec3(0.0f, 0.0f, 1.0f) : glm::vec3(0.0f, 1.0f, 0.0f);
        glm::mat4 lightView = glm::lookAt(center - dir * (radius * 2.0f), center, up);

        glm::vec3 minBounds(std::numeric_limits<float>::max());
        glm::vec3 maxBounds(std::numeric_limits<float>::lowest());
        for (const glm::vec3& corner : corners) {
            glm::vec3 lightSpaceCorner = glm::vec3(lightView * glm::vec4(corner, 1.0f));
            minBounds = glm::min(minBounds, lightSpaceCorner);
            maxBounds = glm::max(maxBounds, lightSpaceCorner);
        }

        const float xyPadding = glm::max(radius * 0.15f, 2.0f);
        const float zPadding = glm::max(radius * 0.5f, 10.0f);
        minBounds.x -= xyPadding;
        minBounds.y -= xyPadding;
        minBounds.z -= zPadding;
        maxBounds.x += xyPadding;
        maxBounds.y += xyPadding;
        maxBounds.z += zPadding;

        const float nearPlane = glm::max(0.1f, -maxBounds.z);
        const float farPlane = glm::max(nearPlane + 0.1f, -minBounds.z);
        glm::mat4 lightProj = glm::ortho(
            minBounds.x, maxBounds.x,
            minBounds.y, maxBounds.y,
            nearPlane, farPlane);
        return lightProj * lightView;
    };

    std::array<unsigned int, kMaxShadowMaps> shadowTextures = {0, 0, 0, 0};
    std::array<unsigned int, kMaxShadowMaps> shadowDirectionalTextures = {0, 0, 0, 0};
    std::unordered_set<int> activeCubeShadowIds;
    std::unordered_set<int> activeDirectionalShadowIds;
    auto releaseShadowCubeMap = [](ShadowCubeMap& map) {
        if (map.fbo) glDeleteFramebuffers(1, &map.fbo);
        if (map.depthCube) glDeleteTextures(1, &map.depthCube);
        map.fbo = 0;
        map.depthCube = 0;
        map.resolution = 0; map.renderedFrame=UINT64_MAX;
        map.casterSignatureValid = false;
    };
    auto releaseDirectionalShadowMap = [](ShadowDirectionalMap& map) {
        if (map.fbo) glDeleteFramebuffers(1, &map.fbo);
        if (map.depthTexture) glDeleteTextures(1, &map.depthTexture);
        map.fbo = 0;
        map.depthTexture = 0;
        map.resolution = 0; map.renderedFrame=UINT64_MAX;
        map.casterSignatureValid = false;
    };
    const bool hasShadowCasters = std::any_of(lights.begin(), lights.end(), [](const LightUniform& light) {
        return light.castShadows && light.sourceId >= 0;
    });
    const bool canRenderAnyShadowMaps =
        (shadowDepthShader && shadowDepthShader->ID != 0) ||
        (directionalShadowDepthShader && directionalShadowDepthShader->ID != 0);
    if (canRenderAnyShadowMaps && hasShadowCasters) {
        MODU_PROFILE_SCOPE("Shadow Pass", ProfilerSampleCategory::RenderDetail);
        GLint prevViewport[4] = {0, 0, width, height};
        GLint prevFbo = 0;
        GLboolean blendWasEnabled = glIsEnabled(GL_BLEND);
        GLboolean depthWasEnabled = glIsEnabled(GL_DEPTH_TEST);
        GLboolean cullWasEnabled = glIsEnabled(GL_CULL_FACE);
        GLboolean polyOffsetWasEnabled = glIsEnabled(GL_POLYGON_OFFSET_FILL);
        GLint cullModeBefore = GL_BACK;
        glGetIntegerv(GL_VIEWPORT, prevViewport);
        glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prevFbo);
        glGetIntegerv(GL_CULL_FACE_MODE, &cullModeBefore);

        if (blendWasEnabled) glDisable(GL_BLEND);
        if (!depthWasEnabled) glEnable(GL_DEPTH_TEST);
        if (!polyOffsetWasEnabled) glEnable(GL_POLYGON_OFFSET_FILL);
        glPolygonOffset(2.0f, 4.0f);
        glEnable(GL_CULL_FACE);
        glCullFace(GL_BACK);

        // Multi-draw: static casters whose meshes are in the arena draw as one batch per light
        // (per cube face for point lights); anything else still draws one at a time.
        Shader* directionalCasterBatch = nullptr;
        Shader* cubeCasterBatch = nullptr;
        if (optPass && OptimizationState::prepareShadowBatch(*this, *optPass, sceneObjects)) {
            const auto usable = [&](Shader* program) {
                return (program && program != defaultShader && program->ID != 0) ? program : nullptr;
            };
            // The batch holds only opaque, non-alpha casters, so it uses the variant without
            // the alpha test: no discard keeps early depth testing (and hidden-surface
            // removal on tile-based mobile GPUs) working.
            directionalCasterBatch = usable(getShader(kShadowDirectionalMultiDrawVertPath,
                                                      directionalShadowDepthFragPath + "?SHADOW_OPAQUE"));
            cubeCasterBatch = usable(getShader(kShadowCubeMultiDrawVertPath, shadowDepthFragPath + "?SHADOW_OPAQUE"));
        }
        // Plain directional casters (no alpha sampling, no project shader) draw first with the
        // discard-free variant; alpha-tested casters follow on the regular program.
        Shader* directionalShadowOpaque = nullptr;
        if (directionalShadowDepthShader && directionalShadowDepthShader->ID != 0) {
            Shader* candidate = getShader(directionalShadowDepthVertPath,
                                          directionalShadowDepthFragPath + "?SHADOW_OPAQUE");
            if (candidate && candidate != defaultShader && candidate->ID != 0) directionalShadowOpaque = candidate;
        }
        const auto batchedCasterSlot = [&](uint32_t objectIndex, Shader* batchProgram) {
            return batchProgram ? optState->shadowBatch.objectSlot[objectIndex] : UINT32_MAX;
        };
        const auto queueBatchedCaster = [&](size_t& queued, uint32_t slot) {
            auto& sb = optState->shadowBatch;
            RenderOpt::DrawArraysIndirectCommand& command = sb.commands[queued++];
            command.count = static_cast<GLuint>(sb.slotCount[slot]);
            command.instanceCount = 1;
            command.first = static_cast<GLuint>(sb.slotFirst[slot]);
            command.baseInstance = slot;
        };
        const auto noteBatchedCasters = [&](size_t queued) {
            if (activeStats) {
                activeStats->multiDrawCalls += 1;
                activeStats->indirectDrawCommands += static_cast<int>(queued);
            }
        };

        // How a caster's alpha inputs are bound. Plain casters sample nothing; Alpha is a
        // Standard alpha casters can dither; project cutout casters use a binary threshold.
        enum class ShadowBind { Plain, Alpha, ProjectCutout };
        // Programs whose alpha uniforms currently read "no alpha": a plain caster only has to
        // write them once, not per caster per light per face.
        std::vector<const Shader*> shadowPlainPrograms;
        // Per-pass texture ids per object, so a masked caster costs two cache lookups once
        // per pass instead of per light and cube face.
        struct ShadowTexBind {
            bool resolved = false;
            GLuint albedo = 0;
            GLuint opacity = 0;
        };
        std::vector<ShadowTexBind> shadowTexBinds(sceneObjects.size());
        // Also called by the caster signature, so a skipped render resolves the same ids
        // the draw would have bound.
        const auto resolveShadowTexBind = [&](size_t objectIndex, bool cutout) -> const ShadowTexBind& {
            const SceneObject& obj = sceneObjects[objectIndex];
            ShadowTexBind& binds = shadowTexBinds[objectIndex];
            if (!binds.resolved) {
                // project shader maps load at full precision, like the main pass (shared cache entry).
                Texture* albedo = obj.albedoTexturePath.empty() ? texture1
                    : getTexture(obj.albedoTexturePath, obj.material.textureFilter, cutout);
                binds.albedo = albedo ? albedo->GetID() : 0;
                if (obj.runtimeHasAlbedoTextureOverride && obj.runtimeAlbedoTextureOverrideId != 0)
                    binds.albedo = obj.runtimeAlbedoTextureOverrideId;
                Texture* opacity = obj.opacityMapPath.empty() ? nullptr
                    : getTexture(obj.opacityMapPath, obj.material.textureFilter, cutout);
                binds.opacity = opacity ? opacity->GetID() : 0;
                binds.resolved = true;
            }
            return binds;
        };
        const auto bindShadowMaterial = [&](Shader* program, size_t objectIndex, ShadowBind mode) {
            const SceneObject& obj = sceneObjects[objectIndex];
            if (mode == ShadowBind::Plain) {
                if (std::find(shadowPlainPrograms.begin(), shadowPlainPrograms.end(), program) ==
                    shadowPlainPrograms.end()) {
                    program->setInt("albedoTex", 0);
                    program->setInt("opacityMap", 1);
                    program->setBool("hasAlbedoTex", false);
                    program->setBool("hasOpacityMap", false);
                    program->setFloat("materialAlpha", 1.0f);
                    program->setFloat("alphaCutoff", 0.0f);
                    program->setVec4("uvTransform", glm::vec4(1.0f, 1.0f, 0.0f, 0.0f));
                    program->setVec4("uvRect", glm::vec4(0.0f, 0.0f, 1.0f, 1.0f));
                    shadowPlainPrograms.push_back(program);
                }
                return;
            }
            shadowPlainPrograms.erase(
                std::remove(shadowPlainPrograms.begin(), shadowPlainPrograms.end(), program),
                shadowPlainPrograms.end());
            const bool cutout = mode == ShadowBind::ProjectCutout;
            const ShadowTexBind& binds = resolveShadowTexBind(objectIndex, cutout);
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, binds.albedo);
            glActiveTexture(GL_TEXTURE1);
            glBindTexture(GL_TEXTURE_2D, binds.opacity);
            program->setInt("albedoTex", 0);
            program->setInt("opacityMap", 1);
            program->setBool("hasAlbedoTex", binds.albedo != 0);
            program->setBool("hasOpacityMap", binds.opacity != 0);
            float cutoff = std::clamp(obj.material.alphaCutoff, 0.0f, 1.0f);
            if (cutout) {
                // Foliage cards are binary cut-outs (no dithered partial alpha), and project shader
                // renders opaque, so material alpha does not fade the shadow.
                program->setFloat("materialAlpha", 1.0f);
                if (cutoff <= 0.0f) cutoff = 0.5f;
            } else {
                program->setFloat("materialAlpha", std::clamp(obj.material.alpha, 0.0f, 1.0f));
            }
            program->setFloat("alphaCutoff", cutoff);
            program->setVec4("uvTransform", BuildSurfaceUvTransform(&obj, obj.material));
            program->setVec4("uvRect", BuildSpriteUvRect(obj));
            glActiveTexture(GL_TEXTURE0);
        };

        // What each caster needs, once per pass: bit 0 samples alpha, bits 1-2 the project shader model.
        // 0xFF = not computed yet.
        std::vector<uint16_t> shadowCasterKinds(sceneObjects.size(), 0xFFFF);
        const auto shadowKindOf = [&](size_t objectIndex) -> uint16_t {
            uint16_t& kind = shadowCasterKinds[objectIndex];
            if (kind != 0xFFFF) return kind;
            const SceneObject& caster = sceneObjects[objectIndex];
            const ProjectModel project = ResolveProjectModel(caster);
            bool needsAlpha = false;
            if (project == ProjectModel::None) {
                needsAlpha = optPass
                    ? optState->shadowNeedsAlphaSampling(*this, static_cast<uint32_t>(objectIndex), caster)
                    : (!caster.opacityMapPath.empty() || caster.runtimeHasAlbedoTextureOverride ||
                       caster.material.alpha < 0.999f ||
                       OptimizationState::albedoNeedsShadowAlpha(*this, caster));
            }
            kind = static_cast<uint16_t>((needsAlpha ? 1u : 0u) | (static_cast<uint32_t>(project) << 1));
            return kind;
        };

        // project shader casters: drawn after the plain ones of each light / cube face so the program
        // switches once per model, not per tree.
        struct ProjectShadowCaster {
            size_t index;
            Mesh* mesh;
            glm::mat4 model;
            ProjectModel project;
        };
        std::vector<ProjectShadowCaster> projectShadowQueue;
        bool shadowGeometryReusable=true;
        for (const auto& object : sceneObjects) {
            if (!IsObjectEnabledInHierarchy(object) || !DrawsOwnMesh(object) ||
                (object.hasSkeletalAnimation && object.skeletal.enabled) || IsUiCanvas3DObject(object)) continue;
            Mesh* mesh=selectMeshForObject(object);
            // Billboard transforms depend on the current eye even if their source
            // vertex buffer is static; their shadows cannot be shared across views.
            if (mesh && (mesh->isDynamic() || object.faceCamera)) { shadowGeometryReusable=false;break; }
        }
        const auto shadowContentKey = [&](const LightUniform& light) {
            uint64_t key=HashCombine64(reinterpret_cast<uintptr_t>(sceneObjects.data()),sceneObjects.size());
            key=HashCombine64(key,camera.cullingMask);
            key=HashCombine64(key,static_cast<uint64_t>(light.shadowResolution));
            key=HashCombine64(key,drawMirrorObjects ? 1u : 0u);
            key=HashCombine64(key,optPass ? optPass->plan.cpuCulling | (optPass->plan.lod << 1) : 0u);
            for (float value : {light.pos.x,light.pos.y,light.pos.z,light.shadowFar,
                                sceneWind.direction.x,sceneWind.direction.y,sceneWind.direction.z,
                                sceneWind.strength,sceneWind.turbulence,sceneWind.time}) key=HashCombine64(key,HashFloat64(value));
            return key;
        };
        const auto projectShadowProgram = [&](ProjectModel model, bool cube, bool instanced) -> Shader* {
            const ProjectPrograms& programs = GetProjectPrograms(model);
            const std::string& vertex = instanced
                ? (cube ? programs.instancedShadowCubeVert : programs.instancedShadowDirVert)
                : (cube ? programs.shadowCubeVert : programs.shadowDirVert);
            Shader* program = getShader(vertex,
                                        cube ? shadowDepthFragPath : directionalShadowDepthFragPath);
            return (program && program != defaultShader && program->ID != 0) ? program : nullptr;
        };
        const auto flushProjectShadowCasters = [&](bool cube, Shader* plainProgram,
                                               const glm::mat4& lightSpace, const glm::vec3& lightPosition,
                                               float farPlaneDistance) {
            if (projectShadowQueue.empty()) return;
            ProfilerScope casterScope("Shadows::ProjectCasters", ProfilerSampleCategory::RenderDetail);
            Shader* current = nullptr;
            const MaterialShaderParameters* lastParams = nullptr;
            bool cullingOn = true;
            instanceState->begin();
            instanceState->shadowGroups.assign(projectShadowQueue.size(), -1);
            for (size_t i=0; i<projectShadowQueue.size(); ++i) {
                const auto& caster=projectShadowQueue[i];
                const auto& obj=sceneObjects[caster.index];
                if (GetProjectPrograms(caster.project).instancing && !caster.mesh->isDynamic() && !caster.mesh->usesBones())
                    instanceState->shadowGroups[i]=instanceState->add(
                        InstanceState::key(obj,caster.mesh,caster.model),caster.mesh,caster.model);
            }
            for (size_t i=0; i<projectShadowQueue.size(); ++i) {
                const ProjectShadowCaster& caster=projectShadowQueue[i];
                const SceneObject& obj = sceneObjects[caster.index];
                const bool cutout = GetProjectPrograms(caster.project).cutout;
                // A project shader variant that did not build casts through the plain program, unanimated.
                int groupIndex=instanceState->shadowGroups[i];
                if (groupIndex>=0 && instanceState->groups[static_cast<size_t>(groupIndex)].matrices.size()<2) groupIndex=-1;
                Shader* program = groupIndex>=0 ? projectShadowProgram(caster.project,cube,true) : nullptr;
                if (groupIndex>=0 && program) {
                    auto& group=instanceState->groups[static_cast<size_t>(groupIndex)];
                    if (group.submitted) continue;
                    group.submitted=true;
                } else {
                    groupIndex=-1;
                    program=projectShadowProgram(caster.project,cube,false);
                }
                const bool animated = program != nullptr;
                if (!animated) program = plainProgram;
                if (program != current) {
                    program->use();
                    current = program;
                    lastParams = nullptr;
                    program->setMat4("lightSpaceMatrix", lightSpace);
                    if (cube) {
                        program->setVec3("lightPos", lightPosition);
                        program->setFloat("farPlane", farPlaneDistance);
                    }
                    if (animated) {
                        program->setVec4("sceneWind", glm::vec4(sceneWind.direction, sceneWind.strength));
                        program->setFloat("sceneWindTurbulence", sceneWind.turbulence);
                        program->setFloat("sceneTime", sceneWind.time);
                        program->setInt("albedoArray", kProjectArrayAlbedoUnit);
                        program->setInt("normalArray", kProjectArrayNormalUnit);
                    }
                }
                bindShadowMaterial(program, caster.index, cutout ? ShadowBind::ProjectCutout : ShadowBind::Plain);
                if (animated) {
                    UploadProjectMaterialUniforms(program, obj.material.shaderParameters, lastParams);
                    lastParams = &obj.material.shaderParameters;
                    program->setBool("meshHasAuxiliaryAxis", caster.mesh->getUV2Components() >= 3);
                    program->setBool("meshHasAuxiliaryStreams", caster.mesh->hasAuxiliaryStreams());
                    UploadCtiLodFade(program, nullptr, glm::vec3(0.0f));   // scene objects never fade
                }
                const bool wantCulling = !ProfileTwoSided(caster.project);
                if (wantCulling != cullingOn) {
                    if (wantCulling) glEnable(GL_CULL_FACE); else glDisable(GL_CULL_FACE);
                    cullingOn = wantCulling;
                }
                program->setMat4("model", caster.model);
                if (groupIndex>=0) instanceState->draw(groupIndex);
                else caster.mesh->draw();
            }
            if (!cullingOn) glEnable(GL_CULL_FACE);
            plainProgram->use();   // the caller's loop expects its own program bound
            projectShadowQueue.clear();
        };
        // Routes one caster: project shader casters wait in the queue, everything else draws now on the
        // caller's plain program (alpha-tested only when the object samples alpha).
        const auto drawShadowCaster = [&](Shader* plainProgram, size_t objectIndex, Mesh* mesh,
                                          const glm::mat4& model) {
            const uint16_t kind = shadowKindOf(objectIndex);
            if (kind & 0x1FEu) {
                projectShadowQueue.push_back({objectIndex, mesh, model,
                                          static_cast<ProjectModel>((kind >> 1) & 0xFFu)});
                return;
            }
            bindShadowMaterial(plainProgram, objectIndex,
                               (kind & 1u) ? ShadowBind::Alpha : ShadowBind::Plain);
            plainProgram->setMat4("model", model);
            mesh->draw();
        };

        // Instancer casters: the instances of every Instancer component that reach this light,
        // gathered per light (per cube face when drawing) and drawn as instance groups.
        const std::array<glm::vec4, 6> instancerAllPlanes = {
            glm::vec4(0.0f, 0.0f, 0.0f, 1e30f), glm::vec4(0.0f, 0.0f, 0.0f, 1e30f),
            glm::vec4(0.0f, 0.0f, 0.0f, 1e30f), glm::vec4(0.0f, 0.0f, 0.0f, 1e30f),
            glm::vec4(0.0f, 0.0f, 0.0f, 1e30f), glm::vec4(0.0f, 0.0f, 0.0f, 1e30f)};
        const auto gatherInstancerShadowCasters = [&](const std::array<glm::vec4, 6>& planes, bool sphere,
                                                      const glm::vec3& sphereCenter, float sphereRadius,
                                                      uint64_t* signature) -> size_t {
            if (!instancerState) {
                bool anyInstancerObject = false;
                for (const SceneObject& candidate : sceneObjects) {
                    if (candidate.hasInstancer) { anyInstancerObject = true; break; }
                }
                if (!anyInstancerObject && streamedTerrain) {
                    for (const SceneObject& candidate : *streamedTerrain) {
                        if (candidate.hasInstancer && candidate.instancer.instanceCount() > 0) { anyInstancerObject = true; break; }
                    }
                }
                if (!anyInstancerObject) return 0;
                instancerState = std::make_unique<InstancerState>();
            }
            instancerState->streamed = streamedTerrain;
            InstancerState::ShadowQuery query;
            query.sphere = sphere;
            query.sphereCenter = sphereCenter;
            query.sphereRadius = sphereRadius;
            return instancerState->gather(*this, sceneObjects, camera.position, planes, 0xFFFFFFFFu, &query,
                                          instancerState->shadowPool, instancerState->shadowBatches, signature);
        };
        const auto drawInstancerShadowCasters = [&](bool cube, Shader* plainProgram, const glm::mat4& lightSpace,
                                                    const glm::vec3& lightPosition, float farPlaneDistance) {
            if (!instancerState || instancerState->shadowBatches.empty()) return;
            ProfilerScope casterScope("Shadows::InstancerCasters", ProfilerSampleCategory::RenderDetail);
            InstancerState& inst = *instancerState;
            // Two phases: batches that share a material and mesh land in one group first.
            instanceState->begin();
            inst.shadowGroupIds.assign(inst.shadowBatches.size(), -1);
            for (size_t i = 0; i < inst.shadowBatches.size(); ++i) {
                const InstancerState::Batch& batch = inst.shadowBatches[i];
                inst.shadowGroupIds[i] = instanceState->addBulk(
                    HashCombine64(HashCombine64(batch.key, batch.lodFadeKey), cube ? 1u : 2u), batch.mesh,
                    inst.shadowPool.data() + batch.first, batch.count);
            }
            Shader* current = nullptr;
            const MaterialShaderParameters* lastParams = nullptr;
            bool cullingOn = true;
            Shader* standardProgram = nullptr;
            bool standardResolved = false;
            for (size_t i = 0; i < inst.shadowBatches.size(); ++i) {
                const InstancerState::Batch& batch = inst.shadowBatches[i];
                const int group = inst.shadowGroupIds[i];
                if (group < 0) continue;
                auto& groupState = instanceState->groups[static_cast<size_t>(group)];
                if (groupState.submitted) continue;
                const SceneObject& obj = sceneObjects[static_cast<size_t>(batch.objectIndex)];
                const ProjectModel project = static_cast<ProjectModel>(batch.projectModel);
                Shader* program = nullptr;
                ShadowBind mode = ShadowBind::Plain;
                bool twoSided = false;
                if (project != ProjectModel::None) {
                    const ProjectPrograms& programs = GetProjectPrograms(project);
                    if (!programs.instancing) continue;
                    program = projectShadowProgram(project, cube, true);
                    if (programs.cutout) mode = ShadowBind::ProjectCutout;
                    twoSided = programs.twoSided;
                } else {
                    if (!standardResolved) {
                        standardResolved = true;
                        Shader* candidate = getShader(cube ? kShadowCubeMultiDrawVertPath : kShadowDirectionalMultiDrawVertPath,
                                                      cube ? shadowDepthFragPath : directionalShadowDepthFragPath);
                        standardProgram = (candidate && candidate != defaultShader && candidate->ID != 0) ? candidate : nullptr;
                    }
                    program = standardProgram;
                    if (!obj.opacityMapPath.empty() || obj.material.alpha < 0.999f ||
                        OptimizationState::albedoNeedsShadowAlpha(*this, obj)) {
                        mode = ShadowBind::Alpha;
                    }
                }
                if (!program) continue;
                groupState.submitted = true;
                if (program != current) {
                    program->use();
                    current = program;
                    lastParams = nullptr;
                    program->setMat4("lightSpaceMatrix", lightSpace);
                    if (cube) {
                        program->setVec3("lightPos", lightPosition);
                        program->setFloat("farPlane", farPlaneDistance);
                    }
                    if (project != ProjectModel::None) {
                        program->setVec4("sceneWind", glm::vec4(sceneWind.direction, sceneWind.strength));
                        program->setFloat("sceneWindTurbulence", sceneWind.turbulence);
                        program->setFloat("sceneTime", sceneWind.time);
                        program->setInt("albedoArray", kProjectArrayAlbedoUnit);
                        program->setInt("normalArray", kProjectArrayNormalUnit);
                    }
                }
                bindShadowMaterial(program, static_cast<size_t>(batch.objectIndex), mode);
                if (project != ProjectModel::None) {
                    UploadProjectMaterialUniforms(program, obj.material.shaderParameters, lastParams);
                    lastParams = &obj.material.shaderParameters;
                    program->setBool("meshHasAuxiliaryAxis", batch.mesh->getUV2Components() >= 3);
                    program->setBool("meshHasAuxiliaryStreams", batch.mesh->hasAuxiliaryStreams());
                    UploadCtiLodFade(program, &batch.lodFade, camera.position);
                }
                const bool wantCulling = !twoSided;
                if (wantCulling != cullingOn) {
                    if (wantCulling) glEnable(GL_CULL_FACE); else glDisable(GL_CULL_FACE);
                    cullingOn = wantCulling;
                }
                recordMeshDraw();
                instanceState->draw(group);
            }
            if (!cullingOn) glEnable(GL_CULL_FACE);
            plainProgram->use();   // the caller's loop expects its own program bound
        };

        // Terrain casters: the chunk meshes of every Terrain object that reach this light, culled per
        // light (per cube face when drawing) and drawn with the plain depth program.
        const auto gatherTerrainShadowCasters = [&](const std::array<glm::vec4, 6>& planes, bool sphere,
                                                    const glm::vec3& sphereCenter, float sphereRadius,
                                                    uint64_t* signature) -> size_t {
            if (!terrainState) {
                bool anyTerrainObject = streamedTerrain && !streamedTerrain->empty();
                for (const SceneObject& candidate : sceneObjects) {
                    if (anyTerrainObject) break;
                    if (candidate.hasTerrain) { anyTerrainObject = true; break; }
                }
                if (!anyTerrainObject) return 0;
                terrainState = std::make_unique<TerrainState>();
            }
            terrainState->streamed = streamedTerrain;
            TerrainState::ShadowQuery query;
            query.sphere = sphere;
            query.sphereCenter = sphereCenter;
            query.sphereRadius = sphereRadius;
            return terrainState->gather(*this, allObjects, camera.position, planes, 0xFFFFFFFFu, &query,
                                        terrainState->shadowPool, terrainState->shadowBatches, signature);
        };
        const auto drawTerrainShadowCasters = [&](bool cube, Shader* plainProgram, const glm::mat4& lightSpace,
                                                  const glm::vec3& lightPosition, float farPlaneDistance) {
            if (!terrainState || terrainState->shadowBatches.empty()) return;
            ProfilerScope casterScope("Shadows::TerrainCasters", ProfilerSampleCategory::RenderDetail);
            plainProgram->use();
            plainProgram->setMat4("lightSpaceMatrix", lightSpace);
            if (cube) {
                plainProgram->setVec3("lightPos", lightPosition);
                plainProgram->setFloat("farPlane", farPlaneDistance);
            }
            for (const TerrainState::Batch& batch : terrainState->shadowBatches) {
                bindShadowMaterial(plainProgram, static_cast<size_t>(batch.objectIndex), ShadowBind::Plain);
                plainProgram->setMat4("model", batch.model);
                for (size_t chunk = 0; chunk < batch.count; ++chunk) {
                    recordMeshDraw();
                    terrainState->shadowPool[batch.first + chunk]->draw();
                }
            }
        };

        // Cross-frame reuse: a map is left untouched when the signature of everything its
        // render would consume equals the one stored when it was last drawn. Casters whose
        // depth output depends on state that is not hashed here (skinned or CPU-updated
        // meshes, project shader vertex animation, runtime texture overrides) clear
        // `valid`, which forces a render and leaves the map unreusable.
        const bool shadowCacheEnabled = ShadowCacheEnabled();
        bool shadowSignatureSampledTextures = false;
        const auto hashShadowCaster = [&](ShadowSignature& sig, size_t objectIndex, const Mesh* mesh,
                                          const glm::mat4& model) {
            const SceneObject& obj = sceneObjects[objectIndex];
            sig.u64((static_cast<uint64_t>(objectIndex) << 32) | static_cast<uint32_t>(obj.id));
            sig.u64(mesh->getSerial());
            sig.mat4(model);
            if (mesh->isDynamic() || mesh->usesBones()) sig.valid = false;
            const uint16_t kind = shadowKindOf(objectIndex);
            sig.u64(kind);
            if (kind & 0x1FEu) {
                // Wind and time move these vertices in the depth pass.
                sig.valid = false;
            } else if (kind & 1u) {
                if (obj.runtimeHasAlbedoTextureOverride) {
                    // A render target or video frame: same id, different texels.
                    sig.valid = false;
                    return;
                }
                const ShadowTexBind& binds = resolveShadowTexBind(objectIndex, false);
                shadowSignatureSampledTextures = true;
                sig.u64((static_cast<uint64_t>(binds.albedo) << 32) | binds.opacity);
                sig.f32(obj.material.alpha);
                sig.f32(obj.material.alphaCutoff);
                sig.vec4(BuildSurfaceUvTransform(&obj, obj.material));
                sig.vec4(BuildSpriteUvRect(obj));
            }
        };
        const auto beginShadowSignature = [&](const LightUniform& light, bool cube, int resolution,
                                              const Shader* plainProgram, const Shader* batchProgram) {
            ShadowSignature sig;
            sig.valid = shadowCacheEnabled;
            shadowSignatureSampledTextures = false;
            sig.u64((cube ? 1u : 2u) | (static_cast<uint64_t>(static_cast<uint32_t>(resolution)) << 8));
            sig.u64((static_cast<uint64_t>(plainProgram ? plainProgram->ID : 0u) << 32) |
                    (batchProgram ? batchProgram->ID : 0u));
            sig.u64(optPass ? (2u | (optPass->plan.cpuCulling ? 1u : 0u) | (optPass->plan.lod ? 4u : 0u)) : 0u);
            sig.vec3(light.pos);
            sig.f32(light.shadowFar);
            if (!cube) sig.mat4(light.shadowMatrix);
            return sig;
        };
        const auto finishShadowSignature = [&](ShadowSignature& sig, size_t casterCount) {
            sig.u64(casterCount);
            // Read after the lookups above: a texture that loaded, reloaded or was evicted
            // bumped the generation, and its GL id may have been handed out again.
            if (shadowSignatureSampledTextures) sig.u64(textureCacheGeneration);
        };

        // Cube and directional samplers occupy independent texture units.
        int cubeSlot = 0;
        int directionalSlot = 0;
        int windRefreshes = 0;
        for (auto& light : lights) {
            light.shadowMapIndex = -1;
            light.shadowKind = 0;
            light.shadowMatrix = glm::mat4(1.0f);
            int& shadowSlot = light.type == 0 ? directionalSlot : cubeSlot;
            if (shadowSlot >= kMaxShadowMaps || light.intensity <= 0.0f) continue;
            if (!light.castShadows || light.sourceId < 0) continue;

            ProfilerScope lightScope(light.type == 0 ? "Shadows::Directional" : "Shadows::Point",
                                     ProfilerSampleCategory::RenderDetail);
            if (light.type == 0) {
                if (!directionalShadowDepthShader || directionalShadowDepthShader->ID == 0) {
                    continue;
                }

                ShadowDirectionalMap& shadowMap = shadowDirectionalMaps[light.sourceId];
                if (shadowMap.fbo == 0 || shadowMap.depthTexture == 0 || shadowMap.resolution != light.shadowResolution) {
                    releaseDirectionalShadowMap(shadowMap);

                    glGenFramebuffers(1, &shadowMap.fbo);
                    glGenTextures(1, &shadowMap.depthTexture);
                    shadowMap.resolution = light.shadowResolution;

                    glBindTexture(GL_TEXTURE_2D, shadowMap.depthTexture);
                    glTexImage2D(GL_TEXTURE_2D, 0, kShadowDepthInternalFormat,
                                 shadowMap.resolution, shadowMap.resolution, 0,
                                 GL_DEPTH_COMPONENT, GL_FLOAT, nullptr);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
#if MODULARITY_OPENGL_ES
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
#else
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_BORDER);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_BORDER);
                    const float borderColor[4] = {1.0f, 1.0f, 1.0f, 1.0f};
                    glTexParameterfv(GL_TEXTURE_2D, GL_TEXTURE_BORDER_COLOR, borderColor);
#endif

                    glBindFramebuffer(GL_FRAMEBUFFER, shadowMap.fbo);
                    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, shadowMap.depthTexture, 0);
                    SetDepthOnlyFramebufferDrawBuffer();
                    glReadBuffer(GL_NONE);
                    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
                        std::cerr << "Failed to create directional shadow framebuffer for light " << light.sourceId << "\n";
                        releaseDirectionalShadowMap(shadowMap);
                        glBindFramebuffer(GL_FRAMEBUFFER, prevFbo);
                        continue;
                    }
                    glBindFramebuffer(GL_FRAMEBUFFER, prevFbo);
                    glBindTexture(GL_TEXTURE_2D, 0);
                }

                if (shadowMap.fbo == 0 || shadowMap.depthTexture == 0) continue;

                activeDirectionalShadowIds.insert(light.sourceId);
                shadowMap.lastUsedFrame = frameSerial;
                light.shadowMapIndex = shadowSlot;
                light.shadowKind = 2;
                light.shadowFar = glm::max(light.shadowFar, 1.0f);
                light.shadowMatrix = buildDirectionalShadowMatrix(light.dir);
                shadowDirectionalTextures[shadowSlot] = shadowMap.depthTexture;
                ++shadowSlot;
                uint64_t contentKey=shadowContentKey(light);
                for (int col=0;col<4;++col) for (int row=0;row<4;++row)
                    contentKey=HashCombine64(contentKey,HashFloat64(light.shadowMatrix[col][row]));
                if (shadowGeometryReusable && frameSerial!=0 && shadowMap.renderedFrame==frameSerial && shadowMap.contentKey==contentKey) {
                    if (activeStats) ++activeStats->shadowMapReuses;
                    continue;
                }

                // Gather this light's casters once: the list feeds both the signature and
                // the draw, so a skipped render costs one walk and no GL work.
                const FrustumPlanes shadowFrustum = BuildFrustumPlanes(light.shadowMatrix);
                ShadowSignature casterSignature = beginShadowSignature(
                    light, false, shadowMap.resolution, directionalShadowDepthShader, directionalCasterBatch);
                size_t casterCount = 0;
                if (optPass) {
                    // Cached matrices and bounds instead of rebuilding every caster's matrix
                    // per light. LOD skips casters under one shadow texel across.
                    OptimizationState::collectShadowCasters(*this, *optPass, sceneObjects);
                    const glm::vec3 lightRow(light.shadowMatrix[0][0], light.shadowMatrix[1][0],
                                             light.shadowMatrix[2][0]);
                    const float texelsPerUnit =
                        0.5f * static_cast<float>(shadowMap.resolution) * glm::length(lightRow);
                    shadowCasterOptScratch.clear();
                    for (const auto& caster : optPass->shadowCasters) {
                        if (RenderOwnerId(sceneObjects[caster.first]) == light.sourceId) continue;
                        const RenderOpt::CullBounds& b = optState->bounds[caster.first];
                        if (b.hasBounds) {
                            if (optPass->plan.cpuCulling &&
                                (!RenderOpt::SphereInsidePlanes(shadowFrustum.planes, b.center, b.radius) ||
                                 !RenderOpt::AabbInsidePlanes(shadowFrustum.planes, b.center, b.extents))) {
                                continue;
                            }
                            if (optPass->plan.lod && 2.0f * b.radius * texelsPerUnit < 1.0f) {
                                continue;
                            }
                        }
                        shadowCasterOptScratch.push_back(caster);
                        hashShadowCaster(casterSignature, caster.first, caster.second,
                                         optState->cache[caster.first].model);
                        casterSignature.u64(
                            batchedCasterSlot(caster.first, directionalCasterBatch) != UINT32_MAX ? 1u : 0u);
                    }
                    casterCount = shadowCasterOptScratch.size();
                } else {
                    shadowCasterScratch.clear();
                    for (const auto& obj : sceneObjects) {
                        if (!IsObjectEnabledInHierarchy(obj) || !DrawsOwnMesh(obj)) continue;
                        if (obj.renderType == RenderType::Mirror) continue;
                        if (obj.renderType == RenderType::Sprite) continue;
                        if (RenderOwnerId(obj) == light.sourceId) continue;
                        bool isUiCanvas3D = obj.hasUI && obj.ui.type == UIElementType::Canvas && obj.ui.renderIn3D;
                        if (isUiCanvas3D) continue;
                        if (obj.hasSkeletalAnimation && obj.skeletal.enabled) continue;

                        Mesh* shadowMesh = selectMeshForObject(obj);
                        if (!shadowMesh) continue;
                        glm::mat4 model = buildModelMatrix(obj);
                        glm::vec3 boundsCenter(0.0f);
                        float boundsRadius = 0.0f;
                        if (TryComputeObjectCullSphere(obj, model, boundsCenter, boundsRadius) &&
                            !SphereInsideFrustum(shadowFrustum, boundsCenter, boundsRadius)) {
                            continue;
                        }
                        ShadowCasterRef ref;
                        ref.index = static_cast<uint32_t>(sceneObjects.indexOf(&obj));
                        ref.mesh = shadowMesh;
                        ref.model = model;
                        shadowCasterScratch.push_back(ref);
                        hashShadowCaster(casterSignature, ref.index, shadowMesh, model);
                    }
                    casterCount = shadowCasterScratch.size();
                }
                {
                    uint64_t instancerSignature = 0;
                    const size_t instancerBatches = gatherInstancerShadowCasters(
                        shadowFrustum.planes, false, glm::vec3(0.0f), 0.0f, &instancerSignature);
                    if (instancerBatches > 0) {
                        casterSignature.u64(instancerSignature);
                        casterSignature.u64(instancerBatches);
                        if (!instancerState->shadowSignatureValid) casterSignature.valid = false;
                        casterCount += instancerBatches;
                    }
                }
                {
                    uint64_t terrainSignature = 0;
                    const size_t terrainBatches = gatherTerrainShadowCasters(
                        shadowFrustum.planes, false, glm::vec3(0.0f), 0.0f, &terrainSignature);
                    if (terrainBatches > 0) {
                        casterSignature.u64(terrainSignature);
                        casterSignature.u64(terrainBatches);
                        casterCount += terrainBatches;
                    }
                }
                finishShadowSignature(casterSignature, casterCount);
                if (casterSignature.valid && shadowMap.casterSignatureValid &&
                    shadowMap.casterSignature == casterSignature.hash) {
                    // Same texels a render would write, so later passes of this frame can
                    // take the same-frame path above.
                    shadowMap.renderedFrame=frameSerial; shadowMap.contentKey=contentKey;
                    if (activeStats) ++activeStats->shadowMapReuses;
                    continue;
                }
                shadowMap.renderedFrame=frameSerial; shadowMap.contentKey=contentKey;
                shadowMap.casterSignature = casterSignature.hash;
                shadowMap.casterSignatureValid = casterSignature.valid;
                if (activeStats) ++activeStats->shadowMapUpdates;

                directionalShadowDepthShader->use();
                directionalShadowDepthShader->setMat4("lightSpaceMatrix", light.shadowMatrix);

                glViewport(0, 0, shadowMap.resolution, shadowMap.resolution);
                glBindFramebuffer(GL_FRAMEBUFFER, shadowMap.fbo);
                glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, shadowMap.depthTexture, 0);
                SetDepthOnlyFramebufferDrawBuffer();
                glReadBuffer(GL_NONE);
                glClear(GL_DEPTH_BUFFER_BIT);

                if (optPass) {
                    // Already culled and LOD-tested by the gather above.
                    size_t queued = 0;
                    if (directionalShadowOpaque) {
                        directionalShadowOpaque->use();
                        directionalShadowOpaque->setMat4("lightSpaceMatrix", light.shadowMatrix);
                        for (const auto& caster : shadowCasterOptScratch) {
                            if (batchedCasterSlot(caster.first, directionalCasterBatch) != UINT32_MAX ||
                                shadowKindOf(caster.first) != 0) {
                                continue;
                            }
                            directionalShadowOpaque->setMat4("model", optState->cache[caster.first].model);
                            caster.second->draw();
                        }
                        directionalShadowDepthShader->use();
                    }
                    for (const auto& caster : shadowCasterOptScratch) {
                        const uint32_t batchSlot = batchedCasterSlot(caster.first, directionalCasterBatch);
                        if (batchSlot != UINT32_MAX) {
                            queueBatchedCaster(queued, batchSlot);
                            continue;
                        }
                        if (directionalShadowOpaque && shadowKindOf(caster.first) == 0) continue;
                        drawShadowCaster(directionalShadowDepthShader, caster.first, caster.second,
                                         optState->cache[caster.first].model);
                    }
                    if (queued > 0) {
                        directionalCasterBatch->use();
                        directionalCasterBatch->setMat4("lightSpaceMatrix", light.shadowMatrix);
                        optState->drawShadowBatch(queued);
                        noteBatchedCasters(queued);
                    }
                    flushProjectShadowCasters(false, directionalShadowDepthShader, light.shadowMatrix,
                                          glm::vec3(0.0f), 0.0f);
                    drawInstancerShadowCasters(false, directionalShadowDepthShader, light.shadowMatrix,
                                               glm::vec3(0.0f), 0.0f);
                    if (gatherTerrainShadowCasters(shadowFrustum.planes, false, glm::vec3(0.0f), 0.0f, nullptr) > 0) {
                        drawTerrainShadowCasters(false, directionalShadowDepthShader, light.shadowMatrix,
                                                 glm::vec3(0.0f), 0.0f);
                    }
                    continue;
                }
                if (directionalShadowOpaque) {
                    directionalShadowOpaque->use();
                    directionalShadowOpaque->setMat4("lightSpaceMatrix", light.shadowMatrix);
                    for (const ShadowCasterRef& caster : shadowCasterScratch) {
                        if (shadowKindOf(caster.index) != 0) continue;
                        directionalShadowOpaque->setMat4("model", caster.model);
                        caster.mesh->draw();
                    }
                    directionalShadowDepthShader->use();
                }
                for (const ShadowCasterRef& caster : shadowCasterScratch) {
                    if (directionalShadowOpaque && shadowKindOf(caster.index) == 0) continue;
                    drawShadowCaster(directionalShadowDepthShader, caster.index, caster.mesh, caster.model);
                }
                flushProjectShadowCasters(false, directionalShadowDepthShader, light.shadowMatrix,
                                      glm::vec3(0.0f), 0.0f);
                drawInstancerShadowCasters(false, directionalShadowDepthShader, light.shadowMatrix,
                                           glm::vec3(0.0f), 0.0f);
                if (gatherTerrainShadowCasters(shadowFrustum.planes, false, glm::vec3(0.0f), 0.0f, nullptr) > 0) {
                    drawTerrainShadowCasters(false, directionalShadowDepthShader, light.shadowMatrix,
                                             glm::vec3(0.0f), 0.0f);
                }
                continue;
            }

            ShadowCubeMap& shadowMap = shadowCubeMaps[light.sourceId];
            if (shadowMap.fbo == 0 || shadowMap.depthCube == 0 || shadowMap.resolution != light.shadowResolution) {
                releaseShadowCubeMap(shadowMap);
                if (optState) optState->releaseShadowCubeLayer(light.sourceId);

                glGenFramebuffers(1, &shadowMap.fbo);
                glGenTextures(1, &shadowMap.depthCube);
                shadowMap.resolution = light.shadowResolution;

                glBindTexture(GL_TEXTURE_CUBE_MAP, shadowMap.depthCube);
                for (int face = 0; face < 6; ++face) {
                    glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + face, 0, kShadowDepthInternalFormat,
                                 shadowMap.resolution, shadowMap.resolution, 0,
                                 GL_DEPTH_COMPONENT, GL_FLOAT, nullptr);
                }
                glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
                glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
                glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_R, GL_CLAMP_TO_EDGE);

                glBindFramebuffer(GL_FRAMEBUFFER, shadowMap.fbo);
                glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_CUBE_MAP_POSITIVE_X, shadowMap.depthCube, 0);
                SetDepthOnlyFramebufferDrawBuffer();
                glReadBuffer(GL_NONE);
                if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
                    std::cerr << "Failed to create shadow cubemap framebuffer for light " << light.sourceId << "\n";
                    releaseShadowCubeMap(shadowMap);
                    glBindFramebuffer(GL_FRAMEBUFFER, prevFbo);
                    continue;
                }
                glBindFramebuffer(GL_FRAMEBUFFER, prevFbo);
                glBindTexture(GL_TEXTURE_CUBE_MAP, 0);
            }

            if (shadowMap.fbo == 0 || shadowMap.depthCube == 0) continue;

            activeCubeShadowIds.insert(light.sourceId);
            shadowMap.lastUsedFrame = frameSerial;
            light.shadowFar = glm::max(light.shadowFar, 1.0f);
            light.shadowMapIndex = shadowSlot;
            light.shadowKind = 1;
            shadowTextures[shadowSlot] = shadowMap.depthCube;
            ++shadowSlot;
            const uint64_t contentKey=shadowContentKey(light);
            if (shadowGeometryReusable && frameSerial!=0 && shadowMap.renderedFrame==frameSerial && shadowMap.contentKey==contentKey) {
                if (activeStats) ++activeStats->shadowMapReuses;
                continue;
            }

            // Gather the casters in range once instead of once per face. Range is the only
            // test shared by all six faces; the optimized path's per-face frustum and LOD
            // tests are functions of the bounds hashed here.
            ShadowSignature casterSignature = beginShadowSignature(
                light, true, shadowMap.resolution, shadowDepthShader, cubeCasterBatch);
            const uint64_t lightKey = casterSignature.hash;
            size_t casterCount = 0;
            bool anyChangingCaster = false;
            bool onlyWindChanges = optPass != nullptr;   // among the casters that change every frame
            if (optPass) {
                OptimizationState::collectShadowCasters(*this, *optPass, sceneObjects);
                shadowCasterOptScratch.clear();
                optState->shadowCasterTags.clear();
                if (optState->shadowMotion.size() < optState->cache.size())
                    optState->shadowMotion.resize(optState->cache.size());
                for (const auto& caster : optPass->shadowCasters) {
                    if (RenderOwnerId(sceneObjects[caster.first]) == light.sourceId) continue;
                    const RenderOpt::CullBounds& b = optState->bounds[caster.first];
                    if (b.hasBounds) {
                        const glm::vec3 lightDelta = b.center - light.pos;
                        const float distanceSq = glm::dot(lightDelta, lightDelta);
                        const float maxDistance = light.shadowFar + b.radius;
                        if (distanceSq > maxDistance * maxDistance) continue;
                    }
                    shadowCasterOptScratch.push_back(caster);
                    auto& motion = optState->shadowMotion[caster.first];
                    const RenderOpt::CachedRenderable& posed = optState->cache[caster.first];
                    if (motion.objectId != posed.objectId || motion.bounds.hasBounds != b.hasBounds) {
                        // First sight is not movement: a loading scene settles straight into the cache.
                        motion = {posed.objectId, 0, posed.model, b};
                    } else if (motion.model != posed.model || motion.bounds.center != b.center ||
                               motion.bounds.extents != b.extents) {
                        const glm::mat4& from = motion.model;
                        float drift = glm::length(glm::vec3(posed.model * glm::vec4(posed.localCenter, 1.0f) -
                                                            from * glm::vec4(posed.localCenter, 1.0f)));
                        for (int axis = 0; axis < 3; ++axis)
                            drift += glm::length(glm::vec3(posed.model[axis] - from[axis])) *
                                     std::abs(posed.localExtents[axis]);
                        if (!b.hasBounds || !posed.hasLocalBounds || !(drift <= kShadowCasterStillDistance))
                            motion = {posed.objectId, frameSerial, posed.model, b};
                    }

                    ShadowSignature own;
                    const bool sampledBefore = shadowSignatureSampledTextures;
                    shadowSignatureSampledTextures = false;
                    hashShadowCaster(own, caster.first, caster.second, motion.model);
                    own.vec3(motion.bounds.center);
                    own.f32(motion.bounds.radius);
                    own.vec3(motion.bounds.extents);
                    own.u64((static_cast<uint64_t>(b.hasBounds) << 1) |
                        (batchedCasterSlot(caster.first, cubeCasterBatch) != UINT32_MAX ? 1u : 0u));
                    casterSignature.u64(own.hash);
                    if (!own.valid) {
                        casterSignature.valid = false;
                        // Project shader casters sway with the wind; their other inputs are hashed.
                        if (!(shadowKindOf(caster.first) & 0x1FEu) || caster.second->isDynamic() ||
                            caster.second->usesBones()) onlyWindChanges = false;
                    }

                    OptimizationState::ShadowCasterTag tag;
                    tag.key = own.hash;
                    tag.sampled = shadowSignatureSampledTextures;
                    tag.changing = !own.valid || (motion.movedFrame != 0 &&
                        frameSerial - motion.movedFrame < kShadowCasterSettleFrames);
                    anyChangingCaster = anyChangingCaster || tag.changing;
                    optState->shadowCasterTags.push_back(tag);
                    shadowSignatureSampledTextures = shadowSignatureSampledTextures || sampledBefore;
                }
                casterCount = shadowCasterOptScratch.size();
            } else {
                shadowCasterScratch.clear();
                for (const auto& obj : sceneObjects) {
                    if (!IsObjectEnabledInHierarchy(obj) || !DrawsOwnMesh(obj)) continue;
                    if (obj.renderType == RenderType::Mirror) continue;
                    if (obj.renderType == RenderType::Sprite) continue;
                    if (RenderOwnerId(obj) == light.sourceId) continue;
                    bool isUiCanvas3D = obj.hasUI && obj.ui.type == UIElementType::Canvas && obj.ui.renderIn3D;
                    if (isUiCanvas3D) continue;
                    if (obj.hasSkeletalAnimation && obj.skeletal.enabled) continue;

                    Mesh* shadowMesh = selectMeshForObject(obj);
                    if (!shadowMesh) continue;
                    glm::mat4 model = buildModelMatrix(obj);
                    glm::vec3 boundsCenter(0.0f);
                    float boundsRadius = 0.0f;
                    const bool hasBounds = TryComputeObjectCullSphere(obj, model, boundsCenter, boundsRadius);
                    if (hasBounds) {
                        glm::vec3 lightDelta = boundsCenter - light.pos;
                        float maxDistance = light.shadowFar + boundsRadius;
                        if (glm::dot(lightDelta, lightDelta) > maxDistance * maxDistance) {
                            continue;
                        }
                    }
                    ShadowCasterRef ref;
                    ref.index = static_cast<uint32_t>(sceneObjects.indexOf(&obj));
                    ref.mesh = shadowMesh;
                    ref.model = model;
                    ref.hasBounds = hasBounds;
                    ref.boundsCenter = boundsCenter;
                    ref.boundsRadius = boundsRadius;
                    shadowCasterScratch.push_back(ref);
                    hashShadowCaster(casterSignature, ref.index, shadowMesh, model);
                }
                casterCount = shadowCasterScratch.size();
            }
            // Instancer and terrain casters are gathered per face and stay on the single-layer path.
            bool layerable = optPass && anyChangingCaster && ShadowLayersEnabled();
            const bool perObjectCastersValid = casterSignature.valid;
            {
                uint64_t instancerSignature = 0;
                const size_t instancerBatches = gatherInstancerShadowCasters(
                    instancerAllPlanes, true, light.pos, light.shadowFar, &instancerSignature);
                if (instancerBatches > 0) {
                    layerable = false;
                    casterSignature.u64(instancerSignature);
                    casterSignature.u64(instancerBatches);
                    if (!instancerState->shadowSignatureValid) casterSignature.valid = false;
                    onlyWindChanges = false;
                    casterCount += instancerBatches;
                }
            }
            {
                uint64_t terrainSignature = 0;
                const size_t terrainBatches = gatherTerrainShadowCasters(
                    instancerAllPlanes, true, light.pos, light.shadowFar, &terrainSignature);
                if (terrainBatches > 0) {
                    layerable = false;
                    casterSignature.u64(terrainSignature);
                    casterSignature.u64(terrainBatches);
                    casterCount += terrainBatches;
                }
            }
            finishShadowSignature(casterSignature, casterCount);
            if (casterSignature.valid && shadowMap.casterSignatureValid &&
                shadowMap.casterSignature == casterSignature.hash) {
                shadowMap.renderedFrame=frameSerial; shadowMap.contentKey=contentKey;
                if (activeStats) ++activeStats->shadowMapReuses;
                continue;
            }
            if (onlyWindChanges && !perObjectCastersValid && ShadowWindInterval() > 0.0) {
                const double now = glfwGetTime();
                const auto last = optState->shadowWindTime.find(light.sourceId);
                const double age = last != optState->shadowWindTime.end() ? now - last->second : 1e9;
                // An equal signature means nothing but the wind moved. Lights take turns while
                // none is overdue, so they do not all redraw on the same frame.
                if (shadowMap.casterSignature == casterSignature.hash && age >= 0.0 &&
                    (age < ShadowWindInterval() ||
                     (windRefreshes > 0 && age < 2.0 * ShadowWindInterval()))) {
                    shadowMap.renderedFrame=frameSerial; shadowMap.contentKey=contentKey;
                    if (activeStats) ++activeStats->shadowMapReuses;
                    continue;
                }
                optState->shadowWindTime[light.sourceId] = now;
                ++windRefreshes;
            }
            shadowMap.renderedFrame=frameSerial; shadowMap.contentKey=contentKey;
            shadowMap.casterSignature = casterSignature.hash;
            shadowMap.casterSignatureValid = casterSignature.valid;
            if (activeStats) ++activeStats->shadowMapUpdates;

            const float shadowNearPlane = 0.1f;
            glm::mat4 shadowProj = glm::perspective(glm::radians(90.0f), 1.0f, shadowNearPlane, light.shadowFar);
            std::array<glm::mat4, 6> shadowViews = {
                glm::lookAt(light.pos, light.pos + glm::vec3(1.0f, 0.0f, 0.0f),  glm::vec3(0.0f, -1.0f, 0.0f)),
                glm::lookAt(light.pos, light.pos + glm::vec3(-1.0f, 0.0f, 0.0f), glm::vec3(0.0f, -1.0f, 0.0f)),
                glm::lookAt(light.pos, light.pos + glm::vec3(0.0f, 1.0f, 0.0f),  glm::vec3(0.0f, 0.0f, 1.0f)),
                glm::lookAt(light.pos, light.pos + glm::vec3(0.0f, -1.0f, 0.0f), glm::vec3(0.0f, 0.0f, -1.0f)),
                glm::lookAt(light.pos, light.pos + glm::vec3(0.0f, 0.0f, 1.0f),  glm::vec3(0.0f, -1.0f, 0.0f)),
                glm::lookAt(light.pos, light.pos + glm::vec3(0.0f, 0.0f, -1.0f), glm::vec3(0.0f, -1.0f, 0.0f))
            };

            // Which faces each caster touches. A caster used to be drawn into all six faces
            // whenever it was in range; most only reach one to three.
            if (!optPass) {
                std::array<FrustumPlanes, 6> faceFrusta;
                for (int face = 0; face < 6; ++face) {
                    faceFrusta[face] = BuildFrustumPlanes(shadowProj * shadowViews[face]);
                }
                for (ShadowCasterRef& caster : shadowCasterScratch) {
                    if (!caster.hasBounds) { caster.faceMask = 0x3F; continue; }
                    uint8_t mask = 0;
                    for (int face = 0; face < 6; ++face) {
                        if (SphereInsideFrustum(faceFrusta[face], caster.boundsCenter, caster.boundsRadius)) {
                            mask = static_cast<uint8_t>(mask | (1u << face));
                        }
                    }
                    caster.faceMask = mask;
                }
            }

            shadowDepthShader->use();
            shadowDepthShader->setVec3("lightPos", light.pos);
            shadowDepthShader->setFloat("farPlane", light.shadowFar);

            glViewport(0, 0, shadowMap.resolution, shadowMap.resolution);
            glBindFramebuffer(GL_FRAMEBUFFER, shadowMap.fbo);

            const auto casterTouchesFace = [&](uint32_t objectIndex, const FrustumPlanes& faceFrustum) {
                const RenderOpt::CullBounds& b = optState->bounds[objectIndex];
                if (!b.hasBounds) return true;
                const glm::vec3 lightDelta = b.center - light.pos;
                const float distanceSq = glm::dot(lightDelta, lightDelta);
                const float maxDistance = light.shadowFar + b.radius;
                if (distanceSq > maxDistance * maxDistance) return false;
                if (optPass->plan.cpuCulling &&
                    (!RenderOpt::SphereInsidePlanes(faceFrustum.planes, b.center, b.radius) ||
                     !RenderOpt::AabbInsidePlanes(faceFrustum.planes, b.center, b.extents))) {
                    return false;
                }
                if (optPass->plan.lod) {
                    // A 90 degree face: one texel spans 2 * distance / resolution.
                    const float texelsAtUnitDistance = 0.5f * static_cast<float>(shadowMap.resolution);
                    const float distance = std::sqrt(distanceSq);
                    if (distance > b.radius &&
                        2.0f * b.radius * texelsAtUnitDistance / distance < 1.0f) {
                        return false;
                    }
                }
                return true;
            };

            if (optPass) {
                // A light that itself moves gains nothing from a static layer; it starts being
                // split on the first frame its own inputs match the previous update's.
                const auto known = optState->shadowCubeLayers.find(light.sourceId);
                const bool lightSettled = known != optState->shadowCubeLayers.end() &&
                                          known->second.lightKey == lightKey;
                if (layerable) {
                    OptimizationState::ShadowCubeLayer& created = optState->shadowCubeLayers[light.sourceId];
                    if (created.lightKey != lightKey) created.staticValid.fill(false);
                    created.lightKey = lightKey;
                    if (lightSettled && created.fbo == 0 && created.resolution == 0) {
                        created.resolution = shadowMap.resolution;   // set even on failure: one attempt per map
                        glGenFramebuffers(1, &created.fbo);
                        glGenTextures(1, &created.depthCube);
                        glBindTexture(GL_TEXTURE_CUBE_MAP, created.depthCube);
                        for (int face = 0; face < 6; ++face) {
                            glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + face, 0, kShadowDepthInternalFormat,
                                         created.resolution, created.resolution, 0,
                                         GL_DEPTH_COMPONENT, GL_FLOAT, nullptr);
                        }
                        glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                        glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
                        glBindTexture(GL_TEXTURE_CUBE_MAP, 0);
                        glBindFramebuffer(GL_FRAMEBUFFER, created.fbo);
                        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
                                               GL_TEXTURE_CUBE_MAP_POSITIVE_X, created.depthCube, 0);
                        SetDepthOnlyFramebufferDrawBuffer();
                        glReadBuffer(GL_NONE);
                        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
                            glDeleteFramebuffers(1, &created.fbo);
                            glDeleteTextures(1, &created.depthCube);
                            created.fbo = 0;
                            created.depthCube = 0;
                        }
                        glBindFramebuffer(GL_FRAMEBUFFER, shadowMap.fbo);
                    }
                }
                const auto layerIt = optState->shadowCubeLayers.find(light.sourceId);
                if (layerable && lightSettled && layerIt->second.fbo != 0) {
                    OptimizationState::ShadowCubeLayer& layer = layerIt->second;
                    const auto drawLayerCasters = [&](const FrustumPlanes& faceFrustum, const glm::mat4& faceMatrix,
                                                      bool changing) {
                        size_t queued = 0;
                        for (size_t i = 0; i < shadowCasterOptScratch.size(); ++i) {
                            if (optState->shadowCasterTags[i].changing != changing) continue;
                            const auto& caster = shadowCasterOptScratch[i];
                            if (!casterTouchesFace(caster.first, faceFrustum)) continue;
                            const uint32_t batchSlot = batchedCasterSlot(caster.first, cubeCasterBatch);
                            if (batchSlot != UINT32_MAX) {
                                queueBatchedCaster(queued, batchSlot);
                                continue;
                            }
                            drawShadowCaster(shadowDepthShader, caster.first, caster.second,
                                             optState->cache[caster.first].model);
                        }
                        if (queued > 0) {
                            cubeCasterBatch->use();
                            cubeCasterBatch->setMat4("lightSpaceMatrix", faceMatrix);
                            cubeCasterBatch->setVec3("lightPos", light.pos);
                            cubeCasterBatch->setFloat("farPlane", light.shadowFar);
                            optState->drawShadowBatch(queued);
                            noteBatchedCasters(queued);
                            shadowDepthShader->use();
                        }
                        flushProjectShadowCasters(true, shadowDepthShader, faceMatrix, light.pos, light.shadowFar);
                    };
                    for (int face = 0; face < 6; ++face) {
                        const glm::mat4 faceMatrix = shadowProj * shadowViews[face];
                        const FrustumPlanes faceFrustum = BuildFrustumPlanes(faceMatrix);
                        ShadowSignature faceSignature;
                        bool faceChanging = false;
                        bool faceSampled = false;
                        for (size_t i = 0; i < shadowCasterOptScratch.size(); ++i) {
                            const OptimizationState::ShadowCasterTag& tag = optState->shadowCasterTags[i];
                            if (tag.changing && faceChanging) continue;
                            if (!casterTouchesFace(shadowCasterOptScratch[i].first, faceFrustum)) continue;
                            if (tag.changing) { faceChanging = true; continue; }
                            faceSignature.u64(tag.key);
                            faceSampled = faceSampled || tag.sampled;
                        }
                        if (faceSampled) faceSignature.u64(textureCacheGeneration);

                        const GLenum faceTarget = GL_TEXTURE_CUBE_MAP_POSITIVE_X + face;
                        const size_t f = static_cast<size_t>(face);
                        const bool staticCurrent = layer.staticValid[f] && layer.staticKey[f] == faceSignature.hash;
                        if (staticCurrent && !faceChanging && layer.liveIsStatic[f]) continue;

                        shadowDepthShader->setMat4("lightSpaceMatrix", faceMatrix);
                        glBindFramebuffer(GL_FRAMEBUFFER, layer.fbo);
                        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, faceTarget, layer.depthCube, 0);
                        if (!staticCurrent) {
                            glClear(GL_DEPTH_BUFFER_BIT);
                            drawLayerCasters(faceFrustum, faceMatrix, false);
                            layer.staticKey[f] = faceSignature.hash;
                            layer.staticValid[f] = true;
                        }
                        glBindFramebuffer(GL_FRAMEBUFFER, shadowMap.fbo);
                        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, faceTarget, shadowMap.depthCube, 0);
                        glBindFramebuffer(GL_READ_FRAMEBUFFER, layer.fbo);
                        glBlitFramebuffer(0, 0, shadowMap.resolution, shadowMap.resolution,
                                          0, 0, shadowMap.resolution, shadowMap.resolution,
                                          GL_DEPTH_BUFFER_BIT, GL_NEAREST);
                        glBindFramebuffer(GL_FRAMEBUFFER, shadowMap.fbo);
                        if (faceChanging) drawLayerCasters(faceFrustum, faceMatrix, true);
                        layer.liveIsStatic[f] = !faceChanging;
                    }
                    continue;
                }
                // The single-layer path below replaces every live face.
                if (layerIt != optState->shadowCubeLayers.end()) layerIt->second.liveIsStatic.fill(false);
            }

            for (int face = 0; face < 6; ++face) {
                glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
                                       GL_TEXTURE_CUBE_MAP_POSITIVE_X + face, shadowMap.depthCube, 0);
                SetDepthOnlyFramebufferDrawBuffer();
                glReadBuffer(GL_NONE);
                glClear(GL_DEPTH_BUFFER_BIT);
                shadowDepthShader->setMat4("lightSpaceMatrix", shadowProj * shadowViews[face]);

                if (optPass) {
                    // The legacy loop only range-tests casters, so every caster in range is
                    // drawn into all six faces. CPU culling also tests each face's frustum.
                    FrustumPlanes faceFrustum{};
                    if (optPass->plan.cpuCulling) {
                        faceFrustum = BuildFrustumPlanes(shadowProj * shadowViews[face]);
                    }
                    size_t queued = 0;
                    for (const auto& caster : shadowCasterOptScratch) {
                        if (!casterTouchesFace(caster.first, faceFrustum)) continue;
                        const uint32_t batchSlot = batchedCasterSlot(caster.first, cubeCasterBatch);
                        if (batchSlot != UINT32_MAX) {
                            queueBatchedCaster(queued, batchSlot);
                            continue;
                        }
                        drawShadowCaster(shadowDepthShader, caster.first, caster.second,
                                         optState->cache[caster.first].model);
                    }
                    if (queued > 0) {
                        cubeCasterBatch->use();
                        cubeCasterBatch->setMat4("lightSpaceMatrix", shadowProj * shadowViews[face]);
                        cubeCasterBatch->setVec3("lightPos", light.pos);
                        cubeCasterBatch->setFloat("farPlane", light.shadowFar);
                        optState->drawShadowBatch(queued);
                        noteBatchedCasters(queued);
                        shadowDepthShader->use();   // the next face sets its matrix on this
                    }
                    // Leaves shadowDepthShader bound again, as the next face expects.
                    flushProjectShadowCasters(true, shadowDepthShader, shadowProj * shadowViews[face],
                                          light.pos, light.shadowFar);
                    if (gatherInstancerShadowCasters(BuildFrustumPlanes(shadowProj * shadowViews[face]).planes,
                                                     true, light.pos, light.shadowFar, nullptr) > 0) {
                        drawInstancerShadowCasters(true, shadowDepthShader, shadowProj * shadowViews[face],
                                                   light.pos, light.shadowFar);
                    }
                    if (gatherTerrainShadowCasters(BuildFrustumPlanes(shadowProj * shadowViews[face]).planes,
                                                   true, light.pos, light.shadowFar, nullptr) > 0) {
                        drawTerrainShadowCasters(true, shadowDepthShader, shadowProj * shadowViews[face],
                                                 light.pos, light.shadowFar);
                    }
                    continue;
                }

                for (const ShadowCasterRef& caster : shadowCasterScratch) {
                    if ((caster.faceMask & (1u << face)) == 0) continue;
                    drawShadowCaster(shadowDepthShader, caster.index, caster.mesh, caster.model);
                }
                flushProjectShadowCasters(true, shadowDepthShader, shadowProj * shadowViews[face],
                                      light.pos, light.shadowFar);
                if (gatherInstancerShadowCasters(BuildFrustumPlanes(shadowProj * shadowViews[face]).planes,
                                                 true, light.pos, light.shadowFar, nullptr) > 0) {
                    drawInstancerShadowCasters(true, shadowDepthShader, shadowProj * shadowViews[face],
                                               light.pos, light.shadowFar);
                }
                if (gatherTerrainShadowCasters(BuildFrustumPlanes(shadowProj * shadowViews[face]).planes,
                                               true, light.pos, light.shadowFar, nullptr) > 0) {
                    drawTerrainShadowCasters(true, shadowDepthShader, shadowProj * shadowViews[face],
                                             light.pos, light.shadowFar);
                }
            }
        }

        glBindFramebuffer(GL_FRAMEBUFFER, prevFbo);
        glViewport(prevViewport[0], prevViewport[1], prevViewport[2], prevViewport[3]);
        if (blendWasEnabled) glEnable(GL_BLEND); else glDisable(GL_BLEND);
        if (!depthWasEnabled) glDisable(GL_DEPTH_TEST); else glEnable(GL_DEPTH_TEST);
        if (!polyOffsetWasEnabled) glDisable(GL_POLYGON_OFFSET_FILL);
        if (!cullWasEnabled) glDisable(GL_CULL_FACE);
        else {
            glEnable(GL_CULL_FACE);
            glCullFace(cullModeBefore);
        }
    }

    // Free a map only once no view has used it for a while. Mirrors and the texel-splat
    // sprite pass render with shadows off; freeing on their absence made the main view
    // re-create every shadow texture and FBO and re-render every map, every frame.
    constexpr uint64_t kShadowMapGraceFrames = 120;
    auto shadowMapExpired = [&](uint64_t lastUsedFrame) {
        return frameSerial == 0 || frameSerial > lastUsedFrame + kShadowMapGraceFrames;
    };
    for (auto it = shadowCubeMaps.begin(); it != shadowCubeMaps.end(); ) {
        if (activeCubeShadowIds.find(it->first) == activeCubeShadowIds.end() &&
            shadowMapExpired(it->second.lastUsedFrame)) {
            releaseShadowCubeMap(it->second);
            if (optState) optState->releaseShadowCubeLayer(it->first);
            it = shadowCubeMaps.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = shadowDirectionalMaps.begin(); it != shadowDirectionalMaps.end(); ) {
        if (activeDirectionalShadowIds.find(it->first) == activeDirectionalShadowIds.end() &&
            shadowMapExpired(it->second.lastUsedFrame)) {
            releaseDirectionalShadowMap(it->second);
            it = shadowDirectionalMaps.erase(it);
        } else {
            ++it;
        }
    }

    GLboolean cullFace = glIsEnabled(GL_CULL_FACE);
    GLint prevCullMode = GL_BACK;
    glGetIntegerv(GL_CULL_FACE_MODE, &prevCullMode);
    GLboolean blendEnabled = glIsEnabled(GL_BLEND);
    GLboolean depthMask = GL_TRUE;
    glGetBooleanv(GL_DEPTH_WRITEMASK, &depthMask);
    bool currentBlendEnabled = (blendEnabled == GL_TRUE);
    bool currentDepthMask = (depthMask == GL_TRUE);
    GLint prevFrontFace = GL_CCW;
    glGetIntegerv(GL_FRONT_FACE, &prevFrontFace);
    glEnable(GL_CULL_FACE);
    glCullFace(GL_BACK);
    applyFrontFace(true);
    bool currentCullFaceEnabled = true;
    // Mirrored transforms (negative scale on an odd number of axes) reverse triangle
    bool currentFrontFaceCCW = true;

    for (int slot = 0; slot < kMaxShadowMaps; ++slot) {
        glActiveTexture(GL_TEXTURE3 + slot);
        glBindTexture(GL_TEXTURE_CUBE_MAP, shadowTextures[slot]);
    }
#if !MODULARITY_OPENGL_ES
    if (ShadowCompareSupported()) {
        if (shadowCompareSampler == 0) {
            glGenSamplers(1, &shadowCompareSampler);
            glSamplerParameteri(shadowCompareSampler, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glSamplerParameteri(shadowCompareSampler, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glSamplerParameteri(shadowCompareSampler, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glSamplerParameteri(shadowCompareSampler, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            glSamplerParameteri(shadowCompareSampler, GL_TEXTURE_WRAP_R, GL_CLAMP_TO_EDGE);
            glSamplerParameteri(shadowCompareSampler, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
            glSamplerParameteri(shadowCompareSampler, GL_TEXTURE_COMPARE_FUNC, GL_LEQUAL);
        }
        for (int slot = 0; slot < kMaxShadowMaps; ++slot) {
            glActiveTexture(GL_TEXTURE0 + kShadowCompareUnit + slot);
            glBindTexture(GL_TEXTURE_CUBE_MAP, shadowTextures[slot]);
            glBindSampler(kShadowCompareUnit + slot, shadowCompareSampler);
        }
    }
#endif
    for (int slot = 0; slot < kMaxShadowMaps; ++slot) {
        glActiveTexture(GL_TEXTURE7 + slot);
        glBindTexture(GL_TEXTURE_2D, shadowDirectionalTextures[slot]);
    }
    glActiveTexture(GL_TEXTURE0);

    // Captures and shadows above use ordinary shaders and framebuffers. Only
    // camera geometry below uses the two-view variants.
    if (stereoPass) {
        stereoState->geometryActive = true;
        defaultShader = stereoState->multiviewDefault;
    }
    bool skyboxPending = false;
    if (drawSkybox && camera.solidBackground) {
        glClearColor(camera.backgroundColor.r, camera.backgroundColor.g,
                     camera.backgroundColor.b, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
    } else if (drawSkybox) {
        skyboxPending = true;
    }
    const std::string emptyPath;
    using RenderItem = SceneRenderItem;
    // The optimized path keeps its draw list between frames; the legacy list is rebuilt
    // (and reallocated) every pass, exactly as it always was.
    std::vector<RenderItem> legacyDrawItems;
    std::vector<RenderItem>& drawItems = optPass ? optPass->items : legacyDrawItems;
    if (optPass) {
        OptimizationState::buildQueue(*this, *optPass, sceneObjects, optPassStats);
    } else {
        MODU_PROFILE_SCOPE("Renderer::BuildRenderQueue", ProfilerSampleCategory::RenderDetail);
        rebuildStaticMergeBatches(sceneObjects);

        auto combineHash = [](uint64_t seed, uint64_t value) {
            seed ^= value + 0x9e3779b97f4a7c15ull + (seed << 6) + (seed >> 2);
            return seed;
        };
        auto buildOpaqueSortKey = [&](const std::string& vert,
                                      const std::string& frag,
                                      const std::string& material,
                                      const std::string& albedo,
                                      const std::string& overlay,
                                      const std::string& normal) {
            uint64_t key = 1469598103934665603ull;
            key = combineHash(key, HashStringFNV1a(vert));
            key = combineHash(key, HashStringFNV1a(frag));
            key = combineHash(key, HashStringFNV1a(material));
            key = combineHash(key, HashStringFNV1a(albedo));
            key = combineHash(key, HashStringFNV1a(overlay));
            key = combineHash(key, HashStringFNV1a(normal));
            return key;
        };

        drawItems.reserve(sceneObjects.size() + staticMergeBatches.size());

        const bool cullingMaskAllowsAll = (camera.cullingMask == 0xFFFFFFFFu) &&
                                          texelSplatPass == TexelSplatPass::None;

        auto gatherRenderItemsInto = [&](size_t beginIndex, size_t endIndex, std::vector<RenderItem>& localItems) {

            for (size_t objIndex = beginIndex; objIndex < endIndex; ++objIndex) {
                const auto& obj = sceneObjects[objIndex];
                if (!IsObjectEnabledInHierarchy(obj)) continue;
                if (!cullingMaskAllowsAll &&
                    (camera.cullingMask & (1u << (static_cast<uint32_t>(obj.layer) & 31u))) == 0u) continue;
                if (!texelSplatAllowsObject(obj)) continue;
                if (obj.hasRenderer && obj.renderType == RenderType::Mirror &&
                    (!drawMirrorObjects || obj.id == mirrorPassSkipId)) continue;
                if (!DrawsOwnMesh(obj)) continue;
                if (cullingMaskAllowsAll &&
                    staticMergeSourceIds.find(obj.id) != staticMergeSourceIds.end()) continue;

                glm::mat4 model = buildModelMatrix(obj);
                glm::vec3 boundsCenter(0.0f);
                float boundsRadius = 0.0f;
                const bool hasBounds = !IsNeverCulled(obj) &&
                                       TryComputeObjectCullSphere(obj, model, boundsCenter, boundsRadius);
                if (hasBounds && !SphereInsideFrustum(frustum, boundsCenter, boundsRadius)) {
                    continue;
                }

                Mesh* mesh = selectMeshForObject(obj);
                if (!mesh) continue;

                RenderItem item;
                item.obj = &obj;
                item.mesh = mesh;
                item.model = model;
                item.sortCenter = obj.position;
                item.depthSortCenter = hasBounds ? boundsCenter : obj.position;
                item.vertPath = &obj.vertexShaderPath;
                item.fragPath = &obj.fragmentShaderPath;
                item.material = obj.material;
                item.materialPath = &obj.materialPath;
                item.albedoTexturePath = &obj.albedoTexturePath;
                item.overlayTexturePath = &obj.overlayTexturePath;
                item.normalMapPath = &obj.normalMapPath;
                item.metallicRoughnessMapPath = &obj.metallicRoughnessMapPath;
                item.metallicMapPath = &obj.metallicMapPath;
                item.roughnessMapPath = &obj.roughnessMapPath;
                item.opacityMapPath = &obj.opacityMapPath;
                item.emissiveMapPath = &obj.emissiveMapPath;
                item.occlusionMapPath = &obj.occlusionMapPath;
                item.heightMapPath = &obj.heightMapPath;
                item.useOverlay = obj.useOverlay;
                item.boneLimit = obj.skeletal.maxBones;
                item.availableBones = static_cast<int>(obj.skeletal.finalMatrices.size());
                bool needsFallback = obj.hasSkeletalAnimation && obj.skeletal.enabled &&
                                     obj.skeletal.allowCpuFallback &&
                                     item.boneLimit > 0 && item.availableBones > item.boneLimit;
                item.wantsGpuSkinning = obj.hasSkeletalAnimation && obj.skeletal.enabled &&
                                        obj.skeletal.useGpuSkinning && !needsFallback;
                if (item.wantsGpuSkinning && item.vertPath->empty()) {
                    item.vertPath = &skinnedVertPath;
                }
                // Mirrors the optimized builder (fillObjectItem).
                const ProjectModel projectModel = ResolveProjectModel(obj);
                if (projectModel != ProjectModel::None) {
                    const ProjectPrograms& projectPrograms = GetProjectPrograms(projectModel);
                    item.vertPath = &projectPrograms.vert;
                    item.fragPath = &projectPrograms.frag;
                    item.projectModel = static_cast<uint8_t>(projectModel);
                }
                item.isUiCanvas3D = obj.hasUI && obj.ui.type == UIElementType::Canvas && obj.ui.renderIn3D;
                item.uiSortingOrder = item.isUiCanvas3D ? obj.ui.sortingOrder : 0;
                item.requiresBlending = (projectModel == ProjectModel::None && item.material.alpha < 0.999f) || item.isUiCanvas3D;
                item.unlit = obj.renderType == RenderType::Mirror || obj.renderType == RenderType::Sprite || item.isUiCanvas3D;
                item.doubleSided =
                    obj.renderType == RenderType::Sprite ||
                    obj.renderType == RenderType::Mirror ||
                    ProfileTwoSided(projectModel);
                glm::vec3 viewSpaceCenter = glm::vec3(view * glm::vec4(item.depthSortCenter, 1.0f));
                item.cameraDepth = -viewSpaceCenter.z;
                glm::vec3 toCamera = item.depthSortCenter - camera.position;
                item.cameraDistanceSq = glm::dot(toCamera, toCamera);
                localItems.push_back(std::move(item));
            }
        };
        auto gatherRenderItemsRange = [&](size_t beginIndex, size_t endIndex) {
            std::vector<RenderItem> localItems;
            localItems.reserve(endIndex > beginIndex ? (endIndex - beginIndex) : 0);
            gatherRenderItemsInto(beginIndex, endIndex, localItems);
            return localItems;
        };

        const unsigned int hardwareThreads = std::thread::hardware_concurrency();
        const size_t minItemsPerTask = 2048;
        const size_t maxTaskCountByWork = std::max<size_t>(1, sceneObjects.size() / minItemsPerTask);
        const size_t taskCount = (hardwareThreads > 4 && sceneObjects.size() >= minItemsPerTask * 2)
            ? std::min<size_t>(hardwareThreads, maxTaskCountByWork)
            : 1;

        if (taskCount <= 1) {
            // Straight into drawItems: keeps the reserve above instead of building a second
            // N-item vector and move-assigning it.
            gatherRenderItemsInto(0, sceneObjects.size(), drawItems);
        } else {
            std::vector<std::future<std::vector<RenderItem>>> gatherFutures;
            gatherFutures.reserve(taskCount);
            const size_t chunkSize = (sceneObjects.size() + taskCount - 1) / taskCount;

            for (size_t taskIndex = 0; taskIndex < taskCount; ++taskIndex) {
                const size_t beginIndex = taskIndex * chunkSize;
                if (beginIndex >= sceneObjects.size()) {
                    break;
                }
                const size_t endIndex = std::min(sceneObjects.size(), beginIndex + chunkSize);
                gatherFutures.push_back(std::async(std::launch::async,
                    [&, beginIndex, endIndex]() {
                        return gatherRenderItemsRange(beginIndex, endIndex);
                    }));
            }

            for (auto& future : gatherFutures) {
                std::vector<RenderItem> chunkItems = future.get();
                drawItems.insert(drawItems.end(),
                                 std::make_move_iterator(chunkItems.begin()),
                                 std::make_move_iterator(chunkItems.end()));
            }
        }

        for (const auto& batch : staticMergeBatches) {
            if (!cullingMaskAllowsAll) break;
            if (!batch.mesh) continue;
            if (batch.boundsRadius > 0.0f &&
                !SphereInsideFrustum(frustum, batch.boundsCenter, batch.boundsRadius)) {
                continue;
            }

            RenderItem item;
            item.staticBatch = &batch;
            item.mesh = batch.mesh.get();
            item.model = glm::mat4(1.0f);
            item.sortCenter = batch.boundsCenter;
            item.depthSortCenter = batch.boundsCenter;
            item.vertPath = &batch.vertPath;
            item.fragPath = &batch.fragPath;
            item.material = batch.material;
            item.materialPath = &batch.materialPath;
            item.albedoTexturePath = &batch.albedoTexturePath;
            item.overlayTexturePath = &batch.overlayTexturePath;
            item.normalMapPath = &batch.normalMapPath;
            item.metallicRoughnessMapPath = &batch.metallicRoughnessMapPath;
            item.metallicMapPath = &batch.metallicMapPath;
            item.roughnessMapPath = &batch.roughnessMapPath;
            item.opacityMapPath = &batch.opacityMapPath;
            item.emissiveMapPath = &batch.emissiveMapPath;
            item.occlusionMapPath = &batch.occlusionMapPath;
            item.heightMapPath = &batch.heightMapPath;
            item.useOverlay = batch.useOverlay;
            item.requiresBlending = item.material.alpha < 0.999f;
            item.unlit = batch.unlit;
            item.doubleSided = batch.doubleSided;
            glm::vec3 viewSpaceCenter = glm::vec3(view * glm::vec4(item.depthSortCenter, 1.0f));
            item.cameraDepth = -viewSpaceCenter.z;
            glm::vec3 toCamera = item.depthSortCenter - camera.position;
            item.cameraDistanceSq = glm::dot(toCamera, toCamera);
            drawItems.push_back(std::move(item));
        }

        auto classifyAlphaBehavior = [&](RenderItem& item) {
            if (item.requiresBlending) {
                item.sortOpaque = false;
                return;
            }

            if (item.projectModel == 0 && item.albedoTexturePath && !item.albedoTexturePath->empty()) {
                if (Texture* tex = getTexture(*item.albedoTexturePath, item.material.textureFilter)) {
                    if (tex->UsesAlphaBlending()) {
                        item.requiresBlending = true;
                    }
                }
            }

            item.sortOpaque = !item.requiresBlending;
            if (item.sortOpaque) {
                item.opaqueSortKey = buildOpaqueSortKey(
                    item.vertPath ? *item.vertPath : emptyPath,
                    item.fragPath ? *item.fragPath : emptyPath,
                    item.materialPath ? *item.materialPath : emptyPath,
                    item.albedoTexturePath ? *item.albedoTexturePath : emptyPath,
                    item.overlayTexturePath ? *item.overlayTexturePath : emptyPath,
                    item.normalMapPath ? *item.normalMapPath : emptyPath);
            }
        };

        for (RenderItem& item : drawItems) {
            classifyAlphaBehavior(item);
        }

        {
            MODU_PROFILE_SCOPE("Renderer::MaterialSorting", ProfilerSampleCategory::RenderDetail);
            if (drawItems.size() > 1) {
                // Sort small keys, then move each item once. RenderItem carries a full material
                // copy (well over 1 KB), and sorting the items themselves moved every one of them
                // O(log N) times. Same order as before: same comparison, stable on ties.
                struct DrawSortKey {
                    uint64_t opaqueKey;
                    float cameraDepth;
                    float cameraDistanceSq;
                    int id;
                    uint32_t index;
                    bool opaque;
                };
                std::vector<DrawSortKey> sortKeys(drawItems.size());
                for (size_t i = 0; i < drawItems.size(); ++i) {
                    const RenderItem& it = drawItems[i];
                    sortKeys[i] = {it.opaqueSortKey, it.cameraDepth, it.cameraDistanceSq,
                                   it.obj ? it.obj->id : -1, static_cast<uint32_t>(i), it.sortOpaque};
                }
                std::stable_sort(sortKeys.begin(), sortKeys.end(),
                                 [](const DrawSortKey& a, const DrawSortKey& b) {
                                     if (a.opaque != b.opaque) return a.opaque > b.opaque;
                                     if (!a.opaque) {
                                         if (a.cameraDepth != b.cameraDepth) {
                                             return a.cameraDepth > b.cameraDepth;
                                         }
                                         if (a.cameraDistanceSq != b.cameraDistanceSq) {
                                             return a.cameraDistanceSq > b.cameraDistanceSq;
                                         }
                                         return a.id < b.id;
                                     }
                                     if (a.opaqueKey != b.opaqueKey) return a.opaqueKey < b.opaqueKey;
                                     return a.id < b.id;
                                 });
                bool alreadySorted = true;
                for (size_t i = 0; i < sortKeys.size(); ++i) {
                    if (sortKeys[i].index != i) { alreadySorted = false; break; }
                }
                if (!alreadySorted) {
                    std::vector<RenderItem> sortedItems;
                    sortedItems.reserve(drawItems.size());
                    for (const DrawSortKey& key : sortKeys) {
                        sortedItems.push_back(std::move(drawItems[key.index]));
                    }
                    drawItems.swap(sortedItems);
                }

                std::vector<size_t> canvasSlots;
                for (size_t i = 0; i < drawItems.size(); ++i) {
                    if (!drawItems[i].sortOpaque && drawItems[i].isUiCanvas3D) {
                        canvasSlots.push_back(i);
                    }
                }
                if (canvasSlots.size() > 1) {
                    std::vector<RenderItem> canvasItems;
                    canvasItems.reserve(canvasSlots.size());
                    for (size_t slot : canvasSlots) {
                        canvasItems.push_back(drawItems[slot]);
                    }
                    std::stable_sort(canvasItems.begin(), canvasItems.end(),
                                     [](const RenderItem& a, const RenderItem& b) {
                                         return a.uiSortingOrder < b.uiSortingOrder;
                                     });
                    for (size_t i = 0; i < canvasSlots.size(); ++i) {
                        drawItems[canvasSlots[i]] = canvasItems[i];
                    }
                }
            }
        }
        if (activeStats) {
            activeStats->visibleRenderables += static_cast<int>(drawItems.size());
        }
    }

    // Instancer components: cull each instancer's instances for this view and add one leader
    // item per template mesh. They join the instance groups in instanceState->prepare() below.
    {
        bool anyInstancerObject = false;
        for (const SceneObject& candidate : sceneObjects) {
            if (candidate.hasInstancer) { anyInstancerObject = true; break; }
        }
        if (!anyInstancerObject && streamedTerrain) {
            for (const SceneObject& candidate : *streamedTerrain) {
                if (candidate.hasInstancer && candidate.instancer.instanceCount() > 0) { anyInstancerObject = true; break; }
            }
        }
        if (texelSplatPass == TexelSplatPass::Sprites) anyInstancerObject = false;
        if (anyInstancerObject) {
            MODU_PROFILE_SCOPE("Renderer::InstancerGather", ProfilerSampleCategory::RenderDetail);
            if (!instancerState) instancerState = std::make_unique<InstancerState>();
            instancerState->streamed = streamedTerrain;
            instancerState->gather(*this, sceneObjects, camera.position, frustum.planes, camera.cullingMask,
                                   nullptr, instancerState->viewPool, instancerState->viewBatches, nullptr);
            const size_t appended = instancerState->appendItems(*this, sceneObjects, view, camera.position, drawItems);
            if (activeStats) activeStats->visibleRenderables += static_cast<int>(appended);
        } else if (instancerState) {
            instancerState->viewBatches.clear();
            instancerState->viewPool.clear();
        }
    }

    // Terrain components: cull + LOD their chunks for this view and add one leader item each.
    {
        bool anyTerrainObject = streamedTerrain && !streamedTerrain->empty();
        for (const SceneObject& candidate : sceneObjects) {
            if (anyTerrainObject) break;
            if (candidate.hasTerrain) { anyTerrainObject = true; break; }
        }
        if (oceanParams.enabled) anyTerrainObject = true;
        if (texelSplatPass == TexelSplatPass::Sprites) anyTerrainObject = false;
        if (anyTerrainObject) {
            MODU_PROFILE_SCOPE("Renderer::TerrainGather", ProfilerSampleCategory::RenderDetail);
            if (!terrainState) terrainState = std::make_unique<TerrainState>();
            terrainState->streamed = streamedTerrain;
            terrainState->gather(*this, allObjects, camera.position, frustum.planes, camera.cullingMask,
                                 nullptr, terrainState->viewPool, terrainState->viewBatches, nullptr);
            terrainState->viewPlanes = frustum.planes;
            terrainState->haveViewPlanes = true;
            glActiveTexture(GL_TEXTURE0);
            terrainState->prepareSurfaces(*this, allObjects, terrainState->viewBatches);
            const size_t appended = terrainState->appendItems(*this, allObjects, view, camera.position, drawItems);
            if (activeStats) activeStats->visibleRenderables += static_cast<int>(appended);
            // Grass and pond water ride on the terrain's batches (RenderGrass.cpp).
            terrainState->prepareVegetation(allObjects, terrainState->viewBatches);
            glActiveTexture(GL_TEXTURE0);
            terrainState->appendVegetationItems(allObjects, view, camera.position, !reflectionCapturePass, drawItems);
            terrainState->billboards = billboardParams;
            if (billboardParams.enabled && !reflectionCapturePass) {
                terrainState->prepareBillboards(allObjects, terrainState->viewBatches);
                glActiveTexture(GL_TEXTURE0);
                terrainState->appendBillboardItems(allObjects, view, camera.position, drawItems);
            }
            terrainState->ocean = oceanParams;
            if (oceanParams.enabled && !reflectionCapturePass && (streamedTerrain || !sceneObjects.empty())) {
                terrainState->prepareOcean();
                glActiveTexture(GL_TEXTURE0);
                const SceneObject& anyObject = (streamedTerrain && !streamedTerrain->empty()) ? (*streamedTerrain)[0] : sceneObjects.front();
                terrainState->appendOceanItem(anyObject, view, camera.position, drawItems);
            }
        } else if (terrainState) {
            terrainState->viewBatches.clear();
            terrainState->viewPool.clear();
        }
    }

    GLint currentActiveTexture = GL_TEXTURE0;
    // Covers every 2D material unit (0-19: albedo through the separate metallic,
    // roughness and opacity maps on 17-19), so an unchanged map costs no GL call.
    std::array<GLuint, 20> boundTexture2D;
    boundTexture2D.fill(std::numeric_limits<GLuint>::max());
    // Reflection cube on unit 11; only this loop binds that unit.
    GLuint boundReflectionCube = std::numeric_limits<GLuint>::max();
    auto bindTexture2D = [&](GLenum unit, GLuint textureId) {
        int slot = static_cast<int>(unit - GL_TEXTURE0);
        if (slot >= 0 && slot < static_cast<int>(boundTexture2D.size()) &&
            boundTexture2D[slot] == textureId) {
            return;
        }
        if (currentActiveTexture != static_cast<GLint>(unit)) {
            glActiveTexture(unit);
            currentActiveTexture = static_cast<GLint>(unit);
            Runtime2DCountStateBind();
        }
        glBindTexture(GL_TEXTURE_2D, textureId);
        Runtime2DCountTextureBind();
        if (slot >= 0 && slot < static_cast<int>(boundTexture2D.size())) {
            boundTexture2D[slot] = textureId;
        }
    };

    auto flushPendingSkybox = [&]() {
        if (!skyboxPending) return;
        skyboxPending = false;
        if (stereoPass) {
            // Keep the sky behind transparent geometry, but after opaque depth
            // exists so indoor/occluded pixels avoid expensive sky/cloud shading.
            stereoState->geometryActive = false;
            defaultShader = stereoState->monoDefault;
            for (int eye = 0; eye < 2; ++eye) {
                if (stereoState->eyes[eye].solidBackground) continue;
                glBindFramebuffer(GL_FRAMEBUFFER, stereoState->layers[eye]);
                renderSkybox(stereoState->views[eye], stereoState->projections[eye]);
            }
            glBindFramebuffer(GL_FRAMEBUFFER, stereoState->framebuffer);
            stereoState->geometryActive = true;
            defaultShader = stereoState->multiviewDefault;
        } else if (camera.orthographic) {
            const float aspect = static_cast<float>(std::max(1, width)) /
                                 static_cast<float>(std::max(1, height));
            renderSkybox(view, glm::perspective(glm::radians(glm::clamp(fovDeg, 1.0f, 179.0f)),
                                                aspect, nearPlane, farPlane));
        } else if (skyProjectionOverride) {
            // Mirror reflection pass: the sky rebuilds its rays from the inverse projection,
            // which the oblique near plane would skew, and its full-screen triangle is wound
            // counter-clockwise whatever the pass's winding.
            GLint frontFace = GL_CCW;
            glGetIntegerv(GL_FRONT_FACE, &frontFace);
            glFrontFace(GL_CCW);
            renderSkybox(view, *skyProjectionOverride);
            glFrontFace(static_cast<GLenum>(frontFace));
        } else {
            renderSkybox(view, proj);
        }
        boundTexture2D[0] = 0;
        boundTexture2D[1] = 0;
        boundTexture2D[2] = 0;
        currentActiveTexture = GL_TEXTURE0;
    };

    struct LightUniformNameCache {
        std::array<std::string, kMaxLights> type;
        std::array<std::string, kMaxLights> dir;
        std::array<std::string, kMaxLights> pos;
        std::array<std::string, kMaxLights> color;
        std::array<std::string, kMaxLights> intensity;
        std::array<std::string, kMaxLights> range;
        std::array<std::string, kMaxLights> innerCos;
        std::array<std::string, kMaxLights> outerCos;
        std::array<std::string, kMaxLights> areaSize;
        std::array<std::string, kMaxLights> areaFade;
        std::array<std::string, kMaxLights> shadowMap;
        std::array<std::string, kMaxLights> shadowKind;
        std::array<std::string, kMaxLights> shadowMode;
        std::array<std::string, kMaxLights> shadowBias;
        std::array<std::string, kMaxLights> shadowSoftness;
        std::array<std::string, kMaxLights> shadowFar;
        std::array<std::string, kMaxLights> shadowMatrix;
        std::array<std::string, kMaxLights> shadowOpacity;
        std::array<std::string, kMaxLights> shadowOpacityFade;
    };
    static const LightUniformNameCache kLightNames = []() {
        LightUniformNameCache names;
        for (size_t i = 0; i < kMaxLights; ++i) {
            const std::string idx = "[" + std::to_string(i) + "]";
            names.type[i] = "lightTypeArr" + idx;
            names.dir[i] = "lightDirArr" + idx;
            names.pos[i] = "lightPosArr" + idx;
            names.color[i] = "lightColorArr" + idx;
            names.intensity[i] = "lightIntensityArr" + idx;
            names.range[i] = "lightRangeArr" + idx;
            names.innerCos[i] = "lightInnerCosArr" + idx;
            names.outerCos[i] = "lightOuterCosArr" + idx;
            names.areaSize[i] = "lightAreaSizeArr" + idx;
            names.areaFade[i] = "lightAreaFadeArr" + idx;
            names.shadowMap[i] = "lightShadowMapArr" + idx;
            names.shadowKind[i] = "lightShadowKindArr" + idx;
            names.shadowMode[i] = "lightShadowModeArr" + idx;
            names.shadowBias[i] = "lightShadowBiasArr" + idx;
            names.shadowSoftness[i] = "lightShadowSoftnessArr" + idx;
            names.shadowFar[i] = "lightShadowFarArr" + idx;
            names.shadowMatrix[i] = "lightShadowMatrixArr" + idx;
            names.shadowOpacity[i] = "lightShadowOpacityArr" + idx;
            names.shadowOpacityFade[i] = "lightShadowOpacityFadeArr" + idx;
        }
        return names;
    }();

    Shader* currentShader = nullptr;
    // Active reflection probes, collected once per pass. The per-item lookup used to walk
    // every scene object for every draw item (O(items x objects) per pass).
    struct ActiveReflectionProbe {
        glm::vec3 position;
        float range;
        float intensity;
        unsigned int cube;
    };
    std::vector<ActiveReflectionProbe> activeReflectionProbes;
    if (!reflectionCastTargets.empty()) {
        for (const SceneObject& probeObj : sceneObjects) {
            if (!probeObj.hasReflectionCast || !probeObj.reflectionCast.enabled || !IsObjectEnabledInHierarchy(probeObj)) continue;
            auto targetIt = reflectionCastTargets.find(probeObj.id);
            if (targetIt == reflectionCastTargets.end() || targetIt->second.cube == 0 || !targetIt->second.hasCapture) continue;
            activeReflectionProbes.push_back({probeObj.position,
                                              std::max(0.01f, probeObj.reflectionCast.blendDistance),
                                              probeObj.reflectionCast.intensity,
                                              targetIt->second.cube});
        }
    }
    auto findReflectionCastForItem = [&](const RenderItem& item, float& outIntensity) -> unsigned int {
        outIntensity = 0.0f;
        if (activeReflectionProbes.empty()) return 0;
        float bestDistSq = std::numeric_limits<float>::max();
        unsigned int bestCube = 0;
        float bestIntensity = 0.0f;
        for (const ActiveReflectionProbe& probe : activeReflectionProbes) {
            const glm::vec3 delta = item.sortCenter - probe.position;
            const float distSq = glm::dot(delta, delta);
            const float range = probe.range;
            if (distSq > range * range || distSq >= bestDistSq) continue;
            bestDistSq = distSq;
            bestCube = probe.cube;
            const float distance = std::sqrt(std::max(0.0f, distSq));
            bestIntensity = probe.intensity * glm::clamp(1.0f - distance / range, 0.0f, 1.0f);
        }
        outIntensity = bestIntensity;
        return bestCube;
    };

    bool giActiveThisPass = false;
#if !MODULARITY_OPENGL_ES
    // The baked grid replaces the live volume outright; free the volume's video memory
    // (it is rebuilt if the bake is switched off again, and the bake re-creates it).
    if (bakedGiPass && voxelGI.resolution != 0 && !giBakeRunning) releaseVoxelGI();
    if (skybox && !bakedGiPass && (!reflectionCapturePass || (mirrorPassEnv.active && mirrorPassEnv.gi)) &&
        texelSplatPass != TexelSplatPass::Sprites && giSupported()) {
        const SkyboxSettings& giSky = skybox->getSettings();
        if (giSky.giEnabled && giSky.giIntensity > 0.0f) {
            // The volume is lit with this view's lights; RenderVoxelGI.cpp only
            // re-injects when they actually differ from the last injection.
            voxelGI.lights.clear();
            for (size_t i = 0; i < lights.size() && i < kMaxLights; ++i) {
                const auto& l = lights[i];
                VoxelGILight gl;
                gl.type = l.type;
                gl.dir = l.dir;
                gl.pos = l.pos;
                gl.color = l.color;
                gl.intensity = l.intensity;
                gl.range = l.range;
                gl.inner = l.inner;
                gl.outer = l.outer;
                gl.shadowMapIndex = l.shadowMapIndex;
                gl.shadowKind = l.shadowKind;
                gl.shadowBias = l.shadowBias;
                gl.shadowFar = l.shadowFar;
                gl.shadowMatrix = l.shadowMatrix;
                voxelGI.lights.push_back(gl);
            }
            giActiveThisPass = updateVoxelGI(camera, sceneObjects, giSky, width, height, proj * view);

            // Screen-space gather: a depth/normal pre-pass of what this view actually sees,
            // at a fraction of its resolution, then one cone trace per pre-pass pixel. The
            // surface shader upsamples it instead of tracing for every shaded fragment.
            giScreenActiveThisPass = false;
            // Mirrors trace per fragment: the screen-space targets are sized to the view.
            if (giActiveThisPass && giSky.giScreenSpace && !stereoPass && !reflectionCapturePass &&
                texelSplatPass == TexelSplatPass::None && voxelGIScreenSupported()) {
                const float scale = std::clamp(giSky.giScreenScale, 0.25f, 1.0f);
                const int sw = std::max(1, static_cast<int>(std::ceil(static_cast<float>(width) * scale)));
                const int sh = std::max(1, static_cast<int>(std::ceil(static_cast<float>(height) * scale)));
                Shader* prepass = getShader(giPrepassVertPath, giPrepassFragPath);
                Shader* trace = getShader(postVertPath, giScreenFragPath);
                const bool shadersOk = prepass && prepass->ID != 0 && prepass != defaultShader &&
                                       trace && trace->ID != 0 && trace != defaultShader;
                if (shadersOk && ensureGIScreenTargets(sw, sh)) {
                    MODU_PROFILE_SCOPE("GI Screen Pass", ProfilerSampleCategory::RenderDetail);
                    GLint prevFbo = 0, prevViewport[4] = {0, 0, 0, 0}, prevProgram = 0, prevDepthFunc = GL_LESS;
                    GLfloat prevClear[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                    GLboolean prevDepthMask = GL_TRUE;
                    GLboolean prevColorMask[4] = {GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE};
                    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &prevFbo);
                    glGetIntegerv(GL_VIEWPORT, prevViewport);
                    glGetIntegerv(GL_CURRENT_PROGRAM, &prevProgram);
                    glGetIntegerv(GL_DEPTH_FUNC, &prevDepthFunc);
                    glGetFloatv(GL_COLOR_CLEAR_VALUE, prevClear);
                    glGetBooleanv(GL_DEPTH_WRITEMASK, &prevDepthMask);
                    glGetBooleanv(GL_COLOR_WRITEMASK, prevColorMask);
                    const GLboolean prevDepthTest = glIsEnabled(GL_DEPTH_TEST);
                    const GLboolean prevCull = glIsEnabled(GL_CULL_FACE);
                    const GLboolean prevBlend = glIsEnabled(GL_BLEND);
                    const GLboolean prevScissor = glIsEnabled(GL_SCISSOR_TEST);

                    const glm::mat4 viewProj = proj * view;
                    const glm::vec3 viewForward = glm::normalize(camera.front);
                    glBindFramebuffer(GL_FRAMEBUFFER, giScreen.geomFbo);
                    glViewport(0, 0, sw, sh);
                    glDisable(GL_SCISSOR_TEST);
                    glEnable(GL_DEPTH_TEST);
                    glDepthFunc(GL_LESS);
                    glDepthMask(GL_TRUE);
                    glDisable(GL_BLEND);
                    glDisable(GL_CULL_FACE);
                    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
                    glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
                    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
                    const bool timeThisView = true;   // whichever view ran the pass last
                    if (timeThisView) gpuSpanBegin(giPrepassSpan);
                    prepass->use();
                    prepass->setMat4("viewProj", viewProj);
                    prepass->setVec3("viewPos", camera.position);
                    prepass->setVec3("viewForward", viewForward);
                    const auto prepassDraw = [&](const glm::mat4& model, Mesh* mesh) {
                        prepass->setMat4("model", model);
                        prepass->setMat3("normalMatrix", glm::transpose(glm::inverse(glm::mat3(model))));
                        recordMeshDraw();
                        mesh->draw();
                    };
                    for (const RenderItem& item : drawItems) {
                        // Terrain, grass, water and instancer parts are not in the pre-pass;
                        // their pixels miss the upsample and trace for themselves.
                        if (item.instancerBatch >= 0 || item.terrainBatch >= 0 || item.grassBatch >= 0 ||
                            item.waterBatch >= 0 || item.oceanItem || item.billboardBatch >= 0) continue;
                        if (item.multiDrawBatch >= 0 && optState) {
                            const auto& md = optState->multiDraw;
                            const auto& batch = md.batches[static_cast<size_t>(item.multiDrawBatch)];
                            for (uint32_t slot = batch.firstSlot; slot < batch.firstSlot + batch.slotCount; ++slot) {
                                const uint32_t objectIndex = md.slotObject[slot];
                                const RenderOpt::CullBounds& b = optState->bounds[objectIndex];
                                if (b.hasBounds && !RenderOpt::SphereInsidePlanes(frustum.planes, b.center, b.radius)) {
                                    continue;
                                }
                                if (Mesh* mesh = OptimizationState::meshFor(*this, sceneObjects[objectIndex])) {
                                    prepassDraw(optState->cache[objectIndex].model, mesh);
                                }
                            }
                            continue;
                        }
                        if (item.mesh == nullptr || !item.sortOpaque || item.isUiCanvas3D) continue;
                        prepassDraw(item.model, item.mesh);
                    }

                    if (timeThisView) {
                        gpuSpanEnd(giPrepassSpan);
                        gpuSpanBegin(giTraceSpan);
                    }
                    traceGIScreen(trace, viewProj, camera.position, viewForward, giSky);
                    if (timeThisView) gpuSpanEnd(giTraceSpan);
                    if (timeThisView) {
                        static const bool logSpans = std::getenv("MODU_GI_LOG") != nullptr;
                        static int spanLogCounter = 0;
                        if (logSpans && ++spanLogCounter % 120 == 0) {
                            std::cerr << "[VoxelGI] gpu prepass " << giPrepassSpan.ms << " ms, trace "
                                      << giTraceSpan.ms << " ms, view " << primaryViewSpan.ms << " ms ("
                                      << sw << "x" << sh << ")\n";
                        }
                    }

                    glUseProgram(static_cast<GLuint>(prevProgram));
                    glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(prevFbo));
                    glViewport(prevViewport[0], prevViewport[1], prevViewport[2], prevViewport[3]);
                    glClearColor(prevClear[0], prevClear[1], prevClear[2], prevClear[3]);
                    glDepthFunc(static_cast<GLenum>(prevDepthFunc));
                    glDepthMask(prevDepthMask);
                    glColorMask(prevColorMask[0], prevColorMask[1], prevColorMask[2], prevColorMask[3]);
                    if (prevDepthTest) glEnable(GL_DEPTH_TEST); else glDisable(GL_DEPTH_TEST);
                    if (prevCull) glEnable(GL_CULL_FACE); else glDisable(GL_CULL_FACE);
                    if (prevBlend) glEnable(GL_BLEND); else glDisable(GL_BLEND);
                    if (prevScissor) glEnable(GL_SCISSOR_TEST); else glDisable(GL_SCISSOR_TEST);

                    glActiveTexture(GL_TEXTURE0 + 24);
                    glBindTexture(GL_TEXTURE_2D, giScreen.giTex);
                    glActiveTexture(GL_TEXTURE0 + 25);
                    glBindTexture(GL_TEXTURE_2D, giScreen.geomTex);
                    glActiveTexture(GL_TEXTURE0);
                    giScreenViewport = glm::vec4(prevViewport[0], prevViewport[1], prevViewport[2], prevViewport[3]);
                    giScreenForward = viewForward;
                    giScreenActiveThisPass = true;
                }
            }
        } else {
            giScreenActiveThisPass = false;
        }
    } else {
        giScreenActiveThisPass = false;
    }
#endif
    struct MaterialUniformCache {
        bool valid = false;
        bool unlit = false;
        glm::vec3 materialColor{0.0f};
        float materialAlpha = 0.0f;
        float ambientStrength = 0.0f;
        float specularStrength = 0.0f;
        float shininess = 0.0f;
        float normalMapIntensity = 0.0f;
        float mixAmount = 0.0f;
        float scrollSpeed = -1.0f;
        glm::vec2 scrollDirection{0.0f};
        glm::vec3 cloudColor{-1.0f};
        glm::vec3 cloudSkyColor{-1.0f};
        float cloudScale = -1.0f;
        float cloudCoverage = -1.0f;
        float cloudSoftness = -1.0f;
        int cloudDetail = -1;
        float cloudSpeed = -1.0f;
        float cloudWarp = -1.0f;
        float cloudHighlight = -1.0f;
        float cloudStars = -1.0f;
        float cloudHorizon = -1.0f;
        glm::vec4 uvTransform{0.0f};
        glm::vec4 uvRect{0.0f};
        bool useSkinning = false;
        int boneCount = -1;
        int bakedDetail = -1;
        bool hasOverlay = false;
        bool mirrorSurface = false;
        bool hasNormalMap = false;
        bool usePbr = false;
        float pbrMetallic = -1.0f;
        float pbrRoughness = -1.0f;
        float occlusionStrength = -1.0f;
        glm::vec3 emissionColor{-1.0f};
        float emissionStrength = -1.0f;
        bool hasMetallicRoughnessMap = false;
        bool hasMetallicMap = false;
        bool hasRoughnessMap = false;
        bool hasOpacityMap = false;
        float alphaCutoff = -1.0f;
        bool hasEmissiveMap = false;
        bool hasOcclusionMap = false;
        bool hasHeightMap = false;
        float heightScale = -1.0f;
        int parallaxSteps = -1;
        bool parallaxInvertHeight = false;
        bool hasReflectionCast = false;
        float reflectionIntensity = 0.0f;
        int reflectionIsProbe = -1;
        float reflectionMaxLod = -1.0f;
        int reflectionBoxProjection = -1;
        glm::vec3 reflectionProbePos{0.0f};
        glm::vec3 reflectionBoxMin{0.0f};
        glm::vec3 reflectionBoxMax{0.0f};
        float clearcoat = -1.0f;
        float clearcoatRoughness = -1.0f;
        int wetnessReceive = -1;
        float reflectionFadeStart = -1.0f;
        float reflectionFadeEnd = -1.0f;
        bool fogEnabled = false;
        // Spawn / despawn effect uniform state (-1 = unknown).
        int fxActive = -1;
        int fogMode = -1;
        glm::vec3 fogColor{0.0f};
        float fogStart = -1.0f;
        float fogEnd = -1.0f;
        float fogDensity = -1.0f;
        float fogHeight = 0.0f;
        float fogHeightFalloff = -1.0f;
        // program switch, so a freshly bound project shader program always gets a full upload.
        bool projectValid = false;
        MaterialShaderParameters project;
        int projectHasBranchAxis = -1;
        int projectHasWindData = -1;
    } matCache;
    auto invalidateMatCache = [&]() { matCache = MaterialUniformCache{}; };
    // A texture-transparent pixel at least this opaque goes into the depth buffer before
    // its item's colour is blended (see the depth prepass in the loop). Half coverage is
    // the cut that keeps the worst case smallest: hiding what is behind a pixel errs by
    // (1 - alpha), drawing it on top instead errs by alpha.
    constexpr float kTransparentDepthCutoff = 0.5f;
    // The prepass leans on the shader discarding below alphaCutoff; a shader that
    // ignores it would write depth for its whole quad, invisible parts included.
    // Asked once per shader per pass: glGetUniformLocation is a driver round-trip.
    std::array<std::pair<const Shader*, bool>, 8> cutoffShaders{};
    size_t cutoffShaderCount = 0;
    auto shaderHonorsAlphaCutoff = [&](const Shader* s) {
        for (size_t k = 0; k < cutoffShaderCount; ++k) {
            if (cutoffShaders[k].first == s) return cutoffShaders[k].second;
        }
        const bool honors = glGetUniformLocation(s->ID, "alphaCutoff") >= 0;
        if (cutoffShaderCount < cutoffShaders.size()) {
            cutoffShaders[cutoffShaderCount++] = {s, honors};
        }
        return honors;
    };
    // The legacy loop copies the sky settings (two heap strings) for every draw; the
    // optimized path reads them in place. Same values either way.
    static const SkyboxSettings kNoSkySettings{};
    const SkyboxSettings* passSkySettings =
        optPass ? (skybox ? &skybox->getSettings() : &kNoSkySettings) : nullptr;
    // `lights` plus the baked ones without shadows, for shaders that know nothing of the bake
    // (project foliage, grass): they would turn black otherwise. Built here because the shadow
    // passes above have filled in the live lights' shadow maps.
    std::vector<LightUniform> lightsWithBaked;
    if (!bakedCandidates.empty() && lights.size() < activeLightLimit) {
        // Directional lights first: how far away their object stands means nothing.
        std::sort(bakedCandidates.begin(), bakedCandidates.end(), [](const LightCandidate& a, const LightCandidate& b) {
            const bool da = a.light.type == 0, db = b.light.type == 0;
            if (da != db) return da;
            return a.distSq != b.distSq ? a.distSq < b.distSq : a.id < b.id;
        });
        lightsWithBaked = lights;
        for (LightCandidate& c : bakedCandidates) {
            if (lightsWithBaked.size() >= activeLightLimit) break;
            c.light.castShadows = false;
            c.light.shadowMode = 0;
            lightsWithBaked.push_back(c.light);
        }
    }
    // Closed right after the loop rather than at the end of the function.
    std::optional<ProfilerScope> submissionScope;
    submissionScope.emplace("Renderer::Submission", ProfilerSampleCategory::RenderDetail);
    {
        ProfilerScope reflectionScope("Submission::ReflectionLookup", ProfilerSampleCategory::RenderDetail);
        // Every item, Standard ones included: instance groups key on the probe they read.
        // Same lookup the forward loop would make per item, done before grouping.
        for (auto& item : drawItems) {
            if (bakedGiPass && !bakeAreas.empty()) {
                item.bakeArea = item.staticBatch ? item.staticBatch->bakeArea
                    : item.instancerBatch >= 0 ? bakeAreaAt(item.sortCenter)
                    : item.obj ? bakeAreaFor(*item.obj) : bakeAreaAt(item.sortCenter);
            }
            if (bakedGiPass && bakedDetailLoaded) {
                item.bakeDetail = item.staticBatch ? item.staticBatch->bakeDetail
                    : item.instancerBatch < 0 && item.obj && usesBakedDetail(*item.obj);
            }
            if (!item.reflectionResolved) {
                item.reflectionCube=findReflectionCastForItem(item,item.reflectionIntensity);
                item.reflectionResolved=true;
            }
        }
    }
    {
        ProfilerScope prepareScope("Submission::InstanceGroups", ProfilerSampleCategory::RenderDetail);
        instanceState->prepare(*this, drawItems);
    }
    bool projectDepthUsed = false;
    // Opt-in project depth stages share the exact forward vertex program, so
    // animated cutouts can shade only their nearest surviving layer. Projects
    // supply the mask stage; arbitrary custom alpha rules are never guessed.
    for (const RenderItem& item : drawItems) {
        if (item.instanceGroup < 0 || item.instanceFollower || !item.obj) continue;
        const auto& profile = GetMaterialShaderProfile(item.projectModel);
        if (!profile.cutout || profile.textureArrays || profile.depthFrag.empty()) continue;
        ProfilerScope depthScope("Submission::CutoutDepth", ProfilerSampleCategory::RenderDetail);
        Shader* depthProgram = getShader(profile.instancedVert, profile.depthFrag);
        if (!depthProgram || depthProgram == defaultShader || !depthProgram->ID) continue;
        depthProgram->use();
        uploadStereoUniforms(depthProgram);
        depthProgram->setMat4("view", view);
        depthProgram->setMat4("projection", proj);
        depthProgram->setVec4("uvRect", BuildSpriteUvRect(*item.obj));
        depthProgram->setVec4("uvTransform", BuildSurfaceUvTransform(item.obj, item.material));
        depthProgram->setVec4("sceneWind", glm::vec4(sceneWind.direction, sceneWind.strength));
        depthProgram->setFloat("sceneWindTurbulence", sceneWind.turbulence);
        depthProgram->setFloat("sceneTime", sceneWind.time);
        depthProgram->setBool("meshHasAuxiliaryStreams", item.mesh->hasAuxiliaryStreams());
        depthProgram->setBool("meshHasAuxiliaryAxis", item.mesh->getUV2Components() >= 3);
        // Same fade as the forward draw, or the GL_EQUAL depth test would reject its leaves.
        UploadCtiLodFade(depthProgram, item.instancerBatch >= 0 && instancerState
            ? &instancerState->viewBatches[static_cast<size_t>(item.instancerBatch)].lodFade : nullptr,
            camera.position);
        const MaterialShaderParameters* lastParameters = nullptr;
        UploadProjectMaterialUniforms(depthProgram, item.material.shaderParameters, lastParameters);
        Texture* albedo = item.obj->albedoTexturePath.empty() ? texture1
            : getTexture(item.obj->albedoTexturePath, item.material.textureFilter, true);
        Texture* opacity = item.obj->opacityMapPath.empty() ? nullptr
            : getTexture(item.obj->opacityMapPath, item.material.textureFilter, true);
        bindTexture2D(GL_TEXTURE0, albedo ? albedo->GetID() : debugWhiteTexture);
        bindTexture2D(GL_TEXTURE1, opacity ? opacity->GetID() : debugWhiteTexture);
        depthProgram->setInt("texture1", 0);
        depthProgram->setInt("opacityMap", 1);
        depthProgram->setBool("hasOpacityMap", opacity != nullptr);
        depthProgram->setFloat("alphaCutoff", item.material.alphaCutoff > 0.0f
            ? std::clamp(item.material.alphaCutoff, 0.0f, 1.0f) : 0.5f);
        glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
        glDepthMask(GL_TRUE);
        glDepthFunc(GL_LESS);
        glDisable(GL_BLEND);
        if (item.doubleSided) glDisable(GL_CULL_FACE); else glEnable(GL_CULL_FACE);
        applyFrontFace(glm::determinant(glm::mat3(item.model)) >= 0.0f);
        recordMeshDraw();
        instanceState->draw(item.instanceGroup);
        instanceState->groups[static_cast<size_t>(item.instanceGroup)].depthPrepassed = true;
        projectDepthUsed = true;
    }
    if (projectDepthUsed) {
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        applyFrontFace(currentFrontFaceCCW);
        if (currentCullFaceEnabled) glEnable(GL_CULL_FACE); else glDisable(GL_CULL_FACE);
        if (currentBlendEnabled) glEnable(GL_BLEND); else glDisable(GL_BLEND);
        glDepthMask(currentDepthMask ? GL_TRUE : GL_FALSE);
        glDepthFunc(GL_LESS);
        glActiveTexture(GL_TEXTURE0);
        currentActiveTexture = GL_TEXTURE0;
    }
    GLenum currentSurfaceDepthFunction = GL_LESS;
    // Items are sorted by shader, so consecutive items nearly always resolve the same
    // (vert, frag) pair. getShader builds about six strings per call; resolve once per run.
    std::string memoShaderVert, memoShaderFrag;
    bool memoShaderMultiview = false;
    Shader* memoShader = nullptr;
    auto resolveItemShader = [&](const std::string& vertPath, const std::string& fragPath) -> Shader* {
        const bool multiview = stereoState && stereoState->geometryActive;
        if (memoShader && multiview == memoShaderMultiview &&
            vertPath == memoShaderVert && fragPath == memoShaderFrag) {
            return memoShader;
        }
        memoShader = getShader(vertPath, fragPath);
        memoShaderVert = vertPath;
        memoShaderFrag = fragPath;
        memoShaderMultiview = multiview;
        return memoShader;
    };
    // Swaps a program built from the standard surface shader for a variant without the features
    // this scene leaves off. The full program stays loaded and takes over the moment one of them
    // is needed, or for the single objects that need one.
    struct SurfaceVariant { Shader* base; Shader* variant; bool plainPbr; };
    std::vector<SurfaceVariant> surfaceVariants;
    bool useSurfaceVariants = false;
    std::string surfaceVariantDefines;
    bool noLiveLights = false;
    if (optPass && SurfaceVariantsEnabled()) {
        const SkyboxSettings& featureSky = SkySettingsOrDefault(skybox);
        uint32_t features = 0;
        if (skybox && featureSky.fogEnabled) features |= kSurfaceFog;
        if (sceneHasAreaLights) features |= kSurfaceAreaLights;
        if (shadowContactHardening) features |= kSurfaceContactHardening;
        if (giActiveThisPass || (skybox && featureSky.giEnabled && !bakedGiPass)) features |= kSurfaceLiveGI;
        if (surfaceWetness > 0.0f) features |= kSurfaceWet;
        if (bakedGiPass && bakedDetailLoaded) features |= kSurfaceBakedDetail;
        // With every light baked, the light loop and its shadow filtering only cost registers.
        if (!lights.empty()) optState->surfaceLightsHold = kSurfaceLightsHoldPasses;
        else if (optState->surfaceLightsHold > 0) --optState->surfaceLightsHold;
        if (optState->surfaceLightsHold > 0) features |= kSurfaceLights;
        if (!activeReflectionProbes.empty() ||
            (skybox && skyboxReflectionTarget.cube != 0 &&
             (featureSky.environmentReflections || featureSky.environmentLightingIntensity > 0.001f))) {
            features |= kSurfaceReflections;
        }
        if (features != optState->surfaceFeatures) {
            optState->surfaceFeatures = features;
            optState->surfaceFeaturePasses = 0;
        } else if (optState->surfaceFeaturePasses < kSurfaceFeatureSettlePasses) {
            ++optState->surfaceFeaturePasses;
        }
        useSurfaceVariants = optState->surfaceFeaturePasses >= kSurfaceFeatureSettlePasses &&
                             !(features & kSurfaceWet);
        if (useSurfaceVariants) {
            surfaceVariantDefines = "MODU_LEAN";
            if (!(features & kSurfaceFog)) surfaceVariantDefines += ",MODU_NO_FOG";
            if (!(features & kSurfaceAreaLights)) surfaceVariantDefines += ",MODU_NO_AREA_LIGHTS";
            if (!(features & kSurfaceContactHardening)) surfaceVariantDefines += ",MODU_NO_CONTACT_HARDENING";
            if (!(features & kSurfaceLiveGI)) surfaceVariantDefines += ",MODU_NO_GI";
            if (!(features & kSurfaceBakedDetail)) surfaceVariantDefines += ",MODU_NO_BAKED_DETAIL";
            noLiveLights = !(features & kSurfaceLights);
            if (!(features & kSurfaceReflections)) surfaceVariantDefines += ",MODU_NO_REFLECTIONS";
            if (ShadowCompareSupported() && shadowFilterQuality <= 1) surfaceVariantDefines += ",MODU_SHADOW_COMPARE";
        }
    }
    const auto specializedSurfaceProgram = [&](Shader* program, bool plainPbr) -> Shader* {
        for (const SurfaceVariant& known : surfaceVariants) {
            if (known.base == program && known.plainPbr == plainPbr) return known.variant;
        }
        Shader* variant = program;
        for (const auto& cached : shaderCache) {
            if (cached.second.shader.get() != program) continue;
            std::string vertex = cached.second.vertPath;
            std::string fragment = cached.second.fragPath;
            if (!cached.second.geomPath.empty() || StripShaderPathDefines(fragment) != defaultFragPath) break;
            // getShader adds the multiview define itself.
            const auto dropMultiview = [](std::string& path) {
                for (const char* suffix : {",MODU_MULTIVIEW", "?MODU_MULTIVIEW"}) {
                    const size_t length = std::strlen(suffix);
                    if (path.size() >= length && path.compare(path.size() - length, length, suffix) == 0) {
                        path.resize(path.size() - length);
                        return;
                    }
                }
            };
            dropMultiview(vertex);
            dropMultiview(fragment);
            fragment += (fragment.find('?') == std::string::npos ? "?" : ",") + surfaceVariantDefines;
            if (plainPbr) fragment += ",MODU_PLAIN_PBR";
            // Grass and water take the baked lights as live ones (lightsWithBaked).
            if (noLiveLights && (lightsWithBaked.empty() ||
                                 glGetUniformLocation(program->ID, "bakedGiVolume") >= 0)) {
                fragment += ",MODU_NO_LIGHTS";
            }
            Shader* built = getShader(vertex, fragment);   // may grow shaderCache: `cached` ends here
            if (built && built != defaultShader && built->ID != 0) variant = built;
            break;
        }
        surfaceVariants.push_back({program, variant, plainPbr});
        return variant;
    };
    // Opaque and transparent halves get their own scopes so their GPU cost can be told apart.
    std::optional<ProfilerScope> submissionPhaseScope;
    submissionPhaseScope.emplace("Submission::Opaque", ProfilerSampleCategory::RenderDetail);
    bool submissionOpaquePhase = true;
    overdrawProbeBegin(width, height);
    // The baked grid the current program samples. With bake areas it changes between draws.
    const BakedGIState* boundBake = nullptr;
    bool boundBakeKnown = false;
    const bool bakedGiUnit = Modularity::HardwareProfile::Static().maxTextureImageUnits > 16;
    const auto bindBakedGrid = [&](const BakedGIState* bake) {
        boundBake = bake;
        boundBakeKnown = true;
        shader->setBool("bakedGiEnabled", bake != nullptr);
        if (!bake) return;
        glActiveTexture(GL_TEXTURE16);
        glBindTexture(GL_TEXTURE_3D, bake->gridTex);
        glActiveTexture(GL_TEXTURE0);
        currentActiveTexture = GL_TEXTURE0;
        shader->setVec3("bakedGiOrigin", bake->origin);
        shader->setFloat("bakedGiSpacing", bake->spacing);
        shader->setVec3("bakedGiDims", glm::vec3(bake->dims));
        shader->setFloat("bakedGiSlabs", bake->hasDirect ? 12.0f : 6.0f);
        shader->setBool("bakedGiHasDirect", bake->hasDirect);
        shader->setBool("bakedGiDirectional", bake->detailColorTex != 0);
        if (!bake->detailColorTex) return;
        glActiveTexture(GL_TEXTURE23);
        glBindTexture(GL_TEXTURE_3D, bake->detailIndexTex);
        glActiveTexture(GL_TEXTURE30);
        glBindTexture(GL_TEXTURE_3D, bake->detailColorTex);
        glActiveTexture(GL_TEXTURE31);
        glBindTexture(GL_TEXTURE_3D, bake->detailDirectionTex);
        glActiveTexture(GL_TEXTURE0);
        shader->setVec3("bakedDetailOrigin", bake->detailOrigin);
        shader->setFloat("bakedDetailTexel", bake->detailTexel);
        shader->setVec3("bakedDetailAtlas", glm::vec3(bake->detailAtlasBricks * GIBakeDetail::kBrickTexels));
    };
    for (const RenderItem& item : drawItems) {
        if (item.instanceFollower) continue;
        if (submissionOpaquePhase && !item.sortOpaque) {
            overdrawProbeEnd();
            submissionPhaseScope.reset();
            submissionPhaseScope.emplace("Submission::Transparent", ProfilerSampleCategory::RenderDetail);
            submissionOpaquePhase = false;
        }
        if (skyboxPending && !item.sortOpaque) {
            flushPendingSkybox();
        }
        std::optional<ProfilerScope> materialScope;
        materialScope.emplace("Submission::MaterialAndState", ProfilerSampleCategory::RenderDetail);
        const SceneObject* objPtr = item.obj;
        const std::string& vertPath = item.vertPath ? *item.vertPath : emptyPath;
        const std::string& fragPath = item.fragPath ? *item.fragPath : emptyPath;
        const std::string& materialPath = item.materialPath ? *item.materialPath : emptyPath;
        const std::string& albedoTexturePath = item.albedoTexturePath ? *item.albedoTexturePath : emptyPath;
        const std::string& overlayTexturePath = item.overlayTexturePath ? *item.overlayTexturePath : emptyPath;
        const std::string& normalMapPath = item.normalMapPath ? *item.normalMapPath : emptyPath;

        Shader* active = item.instanceGroup >= 0
            ? instanceState->groups[static_cast<size_t>(item.instanceGroup)].program
            : item.shader ? item.shader : resolveItemShader(vertPath, fragPath);
        if (!active) continue;
        shader = active;
        // A project shader program that failed to build came back as the default program: that item
        // draws as Standard (still classified opaque).
        const bool projectActive = item.projectModel != 0 && shader != defaultShader;
        const bool projectTextureArrays = projectActive && ProfileUsesArrays(static_cast<ProjectModel>(item.projectModel));
        if (useSurfaceVariants && !projectActive && !(item.obj && item.obj->spawnFx.active) &&
            !(item.material.heightScale > 0.0f && item.heightMapPath && !item.heightMapPath->empty())) {
            const bool plainPbr = item.material.pbrEnabled && item.material.clearcoat <= 0.0f &&
                                  !(item.obj && item.obj->renderType == RenderType::Mirror);
            shader = active = specializedSurfaceProgram(shader, plainPbr);
        }
        const BakedGIState* itemBake = bakedGiPass ? bakedStateFor(item.bakeArea) : nullptr;
        if (currentShader != shader) {
            boundBakeKnown = false;
            currentShader = shader;
            shader->use();
            invalidateMatCache();
            uploadStereoUniforms(shader);
            Runtime2DCountStateBind();
            shader->setMat4("view", view);
            shader->setMat4("projection", proj);
            shader->setVec3("viewPos", camera.position);
            shader->setFloat("uTime", timeSeconds);
            if (projectActive) {
                // One frame-constant wind state for every view, eye and shadow pass.
                shader->setVec4("sceneWind", glm::vec4(sceneWind.direction, sceneWind.strength));
                shader->setFloat("sceneWindTurbulence", sceneWind.turbulence);
                shader->setFloat("sceneTime", sceneWind.time);
                if (projectTextureArrays) {
                    // Without these the arrays default to unit 0, which holds texture1.
                    shader->setInt("albedoArray", kProjectArrayAlbedoUnit);
                    shader->setInt("normalArray", kProjectArrayNormalUnit);
                }
            }
            shader->setVec3("ambientColor", ambientColor);
            shader->setFloat("ambientHemisphere", ambientHemisphere);
            shader->setBool("specularEnabled", specularEnabled);
            shader->setInt("texture1", 0);
            shader->setInt("overlayTex", 1);
            shader->setInt("normalMap", 2);
            shader->setInt("shadowCube0", 3);
            shader->setInt("shadowCube1", 4);
            shader->setInt("shadowCube2", 5);
            shader->setInt("shadowCube3", 6);
            if (ShadowCompareSupported()) {
                shader->setInt("shadowCubeCompare0", kShadowCompareUnit);
                shader->setInt("shadowCubeCompare1", kShadowCompareUnit + 1);
                shader->setInt("shadowCubeCompare2", kShadowCompareUnit + 2);
                shader->setInt("shadowCubeCompare3", kShadowCompareUnit + 3);
            }
            shader->setInt("dirShadow0", 7);
            shader->setInt("dirShadow1", 8);
            shader->setInt("dirShadow2", 9);
            shader->setInt("dirShadow3", 10);
            shader->setInt("reflectionCube", 11);
            shader->setInt("metallicRoughnessMap", 12);
            shader->setInt("emissiveMap", 13);
            shader->setInt("occlusionMap", 14);
            shader->setInt("heightMap", 15);
            shader->setInt("voxelVolume", 16);
            // Always pointed somewhere: an unset sampler3D sits on unit 0 next to
            // texture1's sampler2D, and two sampler types on one unit fail draw
            // validation. Unit 16 (also a sampler3D) when 23 does not exist.
            shader->setInt("voxelAniso", voxelGIAnisotropicSupported() ? 23 : 16);
            shader->setInt("shadowFilterQuality", shadowFilterQuality);
            shader->setFloat("shadowLodDistance", shadowLodDistance);
            shader->setBool("shadowContactHardening", shadowContactHardening);
            if (Modularity::HardwareProfile::Static().maxTextureImageUnits >= 20) {
                shader->setInt("metallicMap", 17);
                shader->setInt("roughnessMap", 18);
                shader->setInt("opacityMap", 19);
            }
            shader->setBool("giEnabled", giActiveThisPass);
            if (giActiveThisPass) {
                const SkyboxSettings& giUniformSky = SkySettingsOrDefault(skybox);
                shader->setVec3("giVolumeMin", voxelGI.boundsMin);
                shader->setFloat("giVolumeExtent", voxelGI.extent);
                shader->setFloat("giVolumeResolution", static_cast<float>(voxelGI.resolution));
                shader->setFloat("giIntensity", giUniformSky.giIntensity);
                shader->setInt("giConeSteps", std::clamp(giUniformSky.giConeSteps, 4, 64));
                shader->setBool("giAnisotropic", voxelGI.hasAniso);
                shader->setFloat("giAoStrength", std::max(0.0f, giUniformSky.giAoStrength));
                shader->setFloat("giSpecular", std::max(0.0f, giUniformSky.giSpecular));
                shader->setInt("giViewMode", std::clamp(giUniformSky.giViewMode, 0, 5));
                shader->setFloat("giAnisoMaxLevel", static_cast<float>(std::max(0, voxelGI.anisoLevels - 1)));
                shader->setInt("giDiffuseCones", giUniformSky.giDiffuseCones <= 4 ? 4 : 6);
                shader->setBool("giScreenSpace", giScreenActiveThisPass);
                if (giScreenActiveThisPass) {
                    shader->setInt("giScreenTex", 24);
                    shader->setInt("giScreenGeom", 25);
                    shader->setVec4("giScreenViewport", giScreenViewport);
                    shader->setVec2("giScreenSize", glm::vec2(static_cast<float>(giScreen.width),
                                                              static_cast<float>(giScreen.height)));
                    shader->setVec3("giViewForward", giScreenForward);
                    shader->setFloat("giUpsampleSharpness", std::max(0.05f, giUniformSky.giUpsampleSharpness));
                }
            } else {
                shader->setBool("giScreenSpace", false);
            }
            if (Modularity::HardwareProfile::Static().maxTextureImageUnits > 16) {
                // Always pointed at a 3D unit (unit 16, shared with the live voxel volume, which
                // is never active in a baked pass): left on unit 0 it would alias texture1.
                shader->setInt("bakedGiVolume", 16);
                // 23 is the live volume's second sampler3D, idle in a baked pass; 30 and 31 have no
                // other user. 20 to 22 hold samplers of other types (terrain, project arrays, sky).
                const bool detailUnits = Modularity::HardwareProfile::Static().maxTextureImageUnits >= 32;
                shader->setInt("bakedDetailIndex", detailUnits ? 23 : 16);
                shader->setInt("bakedDetailColor", detailUnits ? 30 : 16);
                shader->setInt("bakedDetailDirection", detailUnits ? 31 : 16);
                bindBakedGrid(itemBake);
                if (bakedGiPass) {
                    const SkyboxSettings& bakedSky = SkySettingsOrDefault(skybox);
                    shader->setFloat("bakedGiNormalOffset", std::clamp(bakedSky.giBakeNormalOffset, 0.0f, 1.0f));
                    // GI Intensity drives the bake exactly as it drives the live gather; Baked
                    // Intensity is a relative trim on top.
                    shader->setFloat("bakedGiIntensity", std::max(0.0f, bakedSky.giIntensity) *
                                                         std::max(0.0f, bakedSky.giBakedIntensity));
                    shader->setFloat("bakedGiAoStrength", std::max(0.0f, bakedSky.giBakedAoStrength));
                }
            }
            const SkyboxSettings& skySettings = SkySettingsOrDefault(skybox);
            shader->setFloat("reflectionFadeStart", skySettings.reflectionDistanceFadeStart);
            shader->setFloat("reflectionFadeEnd", skySettings.reflectionDistanceFadeEnd);
            {
                // Sky image-based lighting and surface wetness: frame constants, so
                // they ride on the program bind rather than the per-draw cache.
                const bool envSupported = EnvironmentLightingSupported();
                const bool envAvailable = skybox != nullptr && envSupported &&
                    skyboxReflectionTarget.cube != 0 && skyboxReflectionTarget.hasCapture &&
                    skySettings.environmentLightingIntensity > 0.001f;
                // Always point the cube sampler at a cube unit: left on unit 0 it
                // would alias texture1's 2D sampler and invalidate the draw.
                shader->setInt("environmentCube", envSupported ? kEnvironmentCubeUnit : 11);
                shader->setBool("hasEnvironmentCube", envAvailable);
                shader->setBool("skyLightingReflections", skySettings.skyLightingReflections);
                shader->setFloat("environmentIntensity",
                                 envAvailable ? skySettings.environmentLightingIntensity : 0.0f);
                shader->setFloat("environmentMaxLod", envAvailable ? skyboxReflectionTarget.maxLod : 0.0f);
                glm::vec3 groundSun(0.0f);
                for (size_t li = 0; li < lights.size() && li < kMaxLights; ++li) {
                    if (lights[li].type != 0) continue;
                    // Main directional light on flat ground, times a generic ground
                    // albedo (0.12, matching kGroundAlbedo in frag.glsl).
                    const float len = glm::length(lights[li].dir);
                    const float elevation = len > 1e-4f ? std::max(-lights[li].dir.y / len, 0.0f) : 0.0f;
                    groundSun = lights[li].color * (std::max(lights[li].intensity, 0.0f) * elevation * 0.12f);
                    break;
                }
                shader->setVec3("environmentGroundSun", groundSun);
                if (envAvailable) {
                    glActiveTexture(GL_TEXTURE0 + kEnvironmentCubeUnit);
                    glBindTexture(GL_TEXTURE_CUBE_MAP, skyboxReflectionTarget.cube);
                    glActiveTexture(GL_TEXTURE0);
                    currentActiveTexture = GL_TEXTURE0;
                }
                shader->setFloat("surfaceWetness", surfaceWetness);
                shader->setFloat("rainAmount", weatherDrive.active
                    ? std::clamp(weatherDrive.rainAmount, 0.0f, 1.0f) : 0.0f);
                shader->setFloat("puddleAmount", std::clamp(skySettings.puddleAmount, 0.0f, 1.0f));
                shader->setFloat("wetTime", static_cast<float>(std::fmod(glfwGetTime(), 3600.0)));
            }
            shader->setBool("fogEnabled", skybox != nullptr && skySettings.fogEnabled &&
                                         (!mirrorPassEnv.active || mirrorPassEnv.fog));
            shader->setInt("fogMode", skySettings.fogMode);
            shader->setVec3("fogColor", skybox ? skybox->sceneFogColor() : skySettings.fogColor);
            shader->setFloat("fogStart", skySettings.fogStart);
            shader->setFloat("fogEnd", skySettings.fogEnd);
            shader->setFloat("fogDensity", skySettings.fogDensity);
            shader->setFloat("fogHeight", skySettings.fogHeight);
            shader->setFloat("fogHeightFalloff", skySettings.fogHeightFalloff);
            const bool samplesBake = lightsWithBaked.empty() ||
                                     glGetUniformLocation(shader->ID, "bakedGiVolume") >= 0;
            const std::vector<LightUniform>& programLights = samplesBake ? lights : lightsWithBaked;
            shader->setInt("lightCount", static_cast<int>(std::min<size_t>(programLights.size(), kMaxLights)));
            for (size_t i = 0; i < programLights.size() && i < kMaxLights; ++i) {
                const auto& l = programLights[i];
                shader->setInt(kLightNames.type[i], l.type);
                shader->setVec3(kLightNames.dir[i], l.dir);
                shader->setVec3(kLightNames.pos[i], l.pos);
                shader->setVec3(kLightNames.color[i], l.color);
                shader->setFloat(kLightNames.intensity[i], l.intensity);
                shader->setFloat(kLightNames.range[i], l.range);
                shader->setFloat(kLightNames.innerCos[i], l.inner);
                shader->setFloat(kLightNames.outerCos[i], l.outer);
                shader->setVec2(kLightNames.areaSize[i], l.areaSize);
                shader->setFloat(kLightNames.areaFade[i], l.areaFade);
                shader->setInt(kLightNames.shadowMap[i], l.shadowMapIndex);
                shader->setInt(kLightNames.shadowKind[i], l.shadowKind);
                shader->setInt(kLightNames.shadowMode[i], (l.shadowMapIndex >= 0) ? l.shadowMode : 0);
                shader->setFloat(kLightNames.shadowBias[i], l.shadowBias);
                shader->setFloat(kLightNames.shadowSoftness[i], l.shadowSoftness);
                shader->setFloat(kLightNames.shadowFar[i], l.shadowFar);
                shader->setMat4(kLightNames.shadowMatrix[i], l.shadowMatrix);
                shader->setVec4(kLightNames.shadowOpacity[i], l.shadowOpacity);
                shader->setVec2(kLightNames.shadowOpacityFade[i], l.shadowOpacityFade);
            }
        }

        if (bakedGiPass && bakedGiUnit && (!boundBakeKnown || boundBake != itemBake)) bindBakedGrid(itemBake);
        const int wantBakedDetail = item.bakeDetail && itemBake && itemBake->detailColorTex ? 1 : 0;
        if (!matCache.valid || matCache.bakedDetail != wantBakedDetail) {
            shader->setBool("bakedDetailEnabled", wantBakedDetail != 0);
            matCache.bakedDetail = wantBakedDetail;
        }

        const SkyboxSettings& skySettings = passSkySettings ? *passSkySettings : SkySettingsOrDefault(skybox);
        const bool wantFogEnabled = skybox != nullptr && skySettings.fogEnabled &&
                                    (!mirrorPassEnv.active || mirrorPassEnv.fog);
        if (!matCache.valid || matCache.reflectionFadeStart != skySettings.reflectionDistanceFadeStart) {
            shader->setFloat("reflectionFadeStart", skySettings.reflectionDistanceFadeStart);
            matCache.reflectionFadeStart = skySettings.reflectionDistanceFadeStart;
        }
        if (!matCache.valid || matCache.reflectionFadeEnd != skySettings.reflectionDistanceFadeEnd) {
            shader->setFloat("reflectionFadeEnd", skySettings.reflectionDistanceFadeEnd);
            matCache.reflectionFadeEnd = skySettings.reflectionDistanceFadeEnd;
        }
        if (!matCache.valid || matCache.fogEnabled != wantFogEnabled) {
            shader->setBool("fogEnabled", wantFogEnabled);
            matCache.fogEnabled = wantFogEnabled;
        }
        if (!matCache.valid || matCache.fogMode != skySettings.fogMode) {
            shader->setInt("fogMode", skySettings.fogMode);
            matCache.fogMode = skySettings.fogMode;
        }
        const glm::vec3 wantFogColor = skybox ? skybox->sceneFogColor() : skySettings.fogColor;
        if (!matCache.valid || matCache.fogColor != wantFogColor) {
            shader->setVec3("fogColor", wantFogColor);
            matCache.fogColor = wantFogColor;
        }
        if (!matCache.valid || matCache.fogStart != skySettings.fogStart) {
            shader->setFloat("fogStart", skySettings.fogStart);
            matCache.fogStart = skySettings.fogStart;
        }
        if (!matCache.valid || matCache.fogEnd != skySettings.fogEnd) {
            shader->setFloat("fogEnd", skySettings.fogEnd);
            matCache.fogEnd = skySettings.fogEnd;
        }
        if (!matCache.valid || matCache.fogDensity != skySettings.fogDensity) {
            shader->setFloat("fogDensity", skySettings.fogDensity);
            matCache.fogDensity = skySettings.fogDensity;
        }
        if (!matCache.valid || matCache.fogHeight != skySettings.fogHeight) {
            shader->setFloat("fogHeight", skySettings.fogHeight);
            matCache.fogHeight = skySettings.fogHeight;
        }
        if (!matCache.valid || matCache.fogHeightFalloff != skySettings.fogHeightFalloff) {
            shader->setFloat("fogHeightFalloff", skySettings.fogHeightFalloff);
            matCache.fogHeightFalloff = skySettings.fogHeightFalloff;
        }

        const bool hasRuntimeAlbedoOverride =
            objPtr != nullptr &&
            objPtr->runtimeHasAlbedoTextureOverride &&
            objPtr->runtimeAlbedoTextureOverrideId != 0;
        const UiTargetInfo* uiTarget = nullptr;
        if (item.isUiCanvas3D && objPtr != nullptr) {
            auto uiIt = uiTargetViews.find(objPtr->id);
            if (uiIt != uiTargetViews.end() && uiIt->second.texture != 0) {
                uiTarget = &uiIt->second;
            }
        }
        bool hasMaterialAsset = !materialPath.empty();
        bool hasCustomShader = !vertPath.empty() || !fragPath.empty();
        bool hasAnySurfaceInput = hasRuntimeAlbedoOverride ||
                                  !albedoTexturePath.empty() ||
                                  !overlayTexturePath.empty() ||
                                  !normalMapPath.empty();
        const bool untexturedDefault = !hasMaterialAsset && !hasCustomShader && !hasAnySurfaceInput;
        // A mirror on the built-in material program (see the mirror block in frag.glsl). Its
        // item stays "unlit" so it is kept out of the SSR surface prepass, but the shader
        // decides lit/unlit from mirrorMode itself.
        const bool mirrorDraw = objPtr && objPtr->renderType == RenderType::Mirror && !projectActive;
        bool missingMaterialAndShader = untexturedDefault && missingMaterialPlaceholder && !mirrorDraw;

        bool wantUnlit = (item.unlit && !mirrorDraw) || missingMaterialAndShader;
        if (!matCache.valid || matCache.unlit != wantUnlit) {
            shader->setBool("unlit", wantUnlit);
            matCache.unlit = wantUnlit;
        }

        shader->setMat4("model", item.model);

        glm::vec3 wantColor = missingMaterialAndShader ? glm::vec3(1.0f) : item.material.color;
        if (!matCache.valid || matCache.materialColor != wantColor) {
            shader->setVec3("materialColor", wantColor);
            matCache.materialColor = wantColor;
        }
        // project shader uses an opaque/cutout queue in every pass. Material opacity must not
        // clip only the forward geometry while its G-buffer and shadow remain solid.
        float wantAlpha = (missingMaterialAndShader || projectActive) ? 1.0f : item.material.alpha;
        if (!matCache.valid || matCache.materialAlpha != wantAlpha) {
            shader->setFloat("materialAlpha", wantAlpha);
            matCache.materialAlpha = wantAlpha;
        }
        if (!matCache.valid || matCache.ambientStrength != item.material.ambientStrength) {
            shader->setFloat("ambientStrength", item.material.ambientStrength);
            matCache.ambientStrength = item.material.ambientStrength;
        }
        if (!matCache.valid || matCache.specularStrength != item.material.specularStrength) {
            shader->setFloat("specularStrength", item.material.specularStrength);
            matCache.specularStrength = item.material.specularStrength;
        }
        if (!matCache.valid || matCache.shininess != item.material.shininess) {
            shader->setFloat("shininess", item.material.shininess);
            matCache.shininess = item.material.shininess;
        }
        if (!matCache.valid || matCache.normalMapIntensity != item.material.normalMapIntensity) {
            shader->setFloat("normalMapIntensity", item.material.normalMapIntensity);
            matCache.normalMapIntensity = item.material.normalMapIntensity;
        }
        const bool wantPbr = item.material.pbrEnabled && !missingMaterialAndShader;
        const bool separateMapUnitsAvailable =
            Modularity::HardwareProfile::Static().maxTextureImageUnits >= 20;
        if (!matCache.valid || matCache.usePbr != wantPbr) {
            shader->setBool("usePbr", wantPbr);
            matCache.usePbr = wantPbr;
        }
        if (!matCache.valid || matCache.pbrMetallic != item.material.metallic) {
            shader->setFloat("pbrMetallic", item.material.metallic);
            matCache.pbrMetallic = item.material.metallic;
        }
        if (!matCache.valid || matCache.pbrRoughness != item.material.roughness) {
            shader->setFloat("pbrRoughness", item.material.roughness);
            matCache.pbrRoughness = item.material.roughness;
        }
        if (!matCache.valid || matCache.occlusionStrength != item.material.occlusionStrength) {
            shader->setFloat("occlusionStrength", item.material.occlusionStrength);
            matCache.occlusionStrength = item.material.occlusionStrength;
        }
        if (!matCache.valid || matCache.emissionColor != item.material.emissionColor) {
            shader->setVec3("emissionColor", item.material.emissionColor);
            matCache.emissionColor = item.material.emissionColor;
        }
        const float wantEmission = missingMaterialAndShader ? 0.0f : item.material.emissionStrength;
        if (!matCache.valid || matCache.emissionStrength != wantEmission) {
            shader->setFloat("emissionStrength", wantEmission);
            matCache.emissionStrength = wantEmission;
        }
        const float wantHeightScale = missingMaterialAndShader ? 0.0f : item.material.heightScale;
        if (!matCache.valid || matCache.heightScale != wantHeightScale) {
            shader->setFloat("heightScale", wantHeightScale);
            matCache.heightScale = wantHeightScale;
        }
        if (!matCache.valid || matCache.parallaxSteps != item.material.parallaxSteps) {
            shader->setInt("parallaxSteps", item.material.parallaxSteps);
            matCache.parallaxSteps = item.material.parallaxSteps;
        }
        if (!matCache.valid || matCache.parallaxInvertHeight != item.material.parallaxInvertHeight) {
            shader->setBool("parallaxInvertHeight", item.material.parallaxInvertHeight);
            matCache.parallaxInvertHeight = item.material.parallaxInvertHeight;
        }
        if (!matCache.valid || matCache.mixAmount != item.material.textureMix) {
            shader->setFloat("mixAmount", item.material.textureMix);
            matCache.mixAmount = item.material.textureMix;
        }
        if (!matCache.valid || matCache.scrollSpeed != item.material.scrollSpeed) {
            shader->setFloat("uScrollSpeed", item.material.scrollSpeed);
            matCache.scrollSpeed = item.material.scrollSpeed;
        }
        if (!matCache.valid || matCache.scrollDirection != item.material.scrollDirection) {
            shader->setVec2("uScrollDir", item.material.scrollDirection);
            matCache.scrollDirection = item.material.scrollDirection;
        }
        if (!matCache.valid || matCache.cloudColor != item.material.cloudColor) {
            shader->setVec3("uCloudColor", item.material.cloudColor);
            matCache.cloudColor = item.material.cloudColor;
        }
        if (!matCache.valid || matCache.cloudSkyColor != item.material.cloudSkyColor) {
            shader->setVec3("uCloudSkyColor", item.material.cloudSkyColor);
            matCache.cloudSkyColor = item.material.cloudSkyColor;
        }
        if (!matCache.valid || matCache.cloudScale != item.material.cloudScale) {
            shader->setFloat("uCloudScale", item.material.cloudScale);
            matCache.cloudScale = item.material.cloudScale;
        }
        if (!matCache.valid || matCache.cloudCoverage != item.material.cloudCoverage) {
            shader->setFloat("uCloudCoverage", item.material.cloudCoverage);
            matCache.cloudCoverage = item.material.cloudCoverage;
        }
        if (!matCache.valid || matCache.cloudSoftness != item.material.cloudSoftness) {
            shader->setFloat("uCloudSoftness", item.material.cloudSoftness);
            matCache.cloudSoftness = item.material.cloudSoftness;
        }
        if (!matCache.valid || matCache.cloudDetail != item.material.cloudDetail) {
            shader->setInt("uCloudDetail", item.material.cloudDetail);
            matCache.cloudDetail = item.material.cloudDetail;
        }
        if (!matCache.valid || matCache.cloudSpeed != item.material.cloudSpeed) {
            shader->setFloat("uCloudSpeed", item.material.cloudSpeed);
            matCache.cloudSpeed = item.material.cloudSpeed;
        }
        if (!matCache.valid || matCache.cloudWarp != item.material.cloudWarp) {
            shader->setFloat("uCloudWarp", item.material.cloudWarp);
            matCache.cloudWarp = item.material.cloudWarp;
        }
        if (!matCache.valid || matCache.cloudHighlight != item.material.cloudHighlight) {
            shader->setFloat("uCloudHighlight", item.material.cloudHighlight);
            matCache.cloudHighlight = item.material.cloudHighlight;
        }
        if (!matCache.valid || matCache.cloudStars != item.material.cloudStars) {
            shader->setFloat("uCloudStars", item.material.cloudStars);
            matCache.cloudStars = item.material.cloudStars;
        }
        if (!matCache.valid || matCache.cloudHorizon != item.material.cloudHorizon) {
            shader->setFloat("uCloudHorizon", item.material.cloudHorizon);
            matCache.cloudHorizon = item.material.cloudHorizon;
        }
        glm::vec4 wantUvT = uiTarget ? uiTarget->uvTransform
                                      : BuildSurfaceUvTransform(objPtr, item.material);
        if (!matCache.valid || matCache.uvTransform != wantUvT) {
            shader->setVec4("uvTransform", wantUvT);
            matCache.uvTransform = wantUvT;
        }
        glm::vec4 wantUvR = uiTarget ? glm::vec4(0.0f, 0.0f, 1.0f, 1.0f)
                                     : (objPtr ? BuildSpriteUvRect(*objPtr) : glm::vec4(0.0f, 0.0f, 1.0f, 1.0f));
        if (!matCache.valid || matCache.uvRect != wantUvR) {
            shader->setVec4("uvRect", wantUvR);
            matCache.uvRect = wantUvR;
        }

        bool wantSkin = false;
        if (objPtr && objPtr->hasSkeletalAnimation && objPtr->skeletal.enabled) {
            int safeLimit = std::max(0, item.boneLimit);
            int boneCount = std::min<int>(item.availableBones, safeLimit);
            if (item.wantsGpuSkinning && boneCount > 0) {
                shader->setInt("boneCount", boneCount);
                shader->setMat4Array("bones", objPtr->skeletal.finalMatrices.data(), boneCount);
                matCache.boneCount = boneCount;
                wantSkin = true;
            }
        }
        if (!matCache.valid || matCache.useSkinning != wantSkin) {
            shader->setBool("useSkinning", wantSkin);
            matCache.useSkinning = wantSkin;
        }

        bool usingUiTargetTex = false;
        if (item.isUiCanvas3D && uiTarget != nullptr) {
            bindTexture2D(GL_TEXTURE0, uiTarget->texture);
            usingUiTargetTex = true;
        }
        Texture* baseTex = texture1;
        if (!usingUiTargetTex) {
            if (missingMaterialAndShader && missingMaterialFallbackTexture != 0) {
                bindTexture2D(GL_TEXTURE0, missingMaterialFallbackTexture);
            } else if (untexturedDefault && debugWhiteTexture != 0) {
                bindTexture2D(GL_TEXTURE0, debugWhiteTexture);
            } else if (hasRuntimeAlbedoOverride) {
                bindTexture2D(GL_TEXTURE0, objPtr->runtimeAlbedoTextureOverrideId);
            } else if (projectTextureArrays) {
                // The albedo slot names a Texture2DArray, bound on unit 20 below; texture1
                // is unused by this program.
                bindTexture2D(GL_TEXTURE0, debugWhiteTexture);
            } else {
                bool albedoResolved = false;
                if (!albedoTexturePath.empty()) {
                    // project shader packs data (smoothness, cutout alpha) into the albedo's alpha, so
                    // it must not be quantised to RGBA4/RGB565.
                    if (auto* t = getTexture(albedoTexturePath, item.material.textureFilter, projectActive)) {
                        baseTex = t;
                        albedoResolved = true;
                    }
                }
                if (albedoResolved || albedoTexturePath.empty()) {
                    if (baseTex) bindTexture2D(GL_TEXTURE0, baseTex->GetID());
                } else {
                    bindTexture2D(GL_TEXTURE0, debugWhiteTexture);
                }
            }
        }

        bool overlayUsed = false;
        unsigned int mirrorRightEyeTexture = 0;
        if (mirrorDraw) {
            // The reflection sits on the overlay unit, sampled in screen space instead of as an
            // overlay; the right eye of a multiview pass uses the occlusion unit (mirrors never
            // read an occlusion map), which keeps the GLES sampler count unchanged.
            const MirrorBinding* binding = nullptr;
            auto bindingIt = mirrorBindings.find(objPtr->id);
            if (bindingIt != mirrorBindings.end()) binding = &bindingIt->second;
            const int monoEye = stereoPass ? 0 : std::clamp(mirrorBindingEye, 0, 1);
            const unsigned int monoTexture = binding ? binding->texture[monoEye] : 0u;
            const float monoBlend = (binding && monoTexture) ? binding->blend[monoEye] : 0.0f;
            float rightBlend = monoBlend;
            if (stereoPass) {
                mirrorRightEyeTexture = binding ? binding->texture[1] : 0u;
                rightBlend = (binding && mirrorRightEyeTexture) ? binding->blend[1] : 0.0f;
            }
            bindTexture2D(GL_TEXTURE1, monoTexture ? monoTexture : debugWhiteTexture);
            const MirrorSettings& mirrorSettings = objPtr->mirror;
            shader->setInt("mirrorMode", static_cast<int>(mirrorSettings.surfaceMode));
            shader->setVec3("mirrorReflectionTint", mirrorSettings.reflectionTint);
            shader->setVec3("mirrorFadeColor", mirrorSettings.fadeColor);
            shader->setVec2("mirrorBlend", glm::vec2(monoBlend, rightBlend));
            shader->setFloat("mirrorSpecular", mirrorSettings.specular);
            shader->setFloat("mirrorRefraction", mirrorSettings.refraction);
            shader->setFloat("mirrorNormalToAlbedo", mirrorSettings.normalToAlbedo);
            shader->setVec4("mirrorNormalTransform", mirrorSettings.normalTilingOffset);
            shader->setVec2("mirrorNormalScroll", glm::fract(mirrorSettings.normalSpeed * timeSeconds));
            shader->setFloat("mirrorBlur", glm::clamp(mirrorSettings.blur, 0.0f, 2.0f) / 100.0f);
            shader->setBool("mirrorHasAlbedo", hasRuntimeAlbedoOverride || !albedoTexturePath.empty());
        }
        if (!matCache.valid || matCache.mirrorSurface != mirrorDraw) {
            shader->setBool("mirrorSurface", mirrorDraw);
            matCache.mirrorSurface = mirrorDraw;
        }
        if (!mirrorDraw && !overlayUsed && item.useOverlay && !overlayTexturePath.empty()) {
            if (auto* t = getTexture(overlayTexturePath, item.material.textureFilter)) {
                bindTexture2D(GL_TEXTURE1, t->GetID());
                overlayUsed = true;
            }
        }
        if (!mirrorDraw && !overlayUsed && texture2) {
            bindTexture2D(GL_TEXTURE1, texture2->GetID());
        }
        if (!matCache.valid || matCache.hasOverlay != overlayUsed) {
            shader->setBool("hasOverlay", overlayUsed);
            matCache.hasOverlay = overlayUsed;
        }

        float reflectionIntensity = item.reflectionIntensity;
        unsigned int reflectionCube = item.reflectionResolved
            ? item.reflectionCube
            : findReflectionCastForItem(item, reflectionIntensity);
        if (reflectionCube == 0 && skybox && skyboxReflectionTarget.cube != 0 && skyboxReflectionTarget.hasCapture) {
            const SkyboxSettings& skySettings = skybox->getSettings();
            if (skySettings.environmentReflections && skySettings.environmentReflectionIntensity > 0.001f) {
                reflectionCube = skyboxReflectionTarget.cube;
                reflectionIntensity = skySettings.environmentReflectionIntensity;
            }
        }
        const bool reflectionUsed = reflectionCube != 0 && reflectionIntensity > 0.001f;
        if (reflectionUsed && boundReflectionCube != reflectionCube) {
            glActiveTexture(GL_TEXTURE11);
            glBindTexture(GL_TEXTURE_CUBE_MAP, reflectionCube);
            glActiveTexture(GL_TEXTURE0);
            currentActiveTexture = GL_TEXTURE0;
            boundReflectionCube = reflectionCube;
        }
        if (!matCache.valid || matCache.hasReflectionCast != reflectionUsed) {
            shader->setBool("hasReflectionCast", reflectionUsed);
            matCache.hasReflectionCast = reflectionUsed;
        }
        if (!matCache.valid || std::abs(matCache.reflectionIntensity - reflectionIntensity) > 0.0001f) {
            shader->setFloat("reflectionIntensity", reflectionIntensity);
            matCache.reflectionIntensity = reflectionIntensity;
        }
        {
            // A probe cube is a local capture; the sky fallback is the same cube
            // image-based lighting already reads, so the shader must not add it twice.
            const bool isProbe = reflectionUsed && reflectionCube != skyboxReflectionTarget.cube;
            float wantMaxLod = 0.0f;
            const ReflectionCastTarget* probeTarget = nullptr;
            if (isProbe) {
                for (const auto& probeEntry : reflectionCastTargets) {
                    if (probeEntry.second.cube == reflectionCube) {
                        wantMaxLod = probeEntry.second.maxLod;
                        probeTarget = &probeEntry.second;
                        break;
                    }
                }
            } else if (reflectionUsed) {
                wantMaxLod = skyboxReflectionTarget.maxLod;
            }
            {
                // Box projection: parallax-correct the probe lookup against its influence box.
                const bool wantBox = probeTarget != nullptr && probeTarget->boxProjection;
                const int wantBoxFlag = wantBox ? 1 : 0;
                if (!matCache.valid || matCache.reflectionBoxProjection != wantBoxFlag ||
                    (wantBox && (matCache.reflectionProbePos != probeTarget->probePos ||
                                 matCache.reflectionBoxMin != probeTarget->boxMin ||
                                 matCache.reflectionBoxMax != probeTarget->boxMax))) {
                    shader->setBool("reflectionBoxProjection", wantBox);
                    if (wantBox) {
                        shader->setVec3("reflectionProbePos", probeTarget->probePos);
                        shader->setVec3("reflectionBoxMin", probeTarget->boxMin);
                        shader->setVec3("reflectionBoxMax", probeTarget->boxMax);
                        matCache.reflectionProbePos = probeTarget->probePos;
                        matCache.reflectionBoxMin = probeTarget->boxMin;
                        matCache.reflectionBoxMax = probeTarget->boxMax;
                    }
                    matCache.reflectionBoxProjection = wantBoxFlag;
                }
            }
            const int wantIsProbe = isProbe ? 1 : 0;
            if (!matCache.valid || matCache.reflectionIsProbe != wantIsProbe) {
                shader->setBool("reflectionIsProbe", isProbe);
                matCache.reflectionIsProbe = wantIsProbe;
            }
            if (!matCache.valid || matCache.reflectionMaxLod != wantMaxLod) {
                shader->setFloat("reflectionMaxLod", wantMaxLod);
                matCache.reflectionMaxLod = wantMaxLod;
            }
            const float wantClearcoat = wantPbr ? std::clamp(item.material.clearcoat, 0.0f, 1.0f) : 0.0f;
            if (!matCache.valid || matCache.clearcoat != wantClearcoat) {
                shader->setFloat("clearcoat", wantClearcoat);
                matCache.clearcoat = wantClearcoat;
            }
            const float wantClearcoatRoughness = std::clamp(item.material.clearcoatRoughness, 0.0f, 1.0f);
            if (!matCache.valid || matCache.clearcoatRoughness != wantClearcoatRoughness) {
                shader->setFloat("clearcoatRoughness", wantClearcoatRoughness);
                matCache.clearcoatRoughness = wantClearcoatRoughness;
            }
            // Rain wets world surfaces, not UI canvases or camera-facing sprites.
            const bool receivesWetness = !wantUnlit && !item.isUiCanvas3D &&
                !(objPtr && objPtr->renderType == RenderType::Sprite);
            const int wantWet = receivesWetness ? 1 : 0;
            if (!matCache.valid || matCache.wetnessReceive != wantWet) {
                shader->setBool("wetnessReceive", receivesWetness);
                matCache.wetnessReceive = wantWet;
            }
        }

        bool normalUsed = false;
        if (projectTextureArrays) {
            // Both slots name Unity Texture2DArray assets: albedo array on unit 20, packed
            // normal/spec/AO array on unit 21 (0 on failure). The raw unit switches restore
            // GL_TEXTURE0 and the tracker, as the reflection cube bind does.
            const GLuint albedoArray = getTextureArray(albedoTexturePath);
            const GLuint normalArray = getTextureArray(normalMapPath);
            glActiveTexture(GL_TEXTURE0 + kProjectArrayAlbedoUnit);
            glBindTexture(GL_TEXTURE_2D_ARRAY, albedoArray);
            glActiveTexture(GL_TEXTURE0 + kProjectArrayNormalUnit);
            glBindTexture(GL_TEXTURE_2D_ARRAY, normalArray);
            glActiveTexture(GL_TEXTURE0);
            currentActiveTexture = GL_TEXTURE0;
            // The 2D normal slot stays empty; hasNormalMap reports whether the array is there.
            normalUsed = normalArray != 0;
        } else if (!normalMapPath.empty()) {
            if (auto* t = getTexture(normalMapPath, item.material.textureFilter, true)) {
                bindTexture2D(GL_TEXTURE2, t->GetID());
                normalUsed = true;
            }
        }
        // map unit below already does this, and the odd one out kept a stale
        if (!normalUsed || projectTextureArrays) bindTexture2D(GL_TEXTURE2, 0);
        if (!matCache.valid || matCache.hasNormalMap != normalUsed) {
            shader->setBool("hasNormalMap", normalUsed);
            matCache.hasNormalMap = normalUsed;
        }

        const std::string& metallicRoughnessPath =
            item.metallicRoughnessMapPath ? *item.metallicRoughnessMapPath : emptyPath;
        const std::string& emissivePath = item.emissiveMapPath ? *item.emissiveMapPath : emptyPath;
        const std::string& occlusionPath = item.occlusionMapPath ? *item.occlusionMapPath : emptyPath;

        bool metallicRoughnessUsed = false;
        if (wantPbr && !metallicRoughnessPath.empty()) {
            if (auto* t = getTexture(metallicRoughnessPath, item.material.textureFilter)) {
                bindTexture2D(GL_TEXTURE12, t->GetID());
                metallicRoughnessUsed = true;
            }
        }
        if (!metallicRoughnessUsed) bindTexture2D(GL_TEXTURE12, 0);
        if (!matCache.valid || matCache.hasMetallicRoughnessMap != metallicRoughnessUsed) {
            shader->setBool("hasMetallicRoughnessMap", metallicRoughnessUsed);
            matCache.hasMetallicRoughnessMap = metallicRoughnessUsed;
        }

        const std::string& metallicPath =
            item.metallicMapPath ? *item.metallicMapPath : emptyPath;
        const std::string& roughnessPath =
            item.roughnessMapPath ? *item.roughnessMapPath : emptyPath;
        const std::string& opacityPath =
            item.opacityMapPath ? *item.opacityMapPath : emptyPath;

        bool metallicUsed = false;
        if (separateMapUnitsAvailable && wantPbr && !metallicPath.empty()) {
            if (auto* t = getTexture(metallicPath, item.material.textureFilter)) {
                bindTexture2D(GL_TEXTURE17, t->GetID());
                metallicUsed = true;
            }
        }
        if (separateMapUnitsAvailable && !metallicUsed) bindTexture2D(GL_TEXTURE17, 0);
        if (!matCache.valid || matCache.hasMetallicMap != metallicUsed) {
            shader->setBool("hasMetallicMap", metallicUsed);
            matCache.hasMetallicMap = metallicUsed;
        }

        bool roughnessUsed = false;
        if (separateMapUnitsAvailable && wantPbr && !roughnessPath.empty()) {
            if (auto* t = getTexture(roughnessPath, item.material.textureFilter)) {
                bindTexture2D(GL_TEXTURE18, t->GetID());
                roughnessUsed = true;
            }
        }
        if (separateMapUnitsAvailable && !roughnessUsed) bindTexture2D(GL_TEXTURE18, 0);
        if (!matCache.valid || matCache.hasRoughnessMap != roughnessUsed) {
            shader->setBool("hasRoughnessMap", roughnessUsed);
            matCache.hasRoughnessMap = roughnessUsed;
        }

        bool opacityUsed = false;
        if (separateMapUnitsAvailable && !opacityPath.empty()) {
            if (auto* t = getTexture(opacityPath, item.material.textureFilter)) {
                bindTexture2D(GL_TEXTURE19, t->GetID());
                opacityUsed = true;
            }
        }
        if (separateMapUnitsAvailable && !opacityUsed) bindTexture2D(GL_TEXTURE19, 0);
        if (!matCache.valid || matCache.hasOpacityMap != opacityUsed) {
            shader->setBool("hasOpacityMap", opacityUsed);
            matCache.hasOpacityMap = opacityUsed;
        }

        float wantCutoff = std::clamp(item.material.alphaCutoff, 0.0f, 1.0f);
        if (projectActive) {
            // Profiles explicitly declare whether albedo alpha is coverage.
            wantCutoff = GetProjectPrograms(static_cast<ProjectModel>(item.projectModel)).cutout
                ? (wantCutoff > 0.0f ? wantCutoff : 0.5f) : 0.0f;
        }
        if (!matCache.valid || matCache.alphaCutoff != wantCutoff) {
            shader->setFloat("alphaCutoff", wantCutoff);
            matCache.alphaCutoff = wantCutoff;
        }

        // Network spawn / despawn effect. The flag is cached like the rest of the material
        // state; the effect values change per object so they are set whenever it is on.
        {
            const SpawnEffectState* fx = (item.obj && item.obj->spawnFx.active) ? &item.obj->spawnFx : nullptr;
            const int wantFx = fx ? 1 : 0;
            if (!matCache.valid || matCache.fxActive != wantFx) {
                shader->setBool("fxActive", fx != nullptr);
                matCache.fxActive = wantFx;
            }
            if (fx) {
                shader->setFloat("fxVisible", fx->visible);
                shader->setVec3("fxColor", fx->color);
                shader->setVec2("fxRange", glm::vec2(fx->y0, fx->y1));
                shader->setFloat("fxEdge", fx->edge);
            }
        }

        bool emissiveUsed = false;
        if (wantEmission > 0.0f && !emissivePath.empty()) {
            if (auto* t = getTexture(emissivePath, item.material.textureFilter)) {
                bindTexture2D(GL_TEXTURE13, t->GetID());
                emissiveUsed = true;
            }
        }
        if (!emissiveUsed) bindTexture2D(GL_TEXTURE13, 0);
        if (!matCache.valid || matCache.hasEmissiveMap != emissiveUsed) {
            shader->setBool("hasEmissiveMap", emissiveUsed);
            matCache.hasEmissiveMap = emissiveUsed;
        }

        bool occlusionUsed = false;
        // project shader Leaves, legacy split layout: occlusionMapPath is [AO][Translucency][Smoothness],
        // data that needs full precision. No other project shader model reads this slot.
        if ((projectActive || wantPbr) && !occlusionPath.empty() && !(mirrorDraw && stereoPass)) {
            if (auto* t = getTexture(occlusionPath, item.material.textureFilter, projectActive)) {
                bindTexture2D(GL_TEXTURE14, t->GetID());
                occlusionUsed = true;
            }
        }
        if (mirrorDraw && stereoPass) {
            bindTexture2D(GL_TEXTURE14, mirrorRightEyeTexture ? mirrorRightEyeTexture : debugWhiteTexture);
        } else if (!occlusionUsed) {
            bindTexture2D(GL_TEXTURE14, 0);
        }
        if (!matCache.valid || matCache.hasOcclusionMap != occlusionUsed) {
            shader->setBool("hasOcclusionMap", occlusionUsed);
            matCache.hasOcclusionMap = occlusionUsed;
        }

        const std::string& heightPath = item.heightMapPath ? *item.heightMapPath : emptyPath;
        bool heightUsed = false;
        if (wantHeightScale > 0.0f && !heightPath.empty()) {
            if (auto* t = getTexture(heightPath, item.material.textureFilter)) {
                bindTexture2D(GL_TEXTURE15, t->GetID());
                heightUsed = true;
            }
        }
        if (!heightUsed) bindTexture2D(GL_TEXTURE15, 0);
        if (!matCache.valid || matCache.hasHeightMap != heightUsed) {
            shader->setBool("hasHeightMap", heightUsed);
            matCache.hasHeightMap = heightUsed;
        }

        if (projectActive) {
            // Compare-and-set like every other material uniform; the cache is reset with the
            // program, so a newly bound project shader program is uploaded in full.
            UploadProjectMaterialUniforms(shader, item.material.shaderParameters, matCache.projectValid ? &matCache.project : nullptr);
            matCache.project = item.material.shaderParameters;
            matCache.projectValid = true;
            const int wantWindData = item.mesh && item.mesh->hasAuxiliaryStreams() ? 1 : 0;
            if (matCache.projectHasWindData != wantWindData) {
                shader->setBool("meshHasAuxiliaryStreams", wantWindData != 0);
                matCache.projectHasWindData = wantWindData;
            }
            const int wantBranchAxis = (item.mesh && item.mesh->getUV2Components() >= 3) ? 1 : 0;
            if (matCache.projectHasBranchAxis != wantBranchAxis) {
                shader->setBool("meshHasAuxiliaryAxis", wantBranchAxis != 0);
                matCache.projectHasBranchAxis = wantBranchAxis;
            }
            // Every project item sets it: a program keeps the last batch's value otherwise.
            UploadCtiLodFade(shader, item.instancerBatch >= 0 && instancerState
                ? &instancerState->viewBatches[static_cast<size_t>(item.instancerBatch)].lodFade : nullptr,
                camera.position);
        }

        matCache.valid = true;

        if (item.terrainBatch >= 0 && terrainState &&
            static_cast<size_t>(item.terrainBatch) < terrainState->viewBatches.size()) {
            // Terrain: unit 0 carries the splat map (texture1), units 20/21 the layer arrays.
            const auto& terrainBatch = terrainState->viewBatches[static_cast<size_t>(item.terrainBatch)];
            const TerrainState::Surface surf = terrainState->surface(terrainState->objectAt(allObjects, terrainBatch.objectIndex));
            bindTexture2D(GL_TEXTURE0, surf.splat ? surf.splat : debugWhiteTexture);
            glActiveTexture(GL_TEXTURE0 + kProjectArrayAlbedoUnit);
            glBindTexture(GL_TEXTURE_2D_ARRAY, surf.albedoArray);
            glActiveTexture(GL_TEXTURE0 + kProjectArrayNormalUnit);
            glBindTexture(GL_TEXTURE_2D_ARRAY, surf.normalArray);
            glActiveTexture(GL_TEXTURE0);
            currentActiveTexture = GL_TEXTURE0;
            shader->setInt("terrainAlbedo", kProjectArrayAlbedoUnit);
            shader->setInt("terrainNormal", kProjectArrayNormalUnit);
            shader->setVec4("terrainTiling", surf.tiling);
            shader->setVec4("terrainNormalStrength", surf.normalStrength);
            shader->setVec3("terrainTint0", surf.tint[0]);
            shader->setVec3("terrainTint1", surf.tint[1]);
            shader->setVec3("terrainTint2", surf.tint[2]);
            shader->setVec3("terrainTint3", surf.tint[3]);
            shader->setFloat("terrainSize", surf.size);
            shader->setVec2("terrainGrassShade", surf.grassShade);
        }
        if (item.oceanItem && terrainState) {
            terrainState->bindOcean(*this, shader, camera.position);
            currentActiveTexture = GL_TEXTURE0;
        }
        if (item.billboardBatch >= 0 && terrainState &&
            static_cast<size_t>(item.billboardBatch) < terrainState->viewBatches.size()) {
            const auto& bbBatch = terrainState->viewBatches[static_cast<size_t>(item.billboardBatch)];
            terrainState->bindBillboards(*this, bbBatch, terrainState->objectAt(allObjects, bbBatch.objectIndex), shader, camera.position);
            currentActiveTexture = GL_TEXTURE0;
        }
        if ((item.grassBatch >= 0 || item.waterBatch >= 0) && terrainState) {
            const int vegetationBatch = item.grassBatch >= 0 ? item.grassBatch : item.waterBatch;
            if (static_cast<size_t>(vegetationBatch) < terrainState->viewBatches.size()) {
                const auto& terrainBatch = terrainState->viewBatches[static_cast<size_t>(vegetationBatch)];
                const SceneObject& terrainObject = terrainState->objectAt(allObjects, terrainBatch.objectIndex);
                const TerrainState::Surface surf = terrainState->surface(terrainObject);
                bindTexture2D(GL_TEXTURE0, surf.splat ? surf.splat : debugWhiteTexture);
                terrainState->bindVegetation(*this, terrainBatch, terrainObject, item.grassBatch >= 0, shader,
                                             camera.position, proj, height);
                currentActiveTexture = GL_TEXTURE0;
            }
        }

        if (objPtr && objPtr->renderType == RenderType::Model && objPtr->meshId != -1 &&
            objPtr->hasSkeletalAnimation && objPtr->skeletal.enabled && !item.wantsGpuSkinning) {
            applyModelCpuSkinning(*objPtr);
        }

        const bool wantFrontFaceCCW = glm::determinant(glm::mat3(item.model)) >= 0.0f;
        if (wantFrontFaceCCW != currentFrontFaceCCW) {
            applyFrontFace(wantFrontFaceCCW);
            currentFrontFaceCCW = wantFrontFaceCCW;
            Runtime2DCountStateBind();
        }

        if (item.doubleSided) {
            if (currentCullFaceEnabled) {
                glDisable(GL_CULL_FACE);
                currentCullFaceEnabled = false;
                Runtime2DCountStateBind();
            }
        } else if (!currentCullFaceEnabled) {
            glEnable(GL_CULL_FACE);
            glCullFace(GL_BACK);
            currentCullFaceEnabled = true;
            Runtime2DCountStateBind();
        }

        bool wantsTransparency = !item.sortOpaque;
        bool wantsBlend = wantsTransparency || item.isUiCanvas3D;
        if (wantsBlend) {
            if (!currentBlendEnabled) {
                glEnable(GL_BLEND);
                currentBlendEnabled = true;
                Runtime2DCountStateBind();
            }
            glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
            Runtime2DCountStateBind();
        } else if (currentBlendEnabled) {
            glDisable(GL_BLEND);
            currentBlendEnabled = false;
            Runtime2DCountStateBind();
        }
        const bool projectDepthPrepassed = item.instanceGroup >= 0 &&
            instanceState->groups[static_cast<size_t>(item.instanceGroup)].depthPrepassed;
        const bool readOnlyDepth = wantsTransparency || item.isUiCanvas3D || projectDepthPrepassed;
        const GLenum surfaceDepthFunction = projectDepthPrepassed ? GL_EQUAL : GL_LESS;
        if (surfaceDepthFunction != currentSurfaceDepthFunction) {
            glDepthFunc(surfaceDepthFunction);
            currentSurfaceDepthFunction = surfaceDepthFunction;
        }
        if (readOnlyDepth && currentDepthMask) {
            glDepthMask(GL_FALSE);
            currentDepthMask = false;
            Runtime2DCountStateBind();
        } else if (!readOnlyDepth && !currentDepthMask) {
            glDepthMask(GL_TRUE);
            currentDepthMask = true;
            Runtime2DCountStateBind();
        }
        materialScope.reset();
        ProfilerScope drawScope("Submission::Draw", ProfilerSampleCategory::RenderDetail);
        if (item.multiDrawBatch >= 0 && optPass && optState) {
            const auto& batch = optState->multiDraw.batches[static_cast<size_t>(item.multiDrawBatch)];
            optState->drawMultiDrawBatch(*optPass, batch);
            if (activeStats) {
                activeStats->drawCalls += 1;
                activeStats->multiDrawCalls += 1;
                activeStats->meshDraws += static_cast<int>(
                    optPass->gpuCommandRegion >= 0 ? batch.slotCount : batch.visibleCount);
            }
            continue;
        }
        // Blended surfaces never write depth, so between themselves they are ordered only
        // by one sort key per object. That cannot order two that overlap in depth - a long
        // fence running past a wide grass card - nor the cards inside one foliage mesh.
        // A surface that is transparent because of its texture (soft-edged albedo alpha at
        // full material alpha: fences, foliage, cut-out sprites) first writes its solid
        // pixels to depth, the way a binary-alpha texture already does on the opaque path.
        // Per item, right before its own colour: a correctly sorted scene draws the same
        // colours, and only what was drawn out of order behind a solid pixel is rejected.
        // Material alpha below 1 is deliberate translucency (glass, fades) and stays as is.
        const bool depthPrepass = wantsTransparency && !item.isUiCanvas3D &&
                                  item.material.alpha >= 0.999f && shaderHonorsAlphaCutoff(shader);
        if (depthPrepass) {
            glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
            glDepthMask(GL_TRUE);
            shader->setFloat("alphaCutoff", std::max(wantCutoff, kTransparentDepthCutoff));
            shader->setBool("depthPrepass", true);
            recordMeshDraw();
            item.mesh->draw();
            shader->setBool("depthPrepass", false);
            shader->setFloat("alphaCutoff", wantCutoff);
            glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
            glDepthMask(GL_FALSE);
            // Same program and vertices, so the colour pass lands on exactly that depth.
            glDepthFunc(GL_LEQUAL);
            Runtime2DCountStateBind();
        }
        if (item.terrainBatch >= 0 && terrainState &&
            static_cast<size_t>(item.terrainBatch) < terrainState->viewBatches.size()) {
            const auto& terrainBatch = terrainState->viewBatches[static_cast<size_t>(item.terrainBatch)];
            for (size_t chunk = 0; chunk < terrainBatch.count; ++chunk) {
                recordMeshDraw();
                terrainState->viewPool[terrainBatch.first + chunk]->draw();
            }
            if (activeStats) activeStats->triangles += terrainBatch.triangles;
            continue;
        }
        if (item.billboardBatch >= 0 && terrainState &&
            static_cast<size_t>(item.billboardBatch) < terrainState->viewBatches.size()) {
            long long submitted = 0;
            recordDrawCall();
            terrainState->drawBillboards(terrainState->viewBatches[static_cast<size_t>(item.billboardBatch)], submitted);
            if (activeStats) activeStats->triangles += submitted;
            continue;
        }
        if (item.oceanItem && terrainState) {
            long long submitted = 0;
            recordDrawCall();
            terrainState->drawOcean(shader, submitted);
            if (activeStats) activeStats->triangles += submitted;
            continue;
        }
        if ((item.grassBatch >= 0 || item.waterBatch >= 0) && terrainState) {
            const int vegetationBatch = item.grassBatch >= 0 ? item.grassBatch : item.waterBatch;
            if (static_cast<size_t>(vegetationBatch) < terrainState->viewBatches.size()) {
                const auto& terrainBatch = terrainState->viewBatches[static_cast<size_t>(vegetationBatch)];
                long long submitted = 0;
                recordDrawCall();
                terrainState->drawVegetation(terrainBatch, terrainState->objectAt(allObjects, terrainBatch.objectIndex),
                                             item.grassBatch >= 0, shader, camera.position, submitted);
                if (activeStats) activeStats->triangles += submitted;
            }
            continue;
        }
        recordMeshDraw();
        const int instances = item.instanceGroup >= 0
            ? static_cast<int>(instanceState->groups[static_cast<size_t>(item.instanceGroup)].matrices.size()) : 1;
        if (activeStats) {
            activeStats->triangles += static_cast<long long>(item.mesh->getVertexCount() / 3) * instances;
            if (instances > 1) {
                activeStats->meshDraws += instances - 1;
                ++activeStats->instancedDrawCalls; activeStats->instancedObjects += instances;
            }
        }
        if (item.instanceGroup >= 0) instanceState->draw(item.instanceGroup);
        else item.mesh->draw();
        if (depthPrepass) {
            glDepthFunc(GL_LESS);
        }
    }
    if (currentSurfaceDepthFunction != GL_LESS) glDepthFunc(GL_LESS);
    if (submissionOpaquePhase) overdrawProbeEnd();
    submissionPhaseScope.reset();
    submissionScope.reset();
    flushPendingSkybox();

    // The scene's geometry was submitted once. Resolve one array layer at a time
    // for the existing screen-space effects; their 2D depth, UI hits and temporal
    // histories remain local to that eye. SSR surface geometry also uses multiview.
    if (stereoPass) {
        stereoState->geometryActive = false;
        defaultShader = stereoState->monoDefault;
    }
    for (int stereoEye = 0; stereoEye < (stereoPass ? 2 : 1); ++stereoEye) {
        RenderTarget& eyeTarget = stereoPass && stereoState->textureView
            ? stereoState->eyeTargets[stereoEye] : externalSceneTarget;
        if (stereoPass) {
            camera = stereoState->eyes[stereoEye];
            view = stereoState->views[stereoEye];
            proj = stereoState->projections[stereoEye];
            if (!stereoState->textureView) {
                glBindFramebuffer(GL_READ_FRAMEBUFFER, stereoState->layers[stereoEye]);
                glBindFramebuffer(GL_DRAW_FRAMEBUFFER, eyeTarget.fbo);
                glBlitFramebuffer(0, 0, width, height, 0, 0, width, height,
                                  GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT, GL_NEAREST);
            }
            glBindFramebuffer(GL_FRAMEBUFFER, eyeTarget.fbo);
            glViewport(0, 0, width, height);
            sceneColorTextureForPass = eyeTarget.texture;
            sceneDepthTextureForPass = eyeTarget.depthTexture;
            // The second eye starts with fresh bindings: the first eye's effects
            // used the same texture units as the scene's sprite/UI helpers.
            boundTexture2D.fill(std::numeric_limits<GLuint>::max());
            boundReflectionCube = std::numeric_limits<GLuint>::max();
            glActiveTexture(GL_TEXTURE0); currentActiveTexture = GL_TEXTURE0;
            currentShader = nullptr;
            currentBlendEnabled = glIsEnabled(GL_BLEND) == GL_TRUE;
            GLboolean eyeDepthMask = GL_TRUE;
            glGetBooleanv(GL_DEPTH_WRITEMASK, &eyeDepthMask);
            currentDepthMask = eyeDepthMask == GL_TRUE;
            currentCullFaceEnabled = glIsEnabled(GL_CULL_FACE) == GL_TRUE;
        }

    auto drawMaskedSprite25DUiLayer = [&]() {
        ensureQuad();
        if (quadVAO == 0) {
            return;
        }

        const float viewportWidth = static_cast<float>(std::max(1, width));
        const float viewportHeight = static_cast<float>(std::max(1, height));

        std::vector<const SceneObject*> spriteItems;
        spriteItems.reserve(sceneObjects.size());
        for (const SceneObject& obj : sceneObjects) {
            if (!IsObjectEnabledInHierarchy(obj) || !IsMaskedSprite25DUiLayerObject(obj)) {
                continue;
            }

            const glm::vec4 clipCenter = proj * view * glm::vec4(obj.position, 1.0f);
            if (std::abs(clipCenter.w) <= 1e-5f) {
                continue;
            }
            const glm::vec3 ndcCenter = glm::vec3(clipCenter) / clipCenter.w;
            if (clipCenter.w <= 0.0f || ndcCenter.z < -1.0f || ndcCenter.z > 1.0f) {
                continue;
            }
            spriteItems.push_back(&obj);
        }
        if (spriteItems.empty()) {
            return;
        }

        std::stable_sort(spriteItems.begin(), spriteItems.end(),
                         [&](const SceneObject* a, const SceneObject* b) {
                             if (a->ui.pseudo3DDepthSort != b->ui.pseudo3DDepthSort) {
                                 return a->ui.pseudo3DDepthSort < b->ui.pseudo3DDepthSort;
                             }
                             const float aDepth = -glm::vec3(view * glm::vec4(a->position, 1.0f)).z;
                             const float bDepth = -glm::vec3(view * glm::vec4(b->position, 1.0f)).z;
                             if (std::abs(aDepth - bDepth) > 0.001f) {
                                 return aDepth > bDepth;
                             }
                             return a->id < b->id;
                         });

        static const std::string maskedSpriteVert = "Resources/Shaders/masked_sprite25d_ui_vert.glsl";
        static const std::string maskedSpriteFrag = "Resources/Shaders/masked_sprite25d_ui_frag.glsl";
        Shader* spriteShader = getShader(maskedSpriteVert, maskedSpriteFrag);
        if (spriteShader == nullptr) {
            return;
        }

        GLint previousDepthFunc = GL_LESS;
        glGetIntegerv(GL_DEPTH_FUNC, &previousDepthFunc);

        if (currentCullFaceEnabled) {
            glDisable(GL_CULL_FACE);
            currentCullFaceEnabled = false;
            Runtime2DCountStateBind();
        }
        if (!currentBlendEnabled) {
            glEnable(GL_BLEND);
            currentBlendEnabled = true;
            Runtime2DCountStateBind();
        }
        if (currentDepthMask) {
            glDepthMask(GL_FALSE);
            currentDepthMask = false;
            Runtime2DCountStateBind();
        }
        glEnable(GL_DEPTH_TEST);
        glDepthFunc(GL_LEQUAL);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

        shader = spriteShader;
        currentShader = spriteShader;
        shader->use();
        Runtime2DCountStateBind();
        shader->setInt("spriteTexture", 0);

        for (const SceneObject* obj : spriteItems) {
            const glm::vec4 clipCenter = proj * view * glm::vec4(obj->position, 1.0f);
            if (std::abs(clipCenter.w) <= 1e-5f) {
                continue;
            }
            const glm::vec3 ndcCenter = glm::vec3(clipCenter) / clipCenter.w;
            if (clipCenter.w <= 0.0f || ndcCenter.z < -1.0f || ndcCenter.z > 1.0f) {
                continue;
            }

            glm::vec2 halfSizeNdc(0.0f);
            if (!ProjectSprite25DProxyHalfSizeNdc(*obj, view, proj, viewportWidth, viewportHeight, halfSizeNdc)) {
                continue;
            }

            GLuint textureId = 0;
            if (obj->runtimeHasAlbedoTextureOverride && obj->runtimeAlbedoTextureOverrideId != 0) {
                textureId = obj->runtimeAlbedoTextureOverrideId;
            } else if (!obj->albedoTexturePath.empty()) {
                if (Texture* tex = getTexture(obj->albedoTexturePath, MaterialProperties::TextureFilter::Point)) {
                    textureId = tex->GetID();
                }
            }
            if (textureId == 0) {
                textureId = missingMaterialFallbackTexture;
            }
            if (textureId == 0) {
                continue;
            }

            shader->setVec2("centerNdc", glm::vec2(ndcCenter.x, ndcCenter.y));
            shader->setVec2("halfSizeNdc", halfSizeNdc);
            shader->setFloat("depthNdc", ndcCenter.z);
            shader->setFloat("rotationRadians", glm::radians(obj->ui.rotation));
            shader->setVec4("tint", obj->ui.color);
            shader->setVec4("uvRect", BuildSpriteUvRect(*obj));
            bindTexture2D(GL_TEXTURE0, textureId);

            recordDrawCall();
            glBindVertexArray(quadVAO);
            glDrawArrays(GL_TRIANGLES, 0, 6);
        }
        glBindVertexArray(0);

        glDepthFunc(previousDepthFunc);
    };
    if (texelSplatPass != TexelSplatPass::Capture) drawMaskedSprite25DUiLayer();

    // Particles go last among the scene's blended surfaces, so they still land over 3D UI
    // canvases as they did when they were an overlay, but now inside the frame: depth-tested
    // against solid geometry, fogged, and through post FX. Reflection probes skip them.
    if ((!reflectionCapturePass || (mirrorPassEnv.active && mirrorPassEnv.particles)) &&
        texelSplatPass != TexelSplatPass::Capture) {
        renderParticleSystems(allObjects, view, proj);
    }

    // 3D rain (RenderRain.cpp): after every blended surface, so it falls in front of glass and
    // particles, depth-tested against the scene and fed through post FX. Main views only:
    // mirrors, reflection captures and the multiview stereo pass skip it.
    if ((!reflectionCapturePass || (mirrorPassEnv.active && mirrorPassEnv.rain)) && !stereoPass &&
        drawMirrorObjects && drawSkybox && isRain3DActive()) {
        rainState.lightCount = 0;
        rainState.sunColor = glm::vec3(0.0f);
        bool rainSunFound = false;
        for (const LightUniform& l : lights) {
            if (l.intensity <= 0.0f) continue;
            if (l.type == 0) {
                if (!rainSunFound) {
                    rainSunFound = true;
                    rainState.sunDirection = glm::length(l.dir) > 1e-4f ? glm::normalize(l.dir)
                                                                       : glm::vec3(0.0f, -1.0f, 0.0f);
                    rainState.sunColor = l.color * l.intensity;
                }
                continue;
            }
            if ((l.type != 1 && l.type != 2) || rainState.lightCount >= kRainMaxLights) continue;
            const int slot = rainState.lightCount++;
            rainState.lightPosRange[slot] = glm::vec4(l.pos, l.range);
            rainState.lightColorType[slot] = glm::vec4(l.color * l.intensity, static_cast<float>(l.type));
            const glm::vec3 spotDir = glm::length(l.dir) > 1e-4f ? glm::normalize(l.dir) : glm::vec3(0.0f, -1.0f, 0.0f);
            rainState.lightDirCone[slot] = glm::vec4(spotDir, l.inner);
            rainState.lightOuterCos[slot] = l.outer;
        }
        struct RainResolveContext {
            decltype(buildModelMatrix)* model;
            decltype(selectMeshForObject)* mesh;
        } rainResolve{&buildModelMatrix, &selectMeshForObject};
        const RainMeshResolver resolver = [](void* context, const SceneObject& obj, glm::mat4& outModel,
                                             glm::vec3& outCenter, float& outRadius) -> Mesh* {
            auto* ctx = static_cast<RainResolveContext*>(context);
            Mesh* mesh = (*ctx->mesh)(obj);
            if (!mesh) return nullptr;
            outModel = (*ctx->model)(obj);
            if (!TryComputeObjectCullSphere(obj, outModel, outCenter, outRadius)) outRadius = 0.0f;
            return mesh;
        };
        renderWeatherRain(camera, sceneObjects, view, proj, width, height, resolver, &rainResolve);
    }

    if (currentBlendEnabled != (blendEnabled == GL_TRUE)) {
        if (blendEnabled) glEnable(GL_BLEND);
        else glDisable(GL_BLEND);
    }
    if (currentDepthMask != (depthMask == GL_TRUE)) {
        glDepthMask(depthMask);
    }
    if (!cullFace) {
        glDisable(GL_CULL_FACE);
    } else {
        glEnable(GL_CULL_FACE);
        glCullFace(prevCullMode);
    }
    glFrontFace(prevFrontFace);

    if (skybox && !reflectionCapturePass && sceneDepthTextureForPass != 0 &&
        sceneColorTextureForPass != 0 && width > 0 && height > 0 && !drawItems.empty()) {
        const SkyboxSettings& ssrSky = skybox->getSettings();
        Shader* ssr = nullptr;
        Shader* gbufferStatic = nullptr;
        Shader* gbufferSkinned = nullptr;
        if (ssrSky.ssrEnabled && ssrSky.ssrIntensity > 0.0f) {
            if (stereoPass) {
                stereoState->geometryActive = true;
                defaultShader = stereoState->multiviewDefault;
            }
            gbufferStatic = getShader(defaultVertPath, gbufferFragPath);
            gbufferSkinned = getShader(skinnedVertPath, gbufferFragPath);
            if (stereoPass) {
                stereoState->geometryActive = false;
                defaultShader = stereoState->monoDefault;
            }
            ssr = getShader(postVertPath, ssrFragPath);
        }
        if (ssr && ssr->ID != 0 && gbufferStatic && gbufferStatic->ID != 0) {
            MODU_PROFILE_SCOPE("Screen Space Reflections", ProfilerSampleCategory::RenderDetail);
            ssrShader = ssr;
            gbufferShader = gbufferStatic;

            GLint previousFramebuffer = 0;
            GLint previousViewport[4] = {0, 0, 0, 0};
            glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &previousFramebuffer);
            glGetIntegerv(GL_VIEWPORT, previousViewport);

            const bool surfaceView = stereoPass && stereoState->textureView;
            if (!surfaceView) ensureSurfaceTarget(width, height, sceneDepthTextureForPass);
            const GLuint surfaceFramebuffer = surfaceView ? stereoState->surfaceLayers[stereoEye] : surfaceTarget.fbo;
            const GLuint surfaceTexture = surfaceView ? stereoState->surfaceViews[stereoEye] : surfaceTarget.texture;

            if (surfaceFramebuffer != 0 && surfaceTexture != 0) {
                if (!stereoPass || stereoEye == 0) {
                if (stereoPass) {
                    stereoState->geometryActive = true;
                    defaultShader = stereoState->multiviewDefault;
                }
                glBindFramebuffer(GL_FRAMEBUFFER, stereoPass ? stereoState->surfaceFramebuffer : surfaceTarget.fbo);
                glViewport(0, 0, width, height);
                GLfloat previousClear[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                glGetFloatv(GL_COLOR_CLEAR_VALUE, previousClear);
                glClearColor(0.0f, 0.0f, 1.0f, 1.0f);
                glClear(GL_COLOR_BUFFER_BIT);
                glClearColor(previousClear[0], previousClear[1],
                             previousClear[2], previousClear[3]);

                glEnable(GL_DEPTH_TEST);
                glDepthFunc(GL_LEQUAL);
                glDepthMask(GL_FALSE);
                glDisable(GL_BLEND);
                glEnable(GL_CULL_FACE);
                glCullFace(GL_BACK);
                bool prepassFrontFaceCCW = true;
                applyFrontFace(true);
                bool prepassCullEnabled = true;

                // Batched objects write their surfaces through the same batches, with the
                // batch vertex stage in front of the G-buffer fragment stage.
                Shader* gbufferMultiDraw = nullptr;
                if (optPass && optPass->multiDrawUsed) {
                    gbufferMultiDraw = getShader(kMultiDrawVertPath, gbufferFragPath);
                    if (!gbufferMultiDraw || gbufferMultiDraw == defaultShader ||
                        gbufferMultiDraw->ID == 0) {
                        gbufferMultiDraw = nullptr;
                    }
                }
                // Instancer parts with a Standard material write through the instanced vertex stage.
                Shader* gbufferInstancedStandard = nullptr;
                bool standardGroupsPresent = instancerState && !instancerState->viewBatches.empty();
                for (size_t i = 0; !standardGroupsPresent && i < drawItems.size(); ++i) {
                    standardGroupsPresent = drawItems[i].instanceGroup >= 0 && drawItems[i].projectModel == 0;
                }
                if (standardGroupsPresent) {
                    gbufferInstancedStandard = getShader(kInstancerStandardVertPath, gbufferFragPath);
                    if (!gbufferInstancedStandard || gbufferInstancedStandard == defaultShader ||
                        gbufferInstancedStandard->ID == 0) {
                        gbufferInstancedStandard = nullptr;
                    }
                }
                // as the main pass (identical positions, or the LEQUAL test would reject it).
                Shader* gbufferProjectPrograms[2][256] = {};
                bool gbufferProjectResolved[2][256] = {};
                const auto gbufferProjectProgram = [&](uint8_t model, bool instanced) -> Shader* {
                    if (model == 0) return nullptr;
                    if (!gbufferProjectResolved[instanced][model]) {
                        gbufferProjectResolved[instanced][model] = true;
                        const ProjectPrograms& programs = GetProjectPrograms(static_cast<ProjectModel>(model));
                        Shader* program = programs.gbufferFrag.empty() ? nullptr : getShader(instanced ? programs.instancedVert : programs.vert, programs.gbufferFrag);
                        gbufferProjectPrograms[instanced][model] =
                            (program && program != defaultShader && program->ID != 0) ? program : nullptr;
                    }
                    return gbufferProjectPrograms[instanced][model];
                };
                const MaterialShaderParameters* gbufferProjectLast = nullptr;
                Shader* active = nullptr;
                // Rain and puddles lower roughness per pixel, so every surface is drawn then.
                const bool skipRoughSurfaces = surfaceWetness <= 0.001f;
                const float reflectiveLimit = std::max(std::clamp(ssrSky.ssrMaxRoughness, 0.0f, 1.0f), 0.0001f);
                const auto surfaceStaysRough = [&](const RenderItem& item) {
                    const MaterialProperties& m = item.material;
                    float roughness;
                    if (m.pbrEnabled) {
                        if ((item.metallicRoughnessMapPath && !item.metallicRoughnessMapPath->empty()) ||
                            (item.roughnessMapPath && !item.roughnessMapPath->empty()) ||
                            m.clearcoat > 0.5f) return false;
                        roughness = m.roughness;
                    } else {
                        roughness = 1.0f - std::clamp(m.shininess / 256.0f, 0.0f, 1.0f);
                    }
                    // The surface target is half float: compare what the shader would read back.
                    roughness = glm::unpackHalf2x16(glm::packHalf2x16(glm::vec2(std::clamp(roughness, 0.03f, 1.0f)))).x;
                    return roughness >= reflectiveLimit;
                };
                for (const RenderItem& item : drawItems) {
                    if (item.instanceFollower) continue;
                    if (item.grassBatch >= 0 || item.waterBatch >= 0 || item.oceanItem || item.billboardBatch >= 0) continue;   // generated in the vertex shader; not in the G-buffer
                    const bool drawsBatch = item.multiDrawBatch >= 0 && gbufferMultiDraw != nullptr;
                    if ((item.mesh == nullptr && !drawsBatch) || !item.sortOpaque || item.unlit ||
                        item.isUiCanvas3D) {
                        continue;
                    }
                    if (item.projectModel != 0 &&
                        !GetProjectPrograms(static_cast<ProjectModel>(item.projectModel)).reflections) continue;
                    // Null when the item is not project shader or its project shader variant did not build (it then
                    // writes through the plain G-buffer program, unanimated).
                    Shader* const projectProgram = drawsBatch ? nullptr : gbufferProjectProgram(item.projectModel, item.instanceGroup >= 0);
                    const bool standardGroup = item.projectModel == 0 && item.instanceGroup >= 0;
                    const bool standardInstanced = standardGroup && gbufferInstancedStandard != nullptr;
                    // An instancer leader has no meaningful non-instanced draw (its model is just
                    // the first instance), so without its instanced program it writes nothing.
                    if (item.instancerBatch >= 0 && !projectProgram && !standardInstanced) {
                        continue;
                    }
                    const bool projectCutoutItem =
                        projectProgram && GetProjectPrograms(static_cast<ProjectModel>(item.projectModel)).cutout;
                    const bool projectArrayItem =
                        projectProgram && ProfileUsesArrays(static_cast<ProjectModel>(item.projectModel));
                    // SSR's weight is exactly zero from maxRoughness up, and the cleared surface
                    // reads as roughness 1, so a surface that can only be that rough is left out.
                    if (skipRoughSurfaces && !projectProgram && surfaceStaysRough(item)) continue;
                    Shader* want = drawsBatch ? gbufferMultiDraw
                                 : projectProgram ? projectProgram
                                 : standardInstanced ? gbufferInstancedStandard
                                 : (item.wantsGpuSkinning && gbufferSkinned &&
                                    gbufferSkinned->ID != 0) ? gbufferSkinned : gbufferStatic;
                    if (want != active) {
                        active = want;
                        active->use();
                        uploadStereoUniforms(active);
                        active->setMat4("view", view);
                        active->setMat4("projection", proj);
                        active->setVec3("viewPos", camera.position);
                        active->setInt("normalMap", 2);
                        active->setInt("metallicRoughnessMap", 12);
                        active->setInt("heightMap", 15);
                        if (Modularity::HardwareProfile::Static().maxTextureImageUnits >= 20) {
                            active->setInt("metallicMap", 17);
                            active->setInt("roughnessMap", 18);
                        }
                        // Same wetness inputs as the forward pass, so SSR sees the
                        // glossy wet roughness and the puddle normals it shades with.
                        active->setFloat("surfaceWetness", surfaceWetness);
                        active->setFloat("rainAmount", weatherDrive.active
                            ? std::clamp(weatherDrive.rainAmount, 0.0f, 1.0f) : 0.0f);
                        active->setFloat("puddleAmount", std::clamp(ssrSky.puddleAmount, 0.0f, 1.0f));
                        active->setFloat("wetTime", static_cast<float>(std::fmod(glfwGetTime(), 3600.0)));
                        if (projectProgram) {
                            gbufferProjectLast = nullptr;
                            active->setInt("texture1", 0);
                            active->setVec4("sceneWind", glm::vec4(sceneWind.direction, sceneWind.strength));
                            active->setFloat("sceneWindTurbulence", sceneWind.turbulence);
                            active->setFloat("sceneTime", sceneWind.time);
                            if (projectArrayItem) {
                                active->setInt("albedoArray", kProjectArrayAlbedoUnit);
                                active->setInt("normalArray", kProjectArrayNormalUnit);
                            }
                        }
                    }

                    const SceneObject* objPtr = item.obj;
                    active->setMat4("model", item.model);
                    active->setVec4("uvTransform", BuildSurfaceUvTransform(objPtr, item.material));
                    active->setVec4("uvRect", objPtr ? BuildSpriteUvRect(*objPtr)
                                                     : glm::vec4(0.0f, 0.0f, 1.0f, 1.0f));

                    bool wantSkin = false;
                    if (active == gbufferSkinned && objPtr && objPtr->hasSkeletalAnimation &&
                        objPtr->skeletal.enabled) {
                        const int safeLimit = std::max(0, item.boneLimit);
                        const int boneCount = std::min<int>(item.availableBones, safeLimit);
                        if (item.wantsGpuSkinning && boneCount > 0) {
                            active->setInt("boneCount", boneCount);
                            active->setMat4Array("bones", objPtr->skeletal.finalMatrices.data(),
                                                 boneCount);
                            wantSkin = true;
                        }
                    }
                    active->setBool("useSkinning", wantSkin);

                    active->setBool("usePbr", item.material.pbrEnabled);
                    active->setFloat("pbrMetallic", item.material.metallic);
                    active->setFloat("pbrRoughness", item.material.roughness);
                    active->setFloat("specularStrength", item.material.specularStrength);
                    active->setFloat("shininess", item.material.shininess);
                    active->setFloat("normalMapIntensity", item.material.normalMapIntensity);
                    active->setFloat("heightScale", item.material.heightScale);
                    active->setInt("parallaxSteps", item.material.parallaxSteps);
                    active->setBool("parallaxInvertHeight", item.material.parallaxInvertHeight);
                    active->setFloat("clearcoat", item.material.pbrEnabled
                        ? std::clamp(item.material.clearcoat, 0.0f, 1.0f) : 0.0f);
                    active->setFloat("clearcoatRoughness", std::clamp(item.material.clearcoatRoughness, 0.0f, 1.0f));
                    active->setBool("wetnessReceive", !(objPtr && objPtr->renderType == RenderType::Sprite));

                    // A Bark Array item's normal slot names a Texture2DArray, not a 2D image.
                    const std::string& nPath =
                        (item.normalMapPath && !projectArrayItem) ? *item.normalMapPath : emptyPath;
                    bool nUsed = false;
                    if (!nPath.empty()) {
                        if (auto* t = getTexture(nPath, item.material.textureFilter, true)) {
                            glActiveTexture(GL_TEXTURE2);
                            glBindTexture(GL_TEXTURE_2D, t->GetID());
                            nUsed = true;
                        }
                    }
                    if (projectProgram) {
                        const std::string& cAlbedoPath =
                            item.albedoTexturePath ? *item.albedoTexturePath : emptyPath;
                        if (projectArrayItem) {
                            const GLuint albedoArray = getTextureArray(cAlbedoPath);
                            const GLuint normalArray =
                                getTextureArray(item.normalMapPath ? *item.normalMapPath : emptyPath);
                            glActiveTexture(GL_TEXTURE0 + kProjectArrayAlbedoUnit);
                            glBindTexture(GL_TEXTURE_2D_ARRAY, albedoArray);
                            glActiveTexture(GL_TEXTURE0 + kProjectArrayNormalUnit);
                            glBindTexture(GL_TEXTURE_2D_ARRAY, normalArray);
                            nUsed = normalArray != 0;
                        } else {
                            Texture* albedo = cAlbedoPath.empty() ? nullptr
                                : getTexture(cAlbedoPath, item.material.textureFilter, true);
                            glActiveTexture(GL_TEXTURE0);
                            glBindTexture(GL_TEXTURE_2D, albedo ? albedo->GetID() : debugWhiteTexture);
                            // Project shaders can interpret the AO slot as packed data.
                            bool occUsed = false;
                            if (item.occlusionMapPath && !item.occlusionMapPath->empty()) {
                                if (Texture* occ = getTexture(*item.occlusionMapPath,
                                                              item.material.textureFilter, true)) {
                                    glActiveTexture(GL_TEXTURE14);
                                    glBindTexture(GL_TEXTURE_2D, occ->GetID());
                                    occUsed = true;
                                }
                            }
                            active->setInt("occlusionMap", 14);
                            active->setBool("hasOcclusionMap", occUsed);
                        }
                        glActiveTexture(GL_TEXTURE0);
                        UploadProjectMaterialUniforms(active, item.material.shaderParameters, gbufferProjectLast);
                        gbufferProjectLast = &item.material.shaderParameters;
                        active->setBool("meshHasAuxiliaryAxis", item.mesh && item.mesh->getUV2Components() >= 3);
                        active->setBool("meshHasAuxiliaryStreams", item.mesh && item.mesh->hasAuxiliaryStreams());
                        UploadCtiLodFade(active, item.instancerBatch >= 0 && instancerState
                            ? &instancerState->viewBatches[static_cast<size_t>(item.instancerBatch)].lodFade : nullptr,
                            camera.position);
                        float cutoff = std::clamp(item.material.alphaCutoff, 0.0f, 1.0f);
                        cutoff = projectCutoutItem ? (cutoff > 0.0f ? cutoff : 0.5f) : 0.0f;
                        active->setFloat("alphaCutoff", cutoff);
                        active->setFloat("materialAlpha", 1.0f);
                        // Match the forward pass: a dedicated mask replaces albedo alpha.
                        bool opacityUsed = false;
                        if (projectCutoutItem &&
                            Modularity::HardwareProfile::Static().maxTextureImageUnits >= 20 &&
                            item.opacityMapPath && !item.opacityMapPath->empty()) {
                            if (Texture* opacity = getTexture(*item.opacityMapPath, item.material.textureFilter)) {
                                glActiveTexture(GL_TEXTURE19);
                                glBindTexture(GL_TEXTURE_2D, opacity->GetID());
                                opacityUsed = true;
                            }
                        }
                        if (Modularity::HardwareProfile::Static().maxTextureImageUnits >= 20)
                            active->setInt("opacityMap", 19);
                        active->setBool("hasOpacityMap", opacityUsed);
                        glActiveTexture(GL_TEXTURE0);
                    }
                    active->setBool("hasNormalMap", nUsed);

                    const std::string& mrPath =
                        item.metallicRoughnessMapPath ? *item.metallicRoughnessMapPath : emptyPath;
                    bool mrUsed = false;
                    if (item.material.pbrEnabled && !mrPath.empty()) {
                        if (auto* t = getTexture(mrPath, item.material.textureFilter)) {
                            glActiveTexture(GL_TEXTURE12);
                            glBindTexture(GL_TEXTURE_2D, t->GetID());
                            mrUsed = true;
                        }
                    }
                    active->setBool("hasMetallicRoughnessMap", mrUsed);

                    const bool gbufSeparateUnits =
                        Modularity::HardwareProfile::Static().maxTextureImageUnits >= 20;
                    const std::string& mPath =
                        item.metallicMapPath ? *item.metallicMapPath : emptyPath;
                    bool mUsed = false;
                    if (gbufSeparateUnits && item.material.pbrEnabled && !mPath.empty()) {
                        if (auto* t = getTexture(mPath, item.material.textureFilter)) {
                            glActiveTexture(GL_TEXTURE17);
                            glBindTexture(GL_TEXTURE_2D, t->GetID());
                            mUsed = true;
                        }
                    }
                    active->setBool("hasMetallicMap", mUsed);

                    const std::string& rPath =
                        item.roughnessMapPath ? *item.roughnessMapPath : emptyPath;
                    bool rUsed = false;
                    if (gbufSeparateUnits && item.material.pbrEnabled && !rPath.empty()) {
                        if (auto* t = getTexture(rPath, item.material.textureFilter)) {
                            glActiveTexture(GL_TEXTURE18);
                            glBindTexture(GL_TEXTURE_2D, t->GetID());
                            rUsed = true;
                        }
                    }
                    active->setBool("hasRoughnessMap", rUsed);

                    const std::string& hPath = item.heightMapPath ? *item.heightMapPath : emptyPath;
                    bool hUsed = false;
                    if (item.material.heightScale > 0.0f && !hPath.empty()) {
                        if (auto* t = getTexture(hPath, item.material.textureFilter)) {
                            glActiveTexture(GL_TEXTURE15);
                            glBindTexture(GL_TEXTURE_2D, t->GetID());
                            hUsed = true;
                        }
                    }
                    active->setBool("hasHeightMap", hUsed);

                    const bool wantCCW = glm::determinant(glm::mat3(item.model)) >= 0.0f;
                    if (wantCCW != prepassFrontFaceCCW) {
                        applyFrontFace(wantCCW);
                        prepassFrontFaceCCW = wantCCW;
                    }
                    if (item.doubleSided == prepassCullEnabled) {
                        if (item.doubleSided) glDisable(GL_CULL_FACE);
                        else glEnable(GL_CULL_FACE);
                        prepassCullEnabled = !item.doubleSided;
                    }

                    if (drawsBatch) {
                        recordDrawCall();
                        optState->drawMultiDrawBatch(
                            *optPass, optState->multiDraw.batches[static_cast<size_t>(item.multiDrawBatch)]);
                        continue;
                    }
                    if (item.terrainBatch >= 0 && terrainState &&
                        static_cast<size_t>(item.terrainBatch) < terrainState->viewBatches.size()) {
                        const auto& terrainBatch = terrainState->viewBatches[static_cast<size_t>(item.terrainBatch)];
                        for (size_t chunk = 0; chunk < terrainBatch.count; ++chunk) {
                            recordMeshDraw();
                            terrainState->viewPool[terrainBatch.first + chunk]->draw();
                        }
                        continue;
                    }
                    recordMeshDraw();
                    if (item.instanceGroup >= 0 && (projectProgram || standardInstanced)) {
                        instanceState->draw(item.instanceGroup);
                    } else if (standardGroup) {
                        // The instanced G-buffer program did not build: the followers are skipped
                        // above, so write every member of the group one by one.
                        for (const glm::mat4& member :
                             instanceState->groups[static_cast<size_t>(item.instanceGroup)].matrices) {
                            active->setMat4("model", member);
                            item.mesh->draw();
                        }
                    } else {
                        item.mesh->draw();
                    }
                }
                applyFrontFace(true);

                Shader* uiSurface=getShader(defaultVertPath, "Resources/Shaders/ui_surface_frag.glsl");
                if (uiSurface && uiSurface!=defaultShader && uiSurface->ID) {
                    uiSurface->use();
                    uploadStereoUniforms(uiSurface);
                    uiSurface->setMat4("view",view); uiSurface->setMat4("projection",proj);
                    uiSurface->setVec4("uvRect",glm::vec4(0,0,1,1));
                    uiSurface->setInt("canvasTex",0);
                    glDisable(GL_CULL_FACE); glDepthMask(GL_TRUE);
                    for (const RenderItem& item : drawItems) {
                        if (!item.isUiCanvas3D || !item.obj || !item.mesh) continue;
                        const auto target=uiTargetViews.find(item.obj->id);
                        if (target==uiTargetViews.end() || !target->second.texture) continue;
                        uiSurface->setMat4("model",item.model);
                        uiSurface->setVec4("uvTransform",target->second.uvTransform);
                        uiSurface->setFloat("materialAlpha",item.material.alpha);
                        glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D,target->second.texture);
                        recordMeshDraw(); item.mesh->draw();
                    }
                    glDepthMask(GL_FALSE);
                }

                if (stereoPass) {
                    stereoState->geometryActive = false;
                    defaultShader = stereoState->monoDefault;
                }
                } // shared surface geometry
                if (stereoPass && !surfaceView) {
                    // Includes UI alpha-hit depth, used by both SSR and later AO/blur.
                    glBindFramebuffer(GL_READ_FRAMEBUFFER, stereoState->surfaceLayers[stereoEye]);
                    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, surfaceTarget.fbo);
                    glBlitFramebuffer(0, 0, width, height, 0, 0, width, height,
                                      GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT, GL_NEAREST);
                }

                const int ssrScale = ssrSky.ssrHalfResolution ? 2 : 1;
                const int ssrWidth = std::max(1, width / ssrScale);
                const int ssrHeight = std::max(1, height / ssrScale);
                ensureRenderTarget(ssrTarget, ssrWidth, ssrHeight, true, true, false);

                if (ssrTarget.fbo != 0 && ssrTarget.texture != 0) {
                    glBindFramebuffer(GL_FRAMEBUFFER, ssrTarget.fbo);
                    glViewport(0, 0, ssrWidth, ssrHeight);
                    glDisable(GL_DEPTH_TEST);
                    glDisable(GL_BLEND);
                    glDisable(GL_CULL_FACE);
                    glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
                    glClear(GL_COLOR_BUFFER_BIT);

                    ProfilerScope traceScope("SSR Trace+Composite", ProfilerSampleCategory::RenderDetail);
                    ssr->use();
                    ssr->setMat4("viewProj", proj * view);
                    ssr->setMat4("invViewProj", glm::inverse(proj * view));
                    ssr->setVec3("viewPos", camera.position);
                    ssr->setFloat("nearPlane", nearPlane);
                    ssr->setFloat("farPlane", farPlane);
                    ssr->setFloat("intensity", ssrSky.ssrIntensity);
                    ssr->setInt("steps", std::clamp(ssrSky.ssrSteps, 8, 256));
                    ssr->setInt("refineSteps", std::clamp(ssrSky.ssrRefineSteps, 0, 16));
                    ssr->setFloat("maxDistance", std::max(0.01f, ssrSky.ssrMaxDistance));
                    ssr->setFloat("thickness", std::max(0.001f, ssrSky.ssrThickness));
                    ssr->setFloat("maxRoughness", std::clamp(ssrSky.ssrMaxRoughness, 0.0f, 1.0f));
                    ssr->setVec2("screenSize", glm::vec2(static_cast<float>(width),
                                                         static_cast<float>(height)));

                    ssr->setInt("sceneColor", 0);
                    ssr->setInt("sceneDepth", 1);
                    ssr->setInt("sceneSurface", 12);
                    ssr->setInt("fallbackCube", 13);
                    glActiveTexture(GL_TEXTURE0);
                    glBindTexture(GL_TEXTURE_2D, sceneColorTextureForPass);
                    glActiveTexture(GL_TEXTURE1);
                    glBindTexture(GL_TEXTURE_2D, sceneDepthTextureForPass);
                    glActiveTexture(GL_TEXTURE12);
                    glBindTexture(GL_TEXTURE_2D, surfaceTexture);

                    // Image-based lighting reflects the same cube on every PBR
                    // surface, which counts as the forward pass reflecting the sky.
                    const bool forwardAlreadyReflectsSky =
                        (ssrSky.environmentReflections &&
                         ssrSky.environmentReflectionIntensity > 0.001f) ||
                        (ssrSky.environmentLightingIntensity > 0.001f && EnvironmentLightingSupported());
                    const bool hasCube = !forwardAlreadyReflectsSky &&
                                         skyboxReflectionTarget.cube != 0 &&
                                         skyboxReflectionTarget.hasCapture;
                    if (hasCube) {
                        glActiveTexture(GL_TEXTURE13);
                        glBindTexture(GL_TEXTURE_CUBE_MAP, skyboxReflectionTarget.cube);
                    }
                    ssr->setBool("hasFallbackCube", hasCube);

                    recordFullscreenDraw();
                    drawFullscreenQuad();

                    if (compositeShader && compositeShader->ID != 0) {
                        glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(previousFramebuffer));
                        glViewport(previousViewport[0], previousViewport[1],
                                   previousViewport[2], previousViewport[3]);
                        glEnable(GL_BLEND);
                        glBlendFuncSeparate(GL_ONE, GL_ONE_MINUS_SRC_ALPHA, GL_ZERO, GL_ONE);
                        compositeShader->use();
                        compositeShader->setInt("sourceTex", 0);
                        compositeShader->setFloat("opacity", 1.0f);
                        glActiveTexture(GL_TEXTURE0);
                        glBindTexture(GL_TEXTURE_2D, ssrTarget.texture);
                        recordFullscreenDraw();
                        drawFullscreenQuad();
                    }
                }

                glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(previousFramebuffer));
                glViewport(previousViewport[0], previousViewport[1],
                           previousViewport[2], previousViewport[3]);
                glActiveTexture(GL_TEXTURE0);
                glBindTexture(GL_TEXTURE_2D, 0);
                glDepthFunc(GL_LESS);
                glDepthMask(depthMask);
                glEnable(GL_DEPTH_TEST);
                glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
                if (blendEnabled) glEnable(GL_BLEND); else glDisable(GL_BLEND);
                if (cullFace) { glEnable(GL_CULL_FACE); glCullFace(prevCullMode); }
                else glDisable(GL_CULL_FACE);
            }
        }
    }

    if (skybox && (!reflectionCapturePass || (mirrorPassEnv.active && mirrorPassEnv.volumetrics)) &&
        sceneDepthTextureForPass != 0 && !lights.empty()) {
        const SkyboxSettings& volSky = skybox->getSettings();
        RenderTarget& volumetricTarget = reflectionCapturePass ? mirrorVolumetricTarget : this->volumetricTarget;
        RenderTarget& volumetricBlurTarget =
            reflectionCapturePass ? mirrorVolumetricBlurTarget : this->volumetricBlurTarget;
        // Only shadowed lights scatter, and only the ones that ask to.
        const auto scatters = [](const LightUniform& l) {
            return l.volumetric && l.shadowKind > 0 && l.shadowMapIndex >= 0 && l.intensity > 0.0f;
        };
        const bool anyShadowedLight = std::any_of(lights.begin(), lights.end(), scatters);
        Shader* volumetric = nullptr;
        if (volSky.volumetricEnabled && volSky.volumetricIntensity > 0.0f &&
            volSky.volumetricDensity > 0.0f && anyShadowedLight && width > 0 && height > 0) {
            volumetric = getShader(postVertPath, volumetricFragPath);
        }
        if (volumetric && volumetric->ID != 0) {
            MODU_PROFILE_SCOPE("Volumetric Lighting", ProfilerSampleCategory::RenderDetail);
            volumetricShader = volumetric;

            GLint previousFramebuffer = 0;
            GLint previousViewport[4] = {0, 0, 0, 0};
            glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &previousFramebuffer);
            glGetIntegerv(GL_VIEWPORT, previousViewport);

            const int volScale = volSky.volumetricHalfResolution ? 2 : 1;
            const int volWidth = std::max(1, width / volScale);
            const int volHeight = std::max(1, height / volScale);
            // Alpha carries linear view depth for the denoise pass; the composite ignores it.
            ensureRenderTarget(volumetricTarget, volWidth, volHeight, true, true, false);

            if (volumetricTarget.fbo != 0 && volumetricTarget.texture != 0) {
                glBindFramebuffer(GL_FRAMEBUFFER, volumetricTarget.fbo);
                glViewport(0, 0, volWidth, volHeight);
                glDisable(GL_DEPTH_TEST);
                glDisable(GL_BLEND);
                glDisable(GL_CULL_FACE);

                std::optional<ProfilerScope> volumetricPhase;
                volumetricPhase.emplace("Volumetric March", ProfilerSampleCategory::RenderDetail);
                volumetric->use();
                volumetric->setMat4("invViewProj", glm::inverse(proj * view));
                volumetric->setVec3("viewPos", camera.position);
                volumetric->setFloat("nearPlane", nearPlane);
                volumetric->setFloat("farPlane", farPlane);
                volumetric->setFloat("intensity", volSky.volumetricIntensity);
                volumetric->setInt("steps", std::clamp(volSky.volumetricSteps, 4, 256));
                volumetric->setFloat("scattering",
                                     std::clamp(volSky.volumetricScattering, -0.95f, 0.95f));
                volumetric->setFloat("density", std::max(0.0f, volSky.volumetricDensity));
                volumetric->setFloat("maxDistance", std::max(0.01f, volSky.volumetricMaxDistance));
                volumetric->setFloat("maxIntensity",
                                     std::max(0.0f, volSky.volumetricMaxIntensity));
                volumetric->setFloat("frameJitter",
                                     static_cast<float>(frameSerial % 64) * (1.0f / 64.0f));

                volumetric->setInt("sceneDepth", 2);
                volumetric->setInt("shadowCube0", 3);
                volumetric->setInt("shadowCube1", 4);
                volumetric->setInt("shadowCube2", 5);
                volumetric->setInt("shadowCube3", 6);
                volumetric->setInt("dirShadow0", 7);
                volumetric->setInt("dirShadow1", 8);
                volumetric->setInt("dirShadow2", 9);
                volumetric->setInt("dirShadow3", 10);

                size_t scatterCount = 0;
                for (const auto& l : lights) {
                    if (scatterCount >= kMaxLights) break;
                    if (!scatters(l)) continue;
                    const size_t i = scatterCount++;
                    volumetric->setInt(kLightNames.type[i], l.type);
                    volumetric->setVec3(kLightNames.dir[i], l.dir);
                    volumetric->setVec3(kLightNames.pos[i], l.pos);
                    volumetric->setVec3(kLightNames.color[i], l.color);
                    volumetric->setFloat(kLightNames.intensity[i], l.intensity);
                    volumetric->setFloat(kLightNames.range[i], l.range);
                    volumetric->setFloat(kLightNames.innerCos[i], l.inner);
                    volumetric->setFloat(kLightNames.outerCos[i], l.outer);
                    volumetric->setInt(kLightNames.shadowMap[i], l.shadowMapIndex);
                    volumetric->setInt(kLightNames.shadowKind[i], l.shadowKind);
                    volumetric->setFloat(kLightNames.shadowBias[i], l.shadowBias);
                    volumetric->setFloat(kLightNames.shadowFar[i], l.shadowFar);
                    volumetric->setMat4(kLightNames.shadowMatrix[i], l.shadowMatrix);
                }
                volumetric->setInt("lightCount", static_cast<int>(scatterCount));

                glActiveTexture(GL_TEXTURE2);
                glBindTexture(GL_TEXTURE_2D, sceneDepthTextureForPass);
                recordFullscreenDraw();
                drawFullscreenQuad();

                volumetricPhase.reset();
                volumetricPhase.emplace("Volumetric Denoise", ProfilerSampleCategory::RenderDetail);
                const int denoiseRadius = std::clamp(volSky.volumetricDenoiseRadius, 0, 8);
                if (volSky.volumetricDenoise && denoiseRadius > 0) {
                    Shader* blur = getShader(postVertPath, volumetricBlurFragPath);
                    if (blur && blur->ID != 0) {
                        ensureRenderTarget(volumetricBlurTarget, volWidth, volHeight,
                                           true, true, false);
                        if (volumetricBlurTarget.fbo != 0 && volumetricBlurTarget.texture != 0) {
                            blur->use();
                            blur->setInt("sourceTex", 0);
                            blur->setInt("radius", denoiseRadius);

                            const float texelX = 1.0f / static_cast<float>(std::max(volWidth, 1));
                            const float texelY = 1.0f / static_cast<float>(std::max(volHeight, 1));
                            glBindFramebuffer(GL_FRAMEBUFFER, volumetricBlurTarget.fbo);
                            glViewport(0, 0, volWidth, volHeight);
                            blur->setVec2("blurDirection", glm::vec2(texelX, 0.0f));
                            glActiveTexture(GL_TEXTURE0);
                            glBindTexture(GL_TEXTURE_2D, volumetricTarget.texture);
                            recordFullscreenDraw();
                            drawFullscreenQuad();

                            glBindFramebuffer(GL_FRAMEBUFFER, volumetricTarget.fbo);
                            glViewport(0, 0, volWidth, volHeight);
                            blur->setVec2("blurDirection", glm::vec2(0.0f, texelY));
                            glActiveTexture(GL_TEXTURE0);
                            glBindTexture(GL_TEXTURE_2D, volumetricBlurTarget.texture);
                            recordFullscreenDraw();
                            drawFullscreenQuad();
                        }
                    }
                }

                volumetricPhase.reset();
                volumetricPhase.emplace("Volumetric Composite", ProfilerSampleCategory::RenderDetail);
                if (compositeShader && compositeShader->ID != 0) {
                    glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(previousFramebuffer));
                    glViewport(previousViewport[0], previousViewport[1],
                               previousViewport[2], previousViewport[3]);
                    glEnable(GL_BLEND);
                    glBlendFuncSeparate(GL_ONE, GL_ONE, GL_ZERO, GL_ONE);
                    compositeShader->use();
                    compositeShader->setInt("sourceTex", 0);
                    compositeShader->setFloat("opacity", 1.0f);
                    glActiveTexture(GL_TEXTURE0);
                    glBindTexture(GL_TEXTURE_2D, volumetricTarget.texture);
                    recordFullscreenDraw();
                    drawFullscreenQuad();
                }

                glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(previousFramebuffer));
                glViewport(previousViewport[0], previousViewport[1],
                           previousViewport[2], previousViewport[3]);
                glActiveTexture(GL_TEXTURE0);
                glBindTexture(GL_TEXTURE_2D, 0);
                glEnable(GL_DEPTH_TEST);
                glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
                if (blendEnabled) {
                    glEnable(GL_BLEND);
                } else {
                    glDisable(GL_BLEND);
                }
                if (cullFace) {
                    glEnable(GL_CULL_FACE);
                    glCullFace(prevCullMode);
                } else {
                    glDisable(GL_CULL_FACE);
                }
            }
        }
    }

    if (!reflectionCapturePass && texelSplatPass == TexelSplatPass::None) renderXRRayVisuals(camera,allObjects,view,proj);

    if (stereoPass) {
        sunOnScreen = false;
        if (skybox) {
            const glm::vec4 clip = proj * view * glm::vec4(skybox->resolvedSunDirection(), 0.0f);
            if (clip.w > 0.0001f) {
                sunScreenUv = glm::vec2(clip) / clip.w * 0.5f + 0.5f;
                sunOnScreen = sunScreenUv.x >= 0 && sunScreenUv.x <= 1 &&
                              sunScreenUv.y >= 0 && sunScreenUv.y <= 1;
            }
        }
        postFxUseExternalTarget = true;
        const GLuint processed = applyPostProcessing(camera, allObjects,
            eyeTarget.texture, width, height, false,
            eyeTarget.depthTexture, &proj, &xrMotionHistory[stereoEye]);
        postFxUseExternalTarget = false;
        const GLuint source = findFramebufferForTexture(processed ? processed : eyeTarget.texture);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, source ? source : eyeTarget.fbo);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, stereoState->destinations[stereoEye]);
        glBlitFramebuffer(0, 0, width, height, 0, 0, width, height, GL_COLOR_BUFFER_BIT, GL_NEAREST);
#if MODULARITY_OPENGL_ES
        // The swapchain layer's depth attachment is never read or submitted to the
        // compositor (no XR_KHR_composition_layer_depth), so tell the tiler not to
        // write it back to memory.
        const GLenum swapchainDepth = GL_DEPTH_ATTACHMENT;
        glInvalidateFramebuffer(GL_DRAW_FRAMEBUFFER, 1, &swapchainDepth);
#endif
    }
    } // per-eye screen-space effects

    if (optPass) {
        OptimizationState::finishPass(*this, *optPass, optPassStats);
    }

    if (unbindFramebuffer) {
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
    }
}

void Renderer::renderXRRayVisuals(const Camera& camera, const std::vector<SceneObject>& sceneObjects,
                                  const glm::mat4& view, const glm::mat4& projection) {
    const auto& input=Modularity::XR::InputState();
    const bool preview=!input.sessionActive && xrDesktopPreview;
    if ((!input.sessionActive && !preview) || !planeMesh) return;
    Shader* rayProgram=nullptr;
    const GLboolean blend=glIsEnabled(GL_BLEND),depth=glIsEnabled(GL_DEPTH_TEST),cull=glIsEnabled(GL_CULL_FACE);
    GLboolean depthMask=GL_TRUE;glGetBooleanv(GL_DEPTH_WRITEMASK,&depthMask);
    GLint depthFunction=GL_LESS,srcRgb=GL_ONE,dstRgb=GL_ZERO,srcAlpha=GL_ONE,dstAlpha=GL_ZERO;
    glGetIntegerv(GL_DEPTH_FUNC,&depthFunction);
    glGetIntegerv(GL_BLEND_SRC_RGB,&srcRgb);glGetIntegerv(GL_BLEND_DST_RGB,&dstRgb);
    glGetIntegerv(GL_BLEND_SRC_ALPHA,&srcAlpha);glGetIntegerv(GL_BLEND_DST_ALPHA,&dstAlpha);
    bool programFailed=false;
    const auto ensureProgram=[&]() {
        if (rayProgram) return true;
        if (programFailed) return false;
        rayProgram=getShader(defaultVertPath,"Resources/Shaders/xr_ray_frag.glsl");
        if (!rayProgram || rayProgram==defaultShader || !rayProgram->ID) {rayProgram=nullptr;programFailed=true;return false;}
        rayProgram->use();rayProgram->setMat4("view",view);rayProgram->setMat4("projection",projection);
        rayProgram->setVec4("uvRect",glm::vec4(0,0,1,1));
        glEnable(GL_DEPTH_TEST);glDepthFunc(GL_LEQUAL);glDepthMask(GL_FALSE);
        glDisable(GL_CULL_FACE);glEnable(GL_BLEND);glBlendFunc(GL_SRC_ALPHA,GL_ONE_MINUS_SRC_ALPHA);
        return true;
    };
    for (const SceneObject& object : sceneObjects) {
        if (!object.hasXRRayInteractor || !object.xrRayInteractor.enabled ||
            !object.xrRayInteractor.showLineVisual || !IsObjectEnabledInHierarchy(object) ||
            (camera.cullingMask & (1u << (static_cast<unsigned>(object.layer)&31u)))==0) continue;
        const SceneObject* controller=&object;
        for (size_t hops=0; controller && !controller->hasXRActionBasedController && hops<sceneObjects.size(); ++hops) {
            const int parent=controller->parentId;controller=nullptr;
            if (parent<0) break;
            for (const auto& candidate : sceneObjects) if (candidate.id==parent) {controller=&candidate;break;}
        }
        if (!controller || !controller->hasXRActionBasedController || !controller->xrActionBasedController.enabled) continue;
        const auto& state=input.controller(controller->xrActionBasedController.hand==XRHand::Right
                                           ? Modularity::XR::XRDevice::Right : Modularity::XR::XRDevice::Left);
        if (!preview && (!state.active || (!state.aimPose.isTracked() && !state.gripPose.isTracked()))) continue;
        const auto& ray=object.xrRayInteractor;
        const glm::vec3 direction=glm::normalize(EulerXYZDegreesToQuat(object.rotation)*glm::vec3(0,0,-1));
        const glm::vec3 origin=object.position+EulerXYZDegreesToQuat(object.rotation)*ray.originOffset;
        float length=std::max(0.01f,ray.maxDistance);
        if (ray.hasHit) length=std::clamp(glm::dot(ray.hitPoint-origin,direction),0.0f,length);
        if (!std::isfinite(length) || length<0.025f) continue;
        const glm::vec3 middle=origin+direction*(length*0.5f+0.01f);
        glm::vec3 right=glm::cross(direction,camera.position-middle);
        if (glm::dot(right,right)<1e-8f) right=glm::cross(direction,camera.up);
        if (glm::dot(right,right)<1e-8f) continue;
        right=glm::normalize(right);
        if (!ensureProgram()) break;
        glm::mat4 model(1.0f);
        // Camera-facing quads give consistent thickness on desktop GL and GLES;
        // implementations are allowed to clamp native GL line width to one pixel.
        model[0]=glm::vec4(right*0.0035f,0);
        model[1]=glm::vec4(direction*(length-0.02f),0);
        model[2]=glm::vec4(glm::normalize(glm::cross(right,direction)),0);
        model[3]=glm::vec4(middle,1);
        rayProgram->setVec4("lineColor",ray.lineColor);rayProgram->setBool("reticle",false);
        rayProgram->setMat4("model",model);planeMesh->draw();recordMeshDraw();
        if (ray.hasHit) {
            const glm::mat4 eye=glm::inverse(view);
            model[0]=glm::vec4(glm::vec3(eye[0])*0.014f,0);
            model[1]=glm::vec4(glm::vec3(eye[1])*0.014f,0);
            model[2]=glm::vec4(glm::vec3(eye[2]),0);
            model[3]=glm::vec4(ray.hitPoint-direction*0.003f,1);
            rayProgram->setBool("reticle",true);rayProgram->setMat4("model",model);
            planeMesh->draw();recordMeshDraw();
        }
    }
    // Direct (poke) interactors near a canvas: a dot at the poke point, drawn over
    // everything so it stays visible inside the hand model. Larger and solid on touch.
    for (const SceneObject& object : sceneObjects) {
        if (!object.hasXRDirectInteractor || !object.xrDirectInteractor.enabled ||
            !object.xrDirectInteractor.uiHovering || !IsObjectEnabledInHierarchy(object) ||
            (camera.cullingMask & (1u << (static_cast<unsigned>(object.layer)&31u)))==0) continue;
        if (!ensureProgram()) break;
        const auto& direct=object.xrDirectInteractor;
        const float size=direct.uiTouching ? 0.016f : 0.011f;
        const glm::vec4 color=direct.uiTouching ? glm::vec4(0.35f,1.0f,0.55f,0.95f) : glm::vec4(1.0f,1.0f,1.0f,0.8f);
        const glm::mat4 eye=glm::inverse(view);
        glm::mat4 model(1.0f);
        model[0]=glm::vec4(glm::vec3(eye[0])*size,0);
        model[1]=glm::vec4(glm::vec3(eye[1])*size,0);
        model[2]=glm::vec4(glm::vec3(eye[2]),0);
        model[3]=glm::vec4(direct.uiPokePoint,1);
        glDisable(GL_DEPTH_TEST);
        rayProgram->setVec4("lineColor",color);rayProgram->setBool("reticle",true);
        rayProgram->setMat4("model",model);planeMesh->draw();recordMeshDraw();
        glEnable(GL_DEPTH_TEST);
    }
    glDepthMask(depthMask);glDepthFunc(depthFunction);
    glBlendFuncSeparate(srcRgb,dstRgb,srcAlpha,dstAlpha);
    if(blend)glEnable(GL_BLEND);else glDisable(GL_BLEND);
    if(depth)glEnable(GL_DEPTH_TEST);else glDisable(GL_DEPTH_TEST);
    if(cull)glEnable(GL_CULL_FACE);else glDisable(GL_CULL_FACE);
}

Renderer::ResolvedPostFX Renderer::gatherPostFX(const Camera& camera, const std::vector<SceneObject>& sceneObjects) const {
    ResolvedPostFX result;
    result.settings = MakeNeutralPostFXSettings();
    result.settings.hdrEnabled = false;

    const SceneObject* resolvedVolume = nullptr;
    float resolvedPriority = -FLT_MAX;
    float resolvedSpatialWeight = 0.0f;
    int resolvedIndex = -1;

    for (size_t i = 0; i < sceneObjects.size(); ++i) {
        const SceneObject& obj = sceneObjects[i];
        if (!IsObjectEnabledInHierarchy(obj) || !obj.hasPostFX || !obj.postFx.enabled) continue;

        const float spatialWeight =
            ComputePostFXVolumeSpatialWeight(obj, camera.position);
        const float blendWeight =
            glm::clamp(obj.postFx.blendWeight, 0.0f, 1.0f);
        const float polarization =
            glm::clamp(obj.postFx.distortionPolarization, 0.0f, 1.0f);
        const float polarizationVisibility =
            (polarization > 0.0001f && polarization < 0.9999f)
                ? 1.0f - polarization
                : 0.0f;
        if (spatialWeight *
                std::max(blendWeight, polarizationVisibility) <=
            0.0001f) {
            continue;
        }

        result.activeVolumeCount += 1;
        if (!resolvedVolume ||
            obj.postFx.priority > resolvedPriority ||
            (obj.postFx.priority == resolvedPriority && static_cast<int>(i) >= resolvedIndex)) {
            resolvedVolume = &obj;
            resolvedPriority = obj.postFx.priority;
            resolvedSpatialWeight = spatialWeight;
            resolvedIndex = static_cast<int>(i);
        }
    }

    if (!resolvedVolume) {
        return result;
    }

    PostFXSettings settings = MakeNeutralPostFXSettings();
    const float polarization =
        glm::clamp(resolvedVolume->postFx.distortionPolarization, 0.0f, 1.0f);
    const float weight =
        glm::clamp(resolvedSpatialWeight * polarization, 0.0f, 1.0f);
    settings.enabled = true;
    settings.isGlobal = resolvedVolume->postFx.isGlobal;
    settings.priority = resolvedVolume->postFx.priority;
    settings.blendWeight = weight;
    settings.blendRadius = resolvedVolume->postFx.blendRadius;
    settings.hdrEnabled = resolvedVolume->postFx.hdrEnabled;
    settings.toneMapper = resolvedVolume->postFx.toneMapper;
    settings.whitePoint = glm::mix(settings.whitePoint, resolvedVolume->postFx.whitePoint, weight);
    settings.gamma = glm::mix(settings.gamma, resolvedVolume->postFx.gamma, weight);

    if (resolvedVolume->postFx.bloomEnabled) {
        settings.bloomEnabled = true;
        settings.bloomThreshold = glm::mix(settings.bloomThreshold, resolvedVolume->postFx.bloomThreshold, weight);
        settings.bloomSoftKnee = glm::mix(settings.bloomSoftKnee, resolvedVolume->postFx.bloomSoftKnee, weight);
        settings.bloomIntensity = glm::mix(0.0f, resolvedVolume->postFx.bloomIntensity, weight);
        settings.bloomRadius = glm::mix(settings.bloomRadius, resolvedVolume->postFx.bloomRadius, weight);
    }
    if (resolvedVolume->postFx.colorAdjustEnabled) {
        settings.colorAdjustEnabled = true;
        settings.exposure = glm::mix(settings.exposure, resolvedVolume->postFx.exposure, weight);
        settings.contrast = glm::mix(settings.contrast, resolvedVolume->postFx.contrast, weight);
        settings.saturation = glm::mix(settings.saturation, resolvedVolume->postFx.saturation, weight);
        settings.colorFilter = glm::mix(settings.colorFilter, resolvedVolume->postFx.colorFilter, weight);
    }
    if (resolvedVolume->postFx.motionBlurEnabled) {
        settings.motionBlurEnabled = true;
        settings.motionBlurStrength = glm::mix(0.0f, resolvedVolume->postFx.motionBlurStrength, weight);
        settings.motionBlurThreshold = glm::mix(settings.motionBlurThreshold, resolvedVolume->postFx.motionBlurThreshold, weight);
        settings.motionBlurClamp = glm::mix(settings.motionBlurClamp, resolvedVolume->postFx.motionBlurClamp, weight);
    }
    if (resolvedVolume->postFx.lensFlareEnabled) {
        settings.lensFlareEnabled = true;
        settings.lensFlareIntensity = glm::mix(0.0f, resolvedVolume->postFx.lensFlareIntensity, weight);
        settings.lensFlareThreshold = glm::mix(settings.lensFlareThreshold, resolvedVolume->postFx.lensFlareThreshold, weight);
        settings.lensFlareGhosts = resolvedVolume->postFx.lensFlareGhosts;
        settings.lensFlareGhostSpacing = glm::mix(settings.lensFlareGhostSpacing, resolvedVolume->postFx.lensFlareGhostSpacing, weight);
        settings.lensFlareHaloRadius = glm::mix(settings.lensFlareHaloRadius, resolvedVolume->postFx.lensFlareHaloRadius, weight);
        settings.lensFlareStreak = glm::mix(settings.lensFlareStreak, resolvedVolume->postFx.lensFlareStreak, weight);
        settings.lensFlareTint = glm::mix(settings.lensFlareTint, resolvedVolume->postFx.lensFlareTint, weight);
        settings.lensFlareGhostsEnabled = resolvedVolume->postFx.lensFlareGhostsEnabled;
        settings.lensFlareHaloEnabled = resolvedVolume->postFx.lensFlareHaloEnabled;
        settings.lensFlareStreakEnabled = resolvedVolume->postFx.lensFlareStreakEnabled;
        settings.lensFlareGlowEnabled = resolvedVolume->postFx.lensFlareGlowEnabled;
        settings.lensFlareGlowSize = glm::mix(settings.lensFlareGlowSize, resolvedVolume->postFx.lensFlareGlowSize, weight);
        settings.lensFlareGlowIntensity = glm::mix(0.0f, resolvedVolume->postFx.lensFlareGlowIntensity, weight);
    }

    if (resolvedVolume->postFx.vignetteEnabled) {
        settings.vignetteEnabled = true;
        settings.vignetteIntensity = glm::mix(0.0f, resolvedVolume->postFx.vignetteIntensity, weight);
        settings.vignetteSmoothness = glm::mix(settings.vignetteSmoothness, resolvedVolume->postFx.vignetteSmoothness, weight);
    }
    if (resolvedVolume->postFx.chromaticAberrationEnabled) {
        settings.chromaticAberrationEnabled = true;
        settings.chromaticAmount = glm::mix(0.0f, resolvedVolume->postFx.chromaticAmount, weight);
    }
    if (resolvedVolume->postFx.sharpenEnabled) {
        settings.sharpenEnabled = true;
        settings.sharpenStrength = glm::mix(0.0f, resolvedVolume->postFx.sharpenStrength, weight);
    }
    if (resolvedVolume->postFx.ambientOcclusionEnabled) {
        settings.ambientOcclusionEnabled = true;
        settings.aoRadius = glm::mix(settings.aoRadius, resolvedVolume->postFx.aoRadius, weight);
        settings.aoStrength = glm::mix(0.0f, resolvedVolume->postFx.aoStrength, weight);
    }
    if (resolvedVolume->postFx.ditherEnabled) {
        settings.ditherEnabled = true;
        settings.ditherIntensity = glm::mix(0.0f, resolvedVolume->postFx.ditherIntensity, weight);
        settings.ditherColorBits = resolvedVolume->postFx.ditherColorBits;
        settings.ditherDarkAdjustment = glm::mix(0.0f, resolvedVolume->postFx.ditherDarkAdjustment, weight);
        settings.ditherPixelation = glm::mix(0.0f, resolvedVolume->postFx.ditherPixelation, weight);
        settings.ditherSize = glm::mix(1.0f, resolvedVolume->postFx.ditherSize, weight);
        settings.ditherContrast = glm::mix(0.0f, resolvedVolume->postFx.ditherContrast, weight);
        settings.ditherOffset = glm::mix(0.0f, resolvedVolume->postFx.ditherOffset, weight);
        settings.ditherPalette = resolvedVolume->postFx.ditherPalette;
        settings.ditherPattern = resolvedVolume->postFx.ditherPattern;
    }
    if (resolvedVolume->postFx.staticEnabled) {
        settings.staticEnabled = true;
        settings.staticIntensity = glm::mix(0.0f, resolvedVolume->postFx.staticIntensity, weight);
        settings.staticGrainScale = glm::mix(settings.staticGrainScale, resolvedVolume->postFx.staticGrainScale, weight);
        settings.staticDarkAreaInfluence = glm::mix(0.0f, resolvedVolume->postFx.staticDarkAreaInfluence, weight);
        settings.staticSpeed = glm::mix(0.0f, resolvedVolume->postFx.staticSpeed, weight);
        settings.staticMonochrome = resolvedVolume->postFx.staticMonochrome;
        settings.staticSparkle = glm::mix(0.0f, resolvedVolume->postFx.staticSparkle, weight);
    }
    if (resolvedVolume->postFx.staticDistortionEnabled) {
        settings.staticDistortionEnabled = true;
        settings.staticDistortionHorizontalJitterAmount =
            glm::mix(0.0f, resolvedVolume->postFx.staticDistortionHorizontalJitterAmount, weight);
        settings.staticDistortionLineDensity =
            glm::mix(settings.staticDistortionLineDensity, resolvedVolume->postFx.staticDistortionLineDensity, weight);
        settings.staticDistortionGlitchFrequency =
            glm::mix(0.0f, resolvedVolume->postFx.staticDistortionGlitchFrequency, weight);
        settings.staticDistortionStrength =
            glm::mix(0.0f, resolvedVolume->postFx.staticDistortionStrength, weight);
    }
    if (resolvedVolume->postFx.lensDistortionEnabled) {
        settings.lensDistortionEnabled = true;
        settings.lensDistortionAmount = glm::mix(0.0f, resolvedVolume->postFx.lensDistortionAmount, weight);
        settings.lensDistortionEdgeFalloff =
            glm::mix(settings.lensDistortionEdgeFalloff, resolvedVolume->postFx.lensDistortionEdgeFalloff, weight);
        settings.lensDistortionCenterOffset =
            glm::mix(settings.lensDistortionCenterOffset, resolvedVolume->postFx.lensDistortionCenterOffset, weight);
        settings.lensDistortionEdgeVignetteEnabled =
            resolvedVolume->postFx.lensDistortionEdgeVignetteEnabled;
        settings.lensDistortionEdgeVignetteIntensity =
            glm::mix(0.0f, resolvedVolume->postFx.lensDistortionEdgeVignetteIntensity, weight);
        settings.lensDistortionEdgeVignetteRadius =
            glm::mix(settings.lensDistortionEdgeVignetteRadius,
                     resolvedVolume->postFx.lensDistortionEdgeVignetteRadius, weight);
        settings.lensDistortionEdgeVignetteSoftness =
            glm::mix(settings.lensDistortionEdgeVignetteSoftness,
                     resolvedVolume->postFx.lensDistortionEdgeVignetteSoftness, weight);
        settings.lensDistortionEdgeVignetteColor =
            glm::mix(settings.lensDistortionEdgeVignetteColor,
                     resolvedVolume->postFx.lensDistortionEdgeVignetteColor, weight);
    }
    if (resolvedVolume->postFx.pixelationEnabled) {
        settings.pixelationEnabled = true;
        settings.pixelationSize =
            glm::mix(settings.pixelationSize, resolvedVolume->postFx.pixelationSize, weight);
    }
    if (resolvedVolume->postFx.posterizeEnabled) {
        settings.posterizeEnabled = true;
        settings.posterizeLevels = resolvedVolume->postFx.posterizeLevels;
    }
    if (resolvedVolume->postFx.scanlinesEnabled) {
        settings.scanlinesEnabled = true;
        settings.scanlinesIntensity =
            glm::mix(0.0f, resolvedVolume->postFx.scanlinesIntensity, weight);
        settings.scanlinesDensity =
            glm::mix(settings.scanlinesDensity, resolvedVolume->postFx.scanlinesDensity, weight);
        settings.scanlinesSpeed =
            glm::mix(0.0f, resolvedVolume->postFx.scanlinesSpeed, weight);
    }
    if (resolvedVolume->postFx.vhsOverlayEnabled) {
        settings.vhsOverlayEnabled = true;
        settings.vhsOverlayOpacity = glm::mix(0.0f, resolvedVolume->postFx.vhsOverlayOpacity, weight);
        settings.vhsOverlayScanlineStrength =
            glm::mix(0.0f, resolvedVolume->postFx.vhsOverlayScanlineStrength, weight);
        settings.vhsOverlayTapeNoise = glm::mix(0.0f, resolvedVolume->postFx.vhsOverlayTapeNoise, weight);
        settings.vhsOverlayChromaBleed = glm::mix(0.0f, resolvedVolume->postFx.vhsOverlayChromaBleed, weight);
        settings.vhsOverlayBottomNoiseBandHeight =
            glm::mix(0.0f, resolvedVolume->postFx.vhsOverlayBottomNoiseBandHeight, weight);
        settings.vhsOverlayBottomNoiseBandIntensity =
            glm::mix(0.0f, resolvedVolume->postFx.vhsOverlayBottomNoiseBandIntensity, weight);
        settings.vhsOverlayDistortionStrength =
            glm::mix(0.0f, resolvedVolume->postFx.vhsOverlayDistortionStrength, weight);
        settings.vhsOverlayAnimationSpeed =
            glm::mix(0.0f, resolvedVolume->postFx.vhsOverlayAnimationSpeed, weight);
        settings.vhsOverlayColorBleed =
            glm::mix(0.0f, resolvedVolume->postFx.vhsOverlayColorBleed, weight);
        settings.vhsOverlayBanding =
            glm::mix(0.0f, resolvedVolume->postFx.vhsOverlayBanding, weight);
        settings.vhsOverlaySignalMode = resolvedVolume->postFx.vhsOverlaySignalMode;
        settings.vhsOverlayDropouts =
            glm::mix(0.0f, resolvedVolume->postFx.vhsOverlayDropouts, weight);
    }
    if (resolvedVolume->postFx.wavyEnabled) {
        settings.wavyEnabled = true;
        settings.wavyAmplitude = glm::mix(0.0f, resolvedVolume->postFx.wavyAmplitude, weight);
        settings.wavyFrequency = glm::mix(settings.wavyFrequency, resolvedVolume->postFx.wavyFrequency, weight);
        settings.wavySpeed = glm::mix(0.0f, resolvedVolume->postFx.wavySpeed, weight);
        settings.wavyVertical = resolvedVolume->postFx.wavyVertical;
    }

    const float polarizationVisibility =
        (polarization > 0.0001f && polarization < 0.9999f)
            ? (1.0f - polarization) * resolvedSpatialWeight
            : 0.0f;
    settings.blendWeight =
        glm::clamp(polarizationVisibility, 0.0f, 1.0f);
    result.polarizationSettings = settings;
    result.hasPolarizationLayer = settings.blendWeight > 0.0001f;

    PostFXSettings fullSettings = resolvedVolume->postFx;
    fullSettings.blendWeight =
        glm::clamp(resolvedVolume->postFx.blendWeight *
                       resolvedSpatialWeight,
                   0.0f, 1.0f);
    AttenuatePostFXStrengths(fullSettings, fullSettings.blendWeight);
    result.settings = fullSettings;
    result.resolvedVolumeId = resolvedVolume->id;
    result.resolvedVolumeName = resolvedVolume->name;
    result.resolvedBlend = fullSettings.blendWeight;
    return result;
}

PostFXSettings Renderer::resolvePostFXSettings(const Camera& camera, const std::vector<SceneObject>& sceneObjects) const {
    return gatherPostFX(camera, sceneObjects).settings;
}

Renderer::PostFX2DScope Renderer::resolvePostFX2DScope(
    const Camera& camera, const std::vector<SceneObject>& sceneObjects) const {
    PostFX2DScope scope;
    const ResolvedPostFX resolved = gatherPostFX(camera, sceneObjects);
    if (!resolved.settings.enabled || resolved.activeVolumeCount <= 0 ||
        !resolved.settings.scope2DEnabled) {
        return scope;
    }
    scope.active = true;
    scope.mode = resolved.settings.scope2DMode;
    if (scope.mode == PostFX2DScopeMode::Band) {
        scope.minOrder = std::min(resolved.settings.scope2DMinOrder,
                                  resolved.settings.scope2DMaxOrder);
        scope.maxOrder = std::max(resolved.settings.scope2DMinOrder,
                                  resolved.settings.scope2DMaxOrder);
    } else {
        scope.minOrder = std::numeric_limits<int>::min();
        scope.maxOrder = resolved.settings.scope2DMaxOrder;
    }
    return scope;
}

unsigned int Renderer::postProcessTexture(const Camera& camera,
                                          const std::vector<SceneObject>& sceneObjects,
                                          unsigned int sourceTexture,
                                          int width,
                                          int height,
                                          bool allowHistory) {
    return applyPostProcessing(camera, sceneObjects, sourceTexture, width, height, allowHistory);
}

bool Renderer::postProcessFramebufferRegion(
    const Camera& camera, const std::vector<SceneObject>& sceneObjects,
    int x, int y, int width, int height, bool allowHistory) {
    if (!moduRenderContextLive() || width <= 0 || height <= 0) {
        return false;
    }

    const ResolvedPostFX resolved = gatherPostFX(camera, sceneObjects);
    if (!resolved.settings.enabled || resolved.activeVolumeCount <= 0) {
        return false;
    }

    GLint previousReadFramebuffer = 0;
    GLint previousDrawFramebuffer = 0;
    GLint previousViewport[4] = {0, 0, 0, 0};
    GLint previousScissorBox[4] = {0, 0, 0, 0};
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &previousReadFramebuffer);
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &previousDrawFramebuffer);
    glGetIntegerv(GL_VIEWPORT, previousViewport);
    glGetIntegerv(GL_SCISSOR_BOX, previousScissorBox);
    const GLboolean scissorEnabled = glIsEnabled(GL_SCISSOR_TEST);

    ensureRenderTarget(overlayCaptureTarget, width, height, false, false, false);
    if (overlayCaptureTarget.fbo == 0 || overlayCaptureTarget.texture == 0) {
        return false;
    }

    glDisable(GL_SCISSOR_TEST);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, previousReadFramebuffer);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, overlayCaptureTarget.fbo);
    glBlitFramebuffer(x, y, x + width, y + height,
                      0, 0, width, height,
                      GL_COLOR_BUFFER_BIT, GL_NEAREST);

    const unsigned int processed =
        applyPostProcessing(camera, sceneObjects, overlayCaptureTarget.texture,
                            width, height, allowHistory);
    const unsigned int presentedTexture =
        processed != 0 ? processed : overlayCaptureTarget.texture;
    const unsigned int presentedFramebuffer =
        findFramebufferForTexture(presentedTexture);
    if (presentedFramebuffer != 0) {
        glBindFramebuffer(GL_READ_FRAMEBUFFER, presentedFramebuffer);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, previousDrawFramebuffer);
        glBlitFramebuffer(0, 0, width, height,
                          x, y, x + width, y + height,
                          GL_COLOR_BUFFER_BIT, GL_NEAREST);
    }

    glBindFramebuffer(GL_READ_FRAMEBUFFER, previousReadFramebuffer);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, previousDrawFramebuffer);
    glViewport(previousViewport[0], previousViewport[1],
               previousViewport[2], previousViewport[3]);
    glScissor(previousScissorBox[0], previousScissorBox[1],
              previousScissorBox[2], previousScissorBox[3]);
    if (scissorEnabled) {
        glEnable(GL_SCISSOR_TEST);
    } else {
        glDisable(GL_SCISSOR_TEST);
    }
    return presentedFramebuffer != 0;
}

bool Renderer::beginBandPostFxRegion(int x, int y, int width, int height,
                                     int framebufferWidth, int framebufferHeight) {
    if (!moduRenderContextLive() || bandRegionActive ||
        width <= 0 || height <= 0 ||
        framebufferWidth <= 0 || framebufferHeight <= 0) {
        return false;
    }

    GLint previousDrawFramebuffer = 0;
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &previousDrawFramebuffer);

    ensureRenderTarget(bandLayerTarget, framebufferWidth, framebufferHeight,
                       true, false, false);
    if (bandLayerTarget.fbo == 0 || bandLayerTarget.texture == 0) {
        glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(previousDrawFramebuffer));
        return false;
    }

    const GLboolean scissorEnabled = glIsEnabled(GL_SCISSOR_TEST);
    GLint previousScissorBox[4] = {0, 0, 0, 0};
    glGetIntegerv(GL_SCISSOR_BOX, previousScissorBox);

    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, bandLayerTarget.fbo);
    glDisable(GL_SCISSOR_TEST);
    glViewport(0, 0, framebufferWidth, framebufferHeight);
    GLfloat previousClearColor[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    glGetFloatv(GL_COLOR_CLEAR_VALUE, previousClearColor);
    glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glClearColor(previousClearColor[0], previousClearColor[1],
                 previousClearColor[2], previousClearColor[3]);
    glScissor(previousScissorBox[0], previousScissorBox[1],
              previousScissorBox[2], previousScissorBox[3]);
    if (scissorEnabled) {
        glEnable(GL_SCISSOR_TEST);
    }

    bandRegionX = x;
    bandRegionY = y;
    bandRegionWidth = width;
    bandRegionHeight = height;
    bandPreviousFramebuffer = static_cast<int>(previousDrawFramebuffer);
    bandRegionActive = true;
    return true;
}

bool Renderer::endBandPostFxRegion(const Camera& camera,
                                   const std::vector<SceneObject>& sceneObjects,
                                   bool allowHistory) {
    if (!bandRegionActive) {
        return false;
    }
    bandRegionActive = false;

    const int x = bandRegionX;
    const int y = bandRegionY;
    const int width = bandRegionWidth;
    const int height = bandRegionHeight;
    const GLuint previousFramebuffer = static_cast<GLuint>(bandPreviousFramebuffer);

    if (!moduRenderContextLive()) {
        return false;
    }

    GLint previousViewport[4] = {0, 0, 0, 0};
    GLint previousScissorBox[4] = {0, 0, 0, 0};
    glGetIntegerv(GL_VIEWPORT, previousViewport);
    glGetIntegerv(GL_SCISSOR_BOX, previousScissorBox);
    const GLboolean scissorEnabled = glIsEnabled(GL_SCISSOR_TEST);
    const GLboolean blendEnabled = glIsEnabled(GL_BLEND);
    const GLboolean depthEnabled = glIsEnabled(GL_DEPTH_TEST);

    glDisable(GL_SCISSOR_TEST);

    ensureRenderTarget(bandCaptureTarget, width, height, true, false, false);
    if (bandCaptureTarget.fbo == 0 || bandCaptureTarget.texture == 0) {
        glBindFramebuffer(GL_FRAMEBUFFER, previousFramebuffer);
        return false;
    }
    glBindFramebuffer(GL_READ_FRAMEBUFFER, bandLayerTarget.fbo);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, bandCaptureTarget.fbo);
    glBlitFramebuffer(x, y, x + width, y + height,
                      0, 0, width, height,
                      GL_COLOR_BUFFER_BIT, GL_NEAREST);

    postFxPreserveAlpha = true;
    const unsigned int processed =
        applyPostProcessing(camera, sceneObjects, bandCaptureTarget.texture,
                            width, height, allowHistory);
    postFxPreserveAlpha = false;
    const unsigned int presentedTexture =
        processed != 0 ? processed : bandCaptureTarget.texture;

    glBindFramebuffer(GL_FRAMEBUFFER, previousFramebuffer);
    bool composited = false;
    if (compositeShader && compositeShader->ID != 0) {
        glViewport(x, y, width, height);
        glDisable(GL_DEPTH_TEST);
        glEnable(GL_BLEND);
        glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
        compositeShader->use();
        compositeShader->setInt("sourceTex", 0);
        compositeShader->setFloat("opacity", 1.0f);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, presentedTexture);
        drawFullscreenQuad();
        composited = true;
    }

    glViewport(previousViewport[0], previousViewport[1],
               previousViewport[2], previousViewport[3]);
    glScissor(previousScissorBox[0], previousScissorBox[1],
              previousScissorBox[2], previousScissorBox[3]);
    if (scissorEnabled) {
        glEnable(GL_SCISSOR_TEST);
    } else {
        glDisable(GL_SCISSOR_TEST);
    }
    if (blendEnabled) {
        glEnable(GL_BLEND);
    } else {
        glDisable(GL_BLEND);
    }
    if (depthEnabled) {
        glEnable(GL_DEPTH_TEST);
    }
    return composited;
}

unsigned int Renderer::applyPostProcessing(const Camera& camera, const std::vector<SceneObject>& sceneObjects, unsigned int sourceTexture, int width, int height, bool allowHistory,
                                           unsigned int depthTexture, const glm::mat4* projection,
                                           MotionHistory* motionHistory) {
    MODU_PROFILE_SCOPE("Post Processing", ProfilerSampleCategory::RenderDetail);
    using Clock = std::chrono::steady_clock;

    const auto totalStart = Clock::now();
    if (!motionHistory && allowHistory) motionHistory = &viewportMotionHistory;
    ResolvedPostFX resolved;
    PostFXSettings settings;
    if (postFxSettingsOverrideActive) {
        settings = postFxSettingsOverride;
        resolved.settings = settings;
        resolved.activeVolumeCount = 1;
        resolved.resolvedBlend = settings.blendWeight;
    } else {
        MODU_PROFILE_SCOPE("PostFX Resolve", ProfilerSampleCategory::RenderDetail);
        resolved = gatherPostFX(camera, sceneObjects);
        settings = resolved.settings;
        if (resolved.hasPolarizationLayer && sourceTexture != 0 &&
            width > 0 && height > 0) {
            postFxSettingsOverrideActive = true;
            postFxSettingsOverride = resolved.polarizationSettings;
            postFxTargetOverride = &polarizationTarget;
            const unsigned int polarizedTexture =
                applyPostProcessing(camera, sceneObjects, sourceTexture,
                                    width, height, false, depthTexture, projection);
            postFxTargetOverride = nullptr;
            postFxSettingsOverrideActive = false;
            if (polarizedTexture != 0) {
                sourceTexture = polarizedTexture;
            }
        }
    }

    PostProcessStats& postStats = allowHistory ? viewportPostStats : previewPostStats;
    postStats = {};
    postStats.sourceTextureId = sourceTexture;
    postStats.sourceFramebufferId = findFramebufferForTexture(sourceTexture);
    postStats.activeVolumeCount = resolved.activeVolumeCount;
    postStats.resolvedVolumeId = resolved.resolvedVolumeId;
    postStats.resolvedVolumeName = resolved.resolvedVolumeName;
    postStats.resolvedBlend = resolved.resolvedBlend;
    postStats.activeEffectCount = CountEnabledPostEffects(settings);
    postStats.hdrEnabled = settings.hdrEnabled;

    bool wantsEffects = settings.enabled &&
        (HasMeaningfulToneMapping(settings) || settings.bloomEnabled || settings.colorAdjustEnabled ||
         settings.motionBlurEnabled || settings.vignetteEnabled || settings.lensFlareEnabled ||
         settings.chromaticAberrationEnabled || settings.sharpenEnabled ||
         settings.ambientOcclusionEnabled || settings.ditherEnabled ||
         settings.staticEnabled || settings.staticDistortionEnabled ||
         settings.lensDistortionEnabled || settings.pixelationEnabled ||
         settings.posterizeEnabled || settings.scanlinesEnabled ||
         settings.vhsOverlayEnabled ||
         settings.wavyEnabled);

    if (wantsEffects) {
#if MODULARITY_OPENGL_ES
        bool wireframe = false;
#else
        GLint polygonMode[2] = { GL_FILL, GL_FILL };
#ifdef GL_POLYGON_MODE
        glGetIntegerv(GL_POLYGON_MODE, polygonMode);
#endif
        bool wireframe = (polygonMode[0] == GL_LINE || polygonMode[1] == GL_LINE);
#endif
        if (wireframe) {
            wantsEffects = false;
            postStats.activeEffectCount = 0;
            postStats.hdrEnabled = false;
            postStats.skipReason = "wireframe_or_line_mode";
        }
    }

    if (!wantsEffects || !postShader || width <= 0 || height <= 0 || sourceTexture == 0) {
        if (postStats.skipReason.empty()) {
            if (!wantsEffects) {
                postStats.skipReason = "no_visible_effects";
            } else if (!postShader) {
                postStats.skipReason = "post_shader_unavailable";
            } else if (width <= 0 || height <= 0) {
                postStats.skipReason = "invalid_target_size";
            } else {
                postStats.skipReason = "missing_source_texture";
            }
        }
        postStats.totalMs = std::chrono::duration<float, std::milli>(Clock::now() - totalStart).count();
        postStats.finalPresentedTextureId = sourceTexture;
        postStats.finalPresentedFramebufferId = postStats.sourceFramebufferId;
        postStats.finalTextureDiffersFromSource = false;
        if (allowHistory) {
            displayTexture = sourceTexture;
            clearHistory();
        }
        if (motionHistory) motionHistory->valid = false;
        logPostFxDebug(postStats, allowHistory);
        return sourceTexture;
    }

    RenderTarget& target = postFxTargetOverride
                               ? *postFxTargetOverride
                               : (allowHistory ? postTarget
                                               : (postFxUseExternalTarget ? externalPostTarget
                                                                          : previewPostTarget));
    // Fullscreen passes never depth test, so none of the post targets carry depth.
    ensureRenderTarget(target, width, height, true, true, false);
    if (target.fbo == 0 || target.texture == 0) {
        postStats.skipReason = "post_target_unavailable";
        postStats.totalMs = std::chrono::duration<float, std::milli>(Clock::now() - totalStart).count();
        postStats.finalPresentedTextureId = sourceTexture;
        postStats.finalPresentedFramebufferId = postStats.sourceFramebufferId;
        postStats.finalTextureDiffersFromSource = false;
        if (allowHistory) {
            displayTexture = sourceTexture;
            clearHistory();
        }
        if (motionHistory) motionHistory->valid = false;
        logPostFxDebug(postStats, allowHistory);
        return sourceTexture;
    }

    const GLboolean previousBlend = glIsEnabled(GL_BLEND);
    const GLboolean previousDepthTest = glIsEnabled(GL_DEPTH_TEST);
    const GLboolean previousScissor = glIsEnabled(GL_SCISSOR_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_SCISSOR_TEST);
    struct PostRasterStateRestore {
        GLboolean blend, depth, scissor;
        ~PostRasterStateRestore() {
            if (blend) glEnable(GL_BLEND); else glDisable(GL_BLEND);
            if (depth) glEnable(GL_DEPTH_TEST); else glDisable(GL_DEPTH_TEST);
            if (scissor) glEnable(GL_SCISSOR_TEST); else glDisable(GL_SCISSOR_TEST);
        }
    } restorePostRaster{previousBlend, previousDepthTest, previousScissor};
    postStats.executionBegan = true;
    PostGpuTimer& gpuTimer = allowHistory ? viewportPostGpuTimer : auxPostGpuTimer;
    const int gpuSlot = beginPostGpuTimer(gpuTimer);
    unsigned int bloomTex = 0;
    if (settings.bloomEnabled && bloomDownShader && bloomUpShader) {
        bloomTex = renderBloom(postFxBloomChainOverride ? *postFxBloomChainOverride
                                                       : (allowHistory ? viewportBloomChain : auxBloomChain),
                               sourceTexture, width, height, settings, postStats);
    }
    stampPostGpuTimer(gpuTimer, gpuSlot, 1);

    const bool hasGeometry = depthTexture != 0 && projection && !postFxPreserveAlpha &&
        (!camera.orthographic || camera.orthoSize > 0.0f);
    const glm::mat4 view = camera.getViewMatrix();
    const glm::mat4 viewProjection = projection ? *projection * view : glm::mat4(1.0f);
    const double now = glfwGetTime();
    const double deltaTime = motionHistory ? now - motionHistory->time : 0.0;
    bool hasHistory = hasGeometry && motionHistory && motionHistory->valid &&
        motionHistory->width == width && motionHistory->height == height &&
        deltaTime > 0.00001 && deltaTime < 0.25 &&
        glm::distance(camera.position, motionHistory->position) < 2.0f &&
        glm::dot(camera.front, motionHistory->forward) > 0.5f;
    if (hasHistory) {
        for (int col = 0; col < 4; ++col) {
            for (int row = 0; row < 4; ++row) {
                if (std::abs((*projection)[col][row] - motionHistory->projection[col][row]) > 0.1f)
                    hasHistory = false;
            }
        }
    }
    const float shutterScale = hasHistory ? static_cast<float>((1.0 / 60.0) / deltaTime) : 0.0f;
    const glm::mat4 reprojection = hasHistory
        ? motionHistory->viewProjection * glm::inverse(viewProjection) : glm::mat4(1.0f);
    unsigned int aoTex = 0;
    // Retain the serialized radius scale used by existing scenes, expose meters in the UI.
    const float aoRadiusMeters = std::clamp(settings.aoRadius * 100.0f, 0.01f, 5.0f);
    if (settings.ambientOcclusionEnabled && settings.aoStrength > 0.0f && hasGeometry)
        aoTex = renderAmbientOcclusion(depthTexture, width, height, *projection, aoRadiusMeters);
    postStats.motionBlurUsed = settings.motionBlurEnabled && settings.motionBlurStrength > 0.0f && hasHistory;

    {
        MODU_PROFILE_SCOPE("PostFX Composite", ProfilerSampleCategory::RenderDetail);
        const auto compositeStart = Clock::now();
        glDisable(GL_DEPTH_TEST);
        postShader->use();
        postShader->setFloat("effectBlendWeight",
                             std::clamp(settings.blendWeight, 0.0f, 1.0f));
        postShader->setBool("preserveAlpha", postFxPreserveAlpha);
        postShader->setBool("enableHDR", settings.hdrEnabled);
        postShader->setInt("toneMapper", static_cast<int>(settings.toneMapper));
        postShader->setFloat("whitePoint", settings.whitePoint);
        postShader->setFloat("gamma", settings.gamma);
        postShader->setBool("enableBloom", settings.bloomEnabled && bloomTex != 0);
        postShader->setFloat("bloomIntensity", settings.bloomIntensity);
        postShader->setBool("enableColorAdjust", settings.colorAdjustEnabled);
        postShader->setFloat("exposure", settings.exposure);
        postShader->setFloat("autoExposure",
                             updateEyeAdaptation(sourceTexture, width, height, settings));
        const SkyboxSettings& weatherSky = SkySettingsOrDefault(skybox);
        // With 3D rain on, the world-space streaks replace these; lightning still applies.
        postShader->setFloat("rainAmount", (weatherDrive.active && !isRain3DActive()) ? weatherDrive.rainAmount : 0.0f);
        postShader->setFloat("rainOpacity", weatherSky.weather.rainOpacity);
        postShader->setFloat("rainSpeed", weatherSky.weather.rainSpeed);
        postShader->setFloat("rainScale", weatherSky.weather.rainScale);
        postShader->setFloat("rainTime", weatherTime);
        postShader->setFloat("lightningFlash", weatherDrive.active ? weatherDrive.flash : 0.0f);
        postShader->setBool("purkinjeEnabled", settings.purkinjeEnabled);
        postShader->setFloat("purkinjeStrength", settings.purkinjeStrength);
        postShader->setFloat("purkinjeThreshold", settings.purkinjeThreshold);
        postShader->setFloat("purkinjeRange", settings.purkinjeRange);
        postShader->setVec3("purkinjeTint", settings.purkinjeTint);
        postShader->setFloat("contrast", settings.contrast);
        postShader->setFloat("saturation", settings.saturation);
        postShader->setVec3("colorFilter", settings.colorFilter);
        glDisable(GL_BLEND);
        postShader->setBool("enableMotionBlur", postStats.motionBlurUsed);
        postShader->setMat4("currentToPreviousClip", reprojection);
        postShader->setMat4("inverseProjection", projection ? glm::inverse(*projection) : glm::mat4(1.0f));
        postShader->setFloat("motionShutterScale", shutterScale);
        postShader->setFloat("motionBlurStrength", settings.motionBlurStrength);
        postShader->setFloat("motionBlurThreshold", settings.motionBlurThreshold);
        postShader->setFloat("motionBlurClamp", settings.motionBlurClamp);
        postShader->setBool("hasHistory", hasHistory);
        postShader->setBool("enableVignette", settings.vignetteEnabled);
        postShader->setBool("enableLensFlare", settings.lensFlareEnabled);
        postShader->setFloat("lensFlareIntensity", std::max(0.0f, settings.lensFlareIntensity));
        postShader->setFloat("lensFlareThreshold", std::max(0.0f, settings.lensFlareThreshold));
        postShader->setInt("lensFlareGhosts", std::clamp(settings.lensFlareGhosts, 0, 8));
        postShader->setFloat("lensFlareGhostSpacing", settings.lensFlareGhostSpacing);
        postShader->setFloat("lensFlareHaloRadius", std::max(0.0f, settings.lensFlareHaloRadius));
        postShader->setFloat("lensFlareStreak", std::max(0.0f, settings.lensFlareStreak));
        postShader->setVec3("lensFlareTint", settings.lensFlareTint);
        postShader->setBool("lensFlareGhostsEnabled", settings.lensFlareGhostsEnabled);
        postShader->setBool("lensFlareHaloEnabled", settings.lensFlareHaloEnabled);
        postShader->setBool("lensFlareStreakEnabled", settings.lensFlareStreakEnabled);
        postShader->setBool("lensFlareGlowEnabled", settings.lensFlareGlowEnabled);
        postShader->setFloat("lensFlareGlowSize", std::max(0.0001f, settings.lensFlareGlowSize));
        postShader->setFloat("lensFlareGlowIntensity", std::max(0.0f, settings.lensFlareGlowIntensity));
        postShader->setVec2("lensFlareSunUv", sunScreenUv);
        postShader->setBool("lensFlareSunOnScreen", sunOnScreen);
        postShader->setFloat("lensFlareAspect",
                             (height > 0) ? (static_cast<float>(width) / static_cast<float>(height)) : 1.0f);
        postShader->setFloat("vignetteIntensity", settings.vignetteIntensity);
        postShader->setFloat("vignetteSmoothness", settings.vignetteSmoothness);
        postShader->setBool("enableChromatic", settings.chromaticAberrationEnabled);
        postShader->setFloat("chromaticAmount", settings.chromaticAmount);
        postShader->setBool("enableSharpen", settings.sharpenEnabled);
        postShader->setFloat("sharpenStrength", settings.sharpenStrength);
        postShader->setBool("enableAO", aoTex != 0);
        postShader->setFloat("aoRadius", aoRadiusMeters);
        postShader->setFloat("aoStrength", settings.aoStrength);
        postShader->setVec2("aoActiveSize", glm::vec2((width + 1) / 2, (height + 1) / 2));
        postShader->setBool("enableDither", settings.ditherEnabled);
        postShader->setFloat("ditherIntensity", settings.ditherIntensity);
        postShader->setInt("ditherColorBits", std::clamp(settings.ditherColorBits, 1, 8));
        postShader->setFloat("ditherDarkAdjustment", settings.ditherDarkAdjustment);
        postShader->setFloat("ditherPixelation", settings.ditherPixelation);
        postShader->setFloat("ditherSize", std::clamp(settings.ditherSize, 1.0f, 8.0f));
        postShader->setFloat("ditherContrast", std::clamp(settings.ditherContrast, -1.0f, 1.0f));
        postShader->setFloat("ditherOffset", std::clamp(settings.ditherOffset, -1.0f, 1.0f));
        postShader->setInt("ditherPalette", static_cast<int>(settings.ditherPalette));
        postShader->setInt("ditherPattern", static_cast<int>(settings.ditherPattern));
        postShader->setBool("enableStatic", settings.staticEnabled);
        postShader->setFloat("staticIntensity", settings.staticIntensity);
        postShader->setFloat("staticGrainScale", std::max(0.01f, settings.staticGrainScale));
        postShader->setFloat("staticDarkAreaInfluence", std::clamp(settings.staticDarkAreaInfluence, 0.0f, 4.0f));
        postShader->setFloat("staticSpeed", settings.staticSpeed);
        postShader->setBool("staticMonochrome", settings.staticMonochrome);
        postShader->setFloat("staticSparkle", std::clamp(settings.staticSparkle, 0.0f, 1.0f));
        postShader->setBool("enableStaticDistortion", settings.staticDistortionEnabled);
        postShader->setFloat("staticDistortionHorizontalJitterAmount",
                             std::max(0.0f, settings.staticDistortionHorizontalJitterAmount));
        postShader->setFloat("staticDistortionLineDensity",
                             std::max(1.0f, settings.staticDistortionLineDensity));
        postShader->setFloat("staticDistortionGlitchFrequency", std::max(0.0f, settings.staticDistortionGlitchFrequency));
        postShader->setFloat("staticDistortionStrength", std::max(0.0f, settings.staticDistortionStrength));
        postShader->setBool("enableLensDistortion", settings.lensDistortionEnabled);
        postShader->setFloat("lensDistortionAmount", settings.lensDistortionAmount);
        postShader->setFloat("lensDistortionEdgeFalloff", std::clamp(settings.lensDistortionEdgeFalloff, 0.0f, 1.0f));
        postShader->setVec2("lensDistortionCenterOffset",
                            glm::clamp(settings.lensDistortionCenterOffset, glm::vec2(-0.5f), glm::vec2(0.5f)));
        postShader->setBool("enableLensEdgeVignette",
                            settings.lensDistortionEdgeVignetteEnabled);
        postShader->setFloat("lensEdgeVignetteIntensity",
                             std::clamp(settings.lensDistortionEdgeVignetteIntensity, 0.0f, 1.0f));
        postShader->setFloat("lensEdgeVignetteRadius",
                             std::clamp(settings.lensDistortionEdgeVignetteRadius, 0.0f, 1.4142f));
        postShader->setFloat("lensEdgeVignetteSoftness",
                             std::clamp(settings.lensDistortionEdgeVignetteSoftness, 0.001f, 1.0f));
        postShader->setVec3("lensEdgeVignetteColor",
                            glm::clamp(settings.lensDistortionEdgeVignetteColor,
                                       glm::vec3(0.0f), glm::vec3(1.0f)));
        postShader->setBool("enablePixelation", settings.pixelationEnabled);
        postShader->setFloat("pixelationSize",
                             std::clamp(settings.pixelationSize, 1.0f, 64.0f));
        postShader->setBool("enablePosterize", settings.posterizeEnabled);
        postShader->setInt("posterizeLevels",
                           std::clamp(settings.posterizeLevels, 2, 64));
        postShader->setBool("enableScanlines", settings.scanlinesEnabled);
        postShader->setFloat("scanlinesIntensity",
                             std::clamp(settings.scanlinesIntensity, 0.0f, 1.0f));
        postShader->setFloat("scanlinesDensity",
                             std::clamp(settings.scanlinesDensity, 0.25f, 8.0f));
        postShader->setFloat("scanlinesSpeed", settings.scanlinesSpeed);
        postShader->setBool("enableVHSOverlay", settings.vhsOverlayEnabled);
        postShader->setFloat("vhsOverlayOpacity", std::clamp(settings.vhsOverlayOpacity, 0.0f, 1.0f));
        postShader->setFloat("vhsOverlayScanlineStrength", std::clamp(settings.vhsOverlayScanlineStrength, 0.0f, 1.0f));
        postShader->setFloat("vhsOverlayTapeNoise", std::clamp(settings.vhsOverlayTapeNoise, 0.0f, 1.0f));
        postShader->setFloat("vhsOverlayChromaBleed", std::clamp(settings.vhsOverlayChromaBleed, 0.0f, 1.0f));
        postShader->setFloat("vhsOverlayBottomNoiseBandHeight",
                             std::clamp(settings.vhsOverlayBottomNoiseBandHeight, 0.0f, 1.0f));
        postShader->setFloat("vhsOverlayBottomNoiseBandIntensity",
                             std::clamp(settings.vhsOverlayBottomNoiseBandIntensity, 0.0f, 2.0f));
        postShader->setFloat("vhsOverlayDistortionStrength",
                             std::clamp(settings.vhsOverlayDistortionStrength, 0.0f, 2.0f));
        postShader->setFloat("vhsOverlayAnimationSpeed",
                             std::max(0.0f, settings.vhsOverlayAnimationSpeed));
        postShader->setFloat("vhsOverlayColorBleed",
                             std::clamp(settings.vhsOverlayColorBleed, 0.0f, 1.0f));
        postShader->setFloat("vhsOverlayBanding",
                             std::clamp(settings.vhsOverlayBanding, 0.0f, 1.0f));
        postShader->setInt("vhsOverlaySignalMode",
                           std::clamp(static_cast<int>(settings.vhsOverlaySignalMode), 0, 5));
        postShader->setFloat("vhsOverlayDropouts",
                             std::clamp(settings.vhsOverlayDropouts, 0.0f, 1.0f));
        postShader->setBool("enableWavyEffect", settings.wavyEnabled);
        postShader->setFloat("wavyAmplitude", std::max(0.0f, settings.wavyAmplitude));
        postShader->setFloat("wavyFrequency", std::max(0.0f, settings.wavyFrequency));
        postShader->setFloat("wavySpeed", settings.wavySpeed);
        postShader->setBool("wavyVertical", settings.wavyVertical);
        postShader->setVec2("texelSize", glm::vec2(1.0f / width, 1.0f / height));
        postShader->setFloat("u_time", static_cast<float>(glfwGetTime()));

        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, sourceTexture);
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, bloomTex ? bloomTex : sourceTexture);
        glActiveTexture(GL_TEXTURE2);
        glBindTexture(GL_TEXTURE_2D, hasGeometry ? depthTexture : 0);
        if (postStats.motionBlurUsed) {
            // Use the same bilinear footprint for color and depth during blur.
            // Interpolated depth rejects color footprints straddling a silhouette.
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        }
        glActiveTexture(GL_TEXTURE3);
        glBindTexture(GL_TEXTURE_2D, aoTex);

        glBindFramebuffer(GL_FRAMEBUFFER, target.fbo);
        glViewport(0, 0, width, height);
        glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        drawFullscreenQuad();
        Modu2DStats::CountPostFxPass();
        if (postStats.motionBlurUsed) {
            // Scene depth uses nearest filtering everywhere else (SSR, AO, etc.).
            glActiveTexture(GL_TEXTURE2);
            glBindTexture(GL_TEXTURE_2D, depthTexture);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glActiveTexture(GL_TEXTURE3);
        }
        postStats.compositeExecuted = true;
        postStats.compositeDestinationTextureId = target.texture;
        postStats.compositeDestinationFramebufferId = target.fbo;
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glEnable(GL_DEPTH_TEST);
        postStats.compositeMs = std::chrono::duration<float, std::milli>(Clock::now() - compositeStart).count();
    }

    if (allowHistory) {
        displayTexture = target.texture;
    }

    // Matrix history only: no full-frame history texture, copies, or ghost accumulation.
    if (motionHistory) {
        motionHistory->valid = hasGeometry && settings.motionBlurEnabled;
        motionHistory->viewProjection = viewProjection;
        motionHistory->projection = projection ? *projection : glm::mat4(1.0f);
        motionHistory->position = camera.position;
        motionHistory->forward = camera.front;
        motionHistory->time = now;
        motionHistory->width = width;
        motionHistory->height = height;
    }

    stampPostGpuTimer(gpuTimer, gpuSlot, 2);
    postStats.gpuTotalMs = gpuTimer.totalMs;
    postStats.gpuBloomMs = gpuTimer.bloomMs;
    postStats.gpuCompositeMs = gpuTimer.compositeMs;
    postStats.totalMs = std::chrono::duration<float, std::milli>(Clock::now() - totalStart).count();
    postStats.finalPresentedTextureId = target.texture;
    postStats.finalPresentedFramebufferId = target.fbo;
    postStats.finalTextureDiffersFromSource = (target.texture != sourceTexture);
    logPostFxDebug(postStats, allowHistory);
    return target.texture;
}

void Renderer::renderWireframeOverlay(
    const Camera &camera, const std::vector<SceneObject> &allObjects,
    float fovDeg, float nearPlane, float farPlane, bool shadedSurface) {
#if MODULARITY_OPENGL_ES
  (void)camera;
  (void)allObjects;
  (void)fovDeg;
  (void)nearPlane;
  (void)farPlane;
  (void)shadedSurface;
  return;
#else
  if (camera.orthographic || currentWidth <= 0 || currentHeight <= 0)
    return;

  struct WireframeDrawItem {
    const SceneObject *obj = nullptr;
    Mesh *mesh = nullptr;
    glm::mat4 model = glm::mat4(1.0f);
    bool wantsGpuSkinning = false;
    bool doubleSided = false;
  };

  auto resolveMesh = [this](const SceneObject &obj) -> Mesh * {
    if (obj.renderType == RenderType::Cube)
      return cubeMesh;
    if (obj.renderType == RenderType::Sphere)
      return sphereMesh;
    if (obj.renderType == RenderType::Capsule)
      return capsuleMesh;
    if (obj.renderType == RenderType::Plane)
      return planeMesh;
    if (obj.renderType == RenderType::Mirror)
      return planeMesh;
    if (obj.renderType == RenderType::Sprite)
      return planeMesh;
    if (obj.renderType == RenderType::Torus)
      return torusMesh;
    if (obj.renderType == RenderType::OBJMesh && obj.meshId >= 0) {
      return g_objLoader.getMesh(obj.meshId);
    }
    if (obj.renderType == RenderType::Model && obj.meshId >= 0) {
      return modelMeshFor(obj);
    }
    return nullptr;
  };

  const RenderableList sceneObjects = renderables(allObjects);
  rebuildStaticMergeBatches(sceneObjects);
  std::vector<WireframeDrawItem> drawItems;
  drawItems.reserve(sceneObjects.size() + staticMergeBatches.size());
  for (const SceneObject &obj : sceneObjects) {
    if (!IsObjectEnabledInHierarchy(obj) || !DrawsOwnMesh(obj))
      continue;
    if (staticMergeSourceIds.find(obj.id) != staticMergeSourceIds.end())
      continue;

    Mesh *mesh = resolveMesh(obj);
    if (!mesh)
      continue;

    bool wantsGpuSkinning = obj.hasSkeletalAnimation && obj.skeletal.enabled &&
                            obj.skeletal.useGpuSkinning;
    const int boneLimit = std::max(0, obj.skeletal.maxBones);
    const int availableBones =
        static_cast<int>(obj.skeletal.finalMatrices.size());
    if (obj.hasSkeletalAnimation && obj.skeletal.enabled &&
        obj.skeletal.allowCpuFallback && boneLimit > 0 &&
        availableBones > boneLimit) {
      wantsGpuSkinning = false;
    }

    if (obj.renderType == RenderType::Model && obj.meshId >= 0 &&
        obj.hasSkeletalAnimation && obj.skeletal.enabled && !wantsGpuSkinning) {
      applyModelCpuSkinning(obj);
    }

    drawItems.push_back({
        &obj,
        mesh,
        BuildSceneObjectModelMatrix(obj, &camera.position, &camera.up),
        wantsGpuSkinning,
        obj.renderType == RenderType::Sprite ||
            obj.renderType == RenderType::Mirror,
    });
  }
  for (const StaticMergeBatch &batch : staticMergeBatches) {
    if (!batch.mesh)
      continue;
    drawItems.push_back(
        {nullptr, batch.mesh.get(), glm::mat4(1.0f), false, batch.doubleSided});
  }
  if (drawItems.empty())
    return;

  Shader *staticWireShader =
      getShader(selectionMaskVertPath, wireframeFragPath);
  Shader *skinnedWireShader = getShader(skinnedVertPath, wireframeFragPath);
  if (!staticWireShader || !skinnedWireShader)
    return;

  GLint previousFramebuffer = 0;
  GLint previousViewport[4] = {0, 0, currentWidth, currentHeight};
  GLint previousDepthFunc = GL_LESS;
  GLint previousCullMode = GL_BACK;
  GLint previousPolygonMode[2] = {GL_FILL, GL_FILL};
  GLfloat previousLineWidth = 1.0f;
  GLfloat previousPolygonOffsetFactor = 0.0f;
  GLfloat previousPolygonOffsetUnits = 0.0f;
  glGetIntegerv(GL_FRAMEBUFFER_BINDING, &previousFramebuffer);
  glGetIntegerv(GL_VIEWPORT, previousViewport);
  glGetIntegerv(GL_DEPTH_FUNC, &previousDepthFunc);
  glGetIntegerv(GL_CULL_FACE_MODE, &previousCullMode);
  glGetIntegerv(GL_POLYGON_MODE, previousPolygonMode);
  glGetFloatv(GL_LINE_WIDTH, &previousLineWidth);
  glGetFloatv(GL_POLYGON_OFFSET_FACTOR, &previousPolygonOffsetFactor);
  glGetFloatv(GL_POLYGON_OFFSET_UNITS, &previousPolygonOffsetUnits);

  const GLboolean previousDepthTest = glIsEnabled(GL_DEPTH_TEST);
  const GLboolean previousCullFace = glIsEnabled(GL_CULL_FACE);
  const GLboolean previousBlend = glIsEnabled(GL_BLEND);
  const GLboolean previousStencil = glIsEnabled(GL_STENCIL_TEST);
  const GLboolean previousPolygonOffsetLine =
      glIsEnabled(GL_POLYGON_OFFSET_LINE);
  GLboolean previousDepthMask = GL_TRUE;
  GLboolean previousColorMask[4] = {GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE};
  glGetBooleanv(GL_DEPTH_WRITEMASK, &previousDepthMask);
  glGetBooleanv(GL_COLOR_WRITEMASK, previousColorMask);

  glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
  glViewport(0, 0, currentWidth, currentHeight);
  glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
  glEnable(GL_DEPTH_TEST);
  glDepthFunc(shadedSurface ? GL_LEQUAL : GL_LESS);
  glDepthMask(shadedSurface ? GL_FALSE : GL_TRUE);
  glDisable(GL_BLEND);
  glDisable(GL_STENCIL_TEST);
  glPolygonMode(GL_FRONT_AND_BACK, GL_LINE);
  glLineWidth(1.0f);
  if (shadedSurface) {
    glEnable(GL_POLYGON_OFFSET_LINE);
    glPolygonOffset(-1.0f, -1.0f);
  } else {
    glDisable(GL_POLYGON_OFFSET_LINE);
  }

  const glm::mat4 view = camera.getViewMatrix();
  const glm::mat4 projection = BuildCameraProjection(
      camera, currentWidth, currentHeight, fovDeg, nearPlane, farPlane);
  const glm::vec4 wireColor = shadedSurface
                                  ? glm::vec4(0.035f, 0.045f, 0.065f, 1.0f)
                                  : glm::vec4(0.72f, 0.78f, 0.88f, 1.0f);

  Shader *activeShader = nullptr;
  for (const WireframeDrawItem &item : drawItems) {
    Shader *wireShader =
        item.wantsGpuSkinning ? skinnedWireShader : staticWireShader;
    if (wireShader != activeShader) {
      activeShader = wireShader;
      activeShader->use();
      activeShader->setMat4("view", view);
      activeShader->setMat4("projection", projection);
      activeShader->setVec4("wireColor", wireColor);
    }

    if (item.doubleSided) {
      glDisable(GL_CULL_FACE);
    } else {
      glEnable(GL_CULL_FACE);
      glCullFace(GL_BACK);
    }

    activeShader->setMat4("model", item.model);
    if (item.wantsGpuSkinning && item.obj) {
      const int boneCount = std::min<int>(
          static_cast<int>(item.obj->skeletal.finalMatrices.size()),
          std::max(0, item.obj->skeletal.maxBones));
      activeShader->setInt("boneCount", boneCount);
      activeShader->setBool("useSkinning", boneCount > 0);
      activeShader->setVec4("uvRect", glm::vec4(0.0f, 0.0f, 1.0f, 1.0f));
      if (boneCount > 0) {
        activeShader->setMat4Array(
            "bones", item.obj->skeletal.finalMatrices.data(), boneCount);
      }
    }

    recordMeshDraw();
    item.mesh->draw();
  }

  glColorMask(previousColorMask[0], previousColorMask[1], previousColorMask[2],
              previousColorMask[3]);
  if (previousDepthTest)
    glEnable(GL_DEPTH_TEST);
  else
    glDisable(GL_DEPTH_TEST);
  glDepthMask(previousDepthMask);
  glDepthFunc(previousDepthFunc);
  if (previousCullFace) {
    glEnable(GL_CULL_FACE);
    glCullFace(previousCullMode);
  } else {
    glDisable(GL_CULL_FACE);
  }
  if (previousBlend)
    glEnable(GL_BLEND);
  else
    glDisable(GL_BLEND);
  if (previousStencil)
    glEnable(GL_STENCIL_TEST);
  else
    glDisable(GL_STENCIL_TEST);
  if (previousPolygonOffsetLine) {
    glEnable(GL_POLYGON_OFFSET_LINE);
  } else {
    glDisable(GL_POLYGON_OFFSET_LINE);
  }
  glPolygonOffset(previousPolygonOffsetFactor, previousPolygonOffsetUnits);
  glPolygonMode(GL_FRONT, previousPolygonMode[0]);
  glPolygonMode(GL_BACK, previousPolygonMode[1]);
  glLineWidth(previousLineWidth);
  glBindFramebuffer(GL_FRAMEBUFFER, previousFramebuffer);
  glViewport(previousViewport[0], previousViewport[1], previousViewport[2],
             previousViewport[3]);
#endif
}

void Renderer::renderScene(const Camera &camera,
                           const std::vector<SceneObject> &sceneObjects,
                           int selectedId, float fovDeg, float nearPlane,
                           float farPlane, bool drawColliders,
                           const std::vector<int> *selectedIds,
                           SceneRenderMode renderMode, bool applyPostFX) {
  GiViewScope giViewScope(*this, true, camera.position);
  struct ViewSpanGuard {
    Renderer& r;
    explicit ViewSpanGuard(Renderer& renderer) : r(renderer) { r.gpuSpanBegin(r.primaryViewSpan); }
    ~ViewSpanGuard() { r.gpuSpanEnd(r.primaryViewSpan); }
  } viewSpanGuard(*this);
  resetStats(viewportStats);
  activeStats = &viewportStats;
#if MODULARITY_OPENGL_ES
  renderMode = SceneRenderMode::Normal;
#endif
  const bool drawShadedScene = renderMode != SceneRenderMode::Wireframe;
  if (drawShadedScene && !camera.orthographic) {
    MODU_PROFILE_SCOPE("Mirror Targets", ProfilerSampleCategory::RenderDetail);
    updateMirrorTargets(camera, sceneObjects, currentWidth, currentHeight,
                        fovDeg, nearPlane, farPlane);
  }
  if (drawShadedScene) {
    MODU_PROFILE_SCOPE("Scene Draw", ProfilerSampleCategory::RenderDetail);
    sceneDepthTextureForPass = sceneDepthTexture;
    sceneColorTextureForPass = viewportTexture;
    renderSceneView(camera, sceneObjects, currentWidth, currentHeight, true,
                        fovDeg, nearPlane, farPlane, true, true);
    sceneDepthTextureForPass = 0;
    sceneColorTextureForPass = 0;
#if !MODULARITY_OPENGL_ES
    // MODULARITY_RENDER_OPT_DUMP=<file.ppm> writes this view's raw scene colour once, on
    // its 300th frame, so a scene rendered with and without the optimizations can be
    // diffed pixel for pixel. A one-off blocking readback; nothing happens without it.
    static const char* dumpPath = std::getenv("MODULARITY_RENDER_OPT_DUMP");
    static int dumpCountdown = 300;
    if (dumpPath && dumpPath[0] != '\0' && dumpCountdown > 0 && --dumpCountdown == 0) {
      std::vector<unsigned char> pixels(static_cast<size_t>(currentWidth) * currentHeight * 3);
      glBindTexture(GL_TEXTURE_2D, viewportTexture);
      glPixelStorei(GL_PACK_ALIGNMENT, 1);
      glGetTexImage(GL_TEXTURE_2D, 0, GL_RGB, GL_UNSIGNED_BYTE, pixels.data());
      glPixelStorei(GL_PACK_ALIGNMENT, 4);
      glBindTexture(GL_TEXTURE_2D, 0);
      std::ofstream dump(dumpPath, std::ios::binary);
      dump << "P6\n" << currentWidth << " " << currentHeight << "\n255\n";
      dump.write(reinterpret_cast<const char*>(pixels.data()),
                 static_cast<std::streamsize>(pixels.size()));
      std::cerr << "[RenderOpt] wrote " << dumpPath << "\n";
    }
#endif
  } else if (!camera.orthographic) {
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    glViewport(0, 0, currentWidth, currentHeight);
    renderSkybox(camera.getViewMatrix(),
                 BuildCameraProjection(camera, currentWidth, currentHeight,
                                       fovDeg, nearPlane, farPlane));
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
  }
  if (renderMode != SceneRenderMode::Normal) {
    MODU_PROFILE_SCOPE("Wireframe Overlay",
                       ProfilerSampleCategory::RenderDetail);
    renderWireframeOverlay(camera, sceneObjects, fovDeg, nearPlane, farPlane,
                           renderMode == SceneRenderMode::ShadedWireframe);
  }
  selectionOutlineSourceScratch.clear();
  if (selectedIds && !selectedIds->empty()) {
    selectionOutlineSourceScratch.insert(selectionOutlineSourceScratch.end(),
                                         selectedIds->begin(),
                                         selectedIds->end());
  } else if (selectedId >= 0) {
    selectionOutlineSourceScratch.push_back(selectedId);
  }
  if (!camera.orthographic && drawColliders) {
    MODU_PROFILE_SCOPE("Collision Overlay",
                       ProfilerSampleCategory::RenderDetail);
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    glViewport(0, 0, currentWidth, currentHeight);
    renderCollisionOverlay(camera, sceneObjects, currentWidth, currentHeight,
                           fovDeg, nearPlane, farPlane,
                           selectionOutlineSourceScratch.empty()
                               ? nullptr
                               : &selectionOutlineSourceScratch);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
  }
#if !MODULARITY_RUNTIME_ONLY
  if (!camera.orthographic && !presenceAvatars.empty()) {
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    glViewport(0, 0, currentWidth, currentHeight);
    renderPresenceAvatars(camera, currentWidth, currentHeight, fovDeg,
                          nearPlane, farPlane);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
  }
#endif
  if (!camera.orthographic) {
    {
      MODU_PROFILE_SCOPE("Selection Outline",
                         ProfilerSampleCategory::RenderDetail);
      renderSelectionOutline(camera, sceneObjects,
                             selectionOutlineSourceScratch, fovDeg, nearPlane,
                             farPlane);
    }
#if !MODULARITY_RUNTIME_ONLY
    if (presenceSelectionCount > 0) {
      MODU_PROFILE_SCOPE("ModuNet Selections",
                         ProfilerSampleCategory::RenderDetail);
      const glm::mat4 projection = BuildCameraProjection(
          camera, currentWidth, currentHeight, fovDeg, nearPlane, farPlane);
      for (size_t i = 0; i < presenceSelectionCount && i < presenceSelections.size(); ++i) {
        const PresenceSelectionDraw& sel = presenceSelections[i];
        if (sel.ids.empty()) continue;
        renderSelectionOutlinePass(camera, sceneObjects, sel.ids, projection,
                                   framebuffer, currentWidth, currentHeight,
                                   nearPlane, 2.7f, 0.95f, false, framebuffer,
                                   &sel.color);
      }
    }
#endif
  }
  unsigned int result = 0;
  if (renderMode == SceneRenderMode::Normal && applyPostFX) {
    const glm::mat4 projection = BuildCameraProjection(camera, currentWidth, currentHeight,
                                                        fovDeg, nearPlane, farPlane);
    result = applyPostProcessing(camera, sceneObjects, viewportTexture,
                                 currentWidth, currentHeight, true, sceneDepthTexture, &projection);
  } else {
    viewportPostStats = {};
    clearHistory();
  }
  if (result) {
    displayTexture = result;
  } else {
    displayTexture = viewportTexture;
    viewportPostStats = {};
    clearHistory();
  }
  activeStats = nullptr;}

bool Renderer::renderStereoSceneToTargets(const Camera* eyes,
    const std::vector<SceneObject>& sceneObjects, const unsigned int* targets,
    int width, int height, const glm::mat4* projections, float nearPlane, float farPlane) {
    if (!moduRenderContextLive() || !eyes || !targets || !projections ||
        width <= 0 || height <= 0 || eyes[0].orthographic || eyes[1].orthographic) return false;
    GiViewScope giViewScope(*this, true, eyes[0].position);
    if (!stereoState) stereoState = std::make_unique<StereoState>();
    StereoState& stereo = *stereoState;
    if (stereo.rendering) return false;

    GLint draw = 0, read = 0, viewport[4]{};
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw);
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read);
    glGetIntegerv(GL_VIEWPORT, viewport);
    const GLboolean scissor = glIsEnabled(GL_SCISSOR_TEST);
    const auto previousOptimization = optimizationSettings;
    const glm::mat4* previousProjection = sceneProjectionOverride;
    RenderStats* previousStats = activeStats;
    stereo.monoDefault = defaultShader;
    struct Restore {
        Renderer& renderer;
        StereoState& stereo;
        GLint draw, read, viewport[4];
        GLboolean scissor;
        RenderOptimizationSettings optimization;
        const glm::mat4* projection;
        RenderStats* stats;
        ~Restore() {
            renderer.defaultShader = stereo.monoDefault;
            stereo.rendering = stereo.geometryActive = false;
            renderer.sceneProjectionOverride = projection;
            renderer.sceneDepthTextureForPass = renderer.sceneColorTextureForPass = 0;
            renderer.activeStats = stats;
            renderer.optimizationSettings = optimization;
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, draw);
            glBindFramebuffer(GL_READ_FRAMEBUFFER, read);
            glViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
            if (scissor) glEnable(GL_SCISSOR_TEST); else glDisable(GL_SCISSOR_TEST);
        }
    } restore{*this, stereo, draw, read, {viewport[0], viewport[1], viewport[2], viewport[3]},
              scissor, previousOptimization, previousProjection, previousStats};
    if (!stereo.ensure(width, height, colorPrecision != RendererColorPrecision::SDR8)) return false;
    const bool stereoSSR = skybox && skybox->getSettings().ssrEnabled &&
                           skybox->getSettings().ssrIntensity > 0.0f;
    if (stereoSSR && !stereo.ensureSurface()) return false;

    // Compile/cache actual material variants before touching either destination.
    // A failed project/custom variant falls back to complete per-eye rendering.
    stereo.geometryActive = true;
    stereo.multiviewDefault = getShader(defaultVertPath, defaultFragPath);
    if (!stereo.multiviewDefault || stereo.multiviewDefault == defaultShader ||
        !stereo.multiviewDefault->ID) return false;
    if (stereoSSR) {
        Shader* surfaceProgram = getShader(defaultVertPath, gbufferFragPath);
        if (!surfaceProgram || surfaceProgram == defaultShader || !surfaceProgram->ID) return false;
    }
    std::array<bool, 256> checkedProfiles{};
    bool checkedSkinned = false;
    stereo.checkedCustoms.clear();
    for (const auto& object : renderables(sceneObjects)) {
        if (!IsObjectEnabledInHierarchy(object) || !DrawsOwnMesh(object)) continue;
        // Camera-facing models are generated on the CPU and need an eye-specific
        // transform. Keep the established path until those models move to shaders.
        // Planar mirrors need no fallback: updateMirrorTargets below renders one reflection per eye.
        if (object.renderType == RenderType::Sprite && object.faceCamera) return false;
        const ProjectModel model = ResolveProjectModel(object);
        const auto valid = [&](const std::string& v, const std::string& f) {
            Shader* program = getShader(v, f);
            return program && program != defaultShader && program->ID;
        };
        if (model != ProjectModel::None) {
            const auto id = static_cast<uint8_t>(model);
            if (checkedProfiles[id]) continue;
            checkedProfiles[id] = true;
            const auto& profile = GetMaterialShaderProfile(static_cast<uint8_t>(model));
            if (!valid(profile.vert, profile.frag)) return false;
            if (profile.instancing && !valid(profile.instancedVert, profile.frag)) return false;
            if (profile.instancing && !profile.depthFrag.empty() &&
                !valid(profile.instancedVert, profile.depthFrag)) return false;
            if (stereoSSR && !profile.gbufferFrag.empty() &&
                (!valid(profile.vert, profile.gbufferFrag) ||
                 (profile.instancing && !valid(profile.instancedVert, profile.gbufferFrag)))) return false;
        } else if (object.vertexShaderPath.empty() && object.fragmentShaderPath.empty()) {
            if (object.hasSkeletalAnimation && !checkedSkinned) {
                checkedSkinned = true;
                if (!valid(skinnedVertPath, defaultFragPath)) return false;
            }
        } else {
            bool checked = false;
            for (const auto* other : stereo.checkedCustoms) {
                if (other->vertexShaderPath == object.vertexShaderPath &&
                    other->fragmentShaderPath == object.fragmentShaderPath &&
                    other->hasSkeletalAnimation == object.hasSkeletalAnimation) { checked = true; break; }
            }
            if (checked) continue;
            stereo.checkedCustoms.push_back(&object);
            if (!valid(object.vertexShaderPath.empty() && object.hasSkeletalAnimation
                           ? skinnedVertPath : object.vertexShaderPath,
                       object.fragmentShaderPath)) return false;
        }
    }
    stereo.geometryActive = false;

    Camera center = eyes[0];
    center.position = (eyes[0].position + eyes[1].position) * 0.5f;
    center.front = glm::normalize(eyes[0].front + eyes[1].front);
    center.up = glm::normalize(eyes[0].up + eyes[1].up);
    const glm::mat4 centerView = center.getViewMatrix();
    float left = std::numeric_limits<float>::max(), right = -left;
    float bottom = left, top = right, closest = left, farthest = 0;
    for (int eye = 0; eye < 2; ++eye) {
        stereo.eyes[eye] = eyes[eye];
        stereo.views[eye] = eyes[eye].getViewMatrix();
        stereo.projections[eye] = projections[eye];
        stereo.destinations[eye] = targets[eye];
        const glm::mat4 toCenter = centerView * glm::inverse(projections[eye] * stereo.views[eye]);
        for (int z : {-1, 1}) for (int y : {-1, 1}) for (int x : {-1, 1}) {
            const glm::vec4 h = toCenter * glm::vec4(x, y, z, 1);
            const glm::vec3 p = glm::vec3(h) / h.w;
            const float distance = -p.z;
            if (!(distance > 0) || !std::isfinite(distance)) return false;
            left = std::min(left, p.x / distance); right = std::max(right, p.x / distance);
            bottom = std::min(bottom, p.y / distance); top = std::max(top, p.y / distance);
            closest = std::min(closest, distance); farthest = std::max(farthest, distance);
        }
    }
    // One conservative frustum encloses both asymmetric (even canted) eye frusta.
    // Actual rasterization always uses the original runtime projections.
    closest *= 0.999f; farthest *= 1.001f;
    const glm::mat4 enclosingProjection = glm::frustum(left * closest, right * closest,
        bottom * closest, top * closest, closest, farthest);
    // A mono Hi-Z pyramid cannot reject objects for both eyes. Frustum culling,
    // sorting, static caches, indirect draws and project instancing still apply.
    optimizationSettings.hiZOcclusionCulling = false;
    optimizationSettings.lodOptimization = false;
    RenderTargetOptions options; options.hdr = true; options.depthSampleable = true;
    if (!stereo.textureView) {
        ensureRenderTarget(externalSceneTarget, width, height, options);
        if (!externalSceneTarget.fbo || !externalSceneTarget.depthTexture) return false;
    }
    glDisable(GL_SCISSOR_TEST);
    glDepthMask(GL_TRUE);
    // Both eyes' reflections, from each eye's own view and projection: the multiview pass
    // samples them per eye (frag.glsl mirror block).
    if (!center.orthographic) updateMirrorTargets(eyes, projections, 2, sceneObjects, width, height, nearPlane, farPlane);
    if (skybox) {
        glm::vec3 sun(0, 1, 0);
        const bool directional = MainDirectionalSunDirection(sceneObjects, sun);
        skybox->setDirectionalLight(sun, directional);
    }
    // Initialize each layer; the sky is depth-tested after opaque geometry and
    // before transparency, just as it is in the ordinary scene pass.
    for (int eye = 0; eye < 2; ++eye) {
        glBindFramebuffer(GL_FRAMEBUFFER, stereo.layers[eye]);
        glViewport(0, 0, width, height);
        const glm::vec3 color = eyes[eye].solidBackground ? eyes[eye].backgroundColor : glm::vec3(0);
        glClearColor(color.r, color.g, color.b, 1);
        glDepthMask(GL_TRUE);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    }
    resetStats(viewportStats); activeStats = &viewportStats;
    stereo.rendering = true;
    sceneProjectionOverride = &enclosingProjection;
    // The layered depth is not a sampler2D; screen effects receive resolved depth
    // inside renderSceneInternal, after all shared geometry has finished.
    sceneDepthTextureForPass = sceneColorTextureForPass = 0;
    glBindFramebuffer(GL_FRAMEBUFFER, stereo.framebuffer);
    glViewport(0, 0, width, height);
    center.solidBackground = eyes[0].solidBackground && eyes[1].solidBackground;
    renderSceneInternal(center, sceneObjects, width, height, false, FOV,
                        nearPlane, farPlane, true, !center.solidBackground);
    return true;
}

void Renderer::renderSceneToTarget(const Camera& camera,
                                   const std::vector<SceneObject>& sceneObjects,
                                   unsigned int targetFramebuffer,
                                   int width, int height,
                                   const glm::mat4& projection,
                                   float nearPlane, float farPlane,
                                   bool clearTarget) {
    renderSceneToTarget(camera, sceneObjects, targetFramebuffer, width, height,
                        projection, nearPlane, farPlane, clearTarget, false);
}

void Renderer::renderSceneToTarget(const Camera& camera,
                                   const std::vector<SceneObject>& sceneObjects,
                                   unsigned int targetFramebuffer,
                                   int width, int height,
                                   const glm::mat4& projection,
                                   float nearPlane, float farPlane,
                                   bool clearTarget, bool applyPostFX, int temporalView) {
    if (!moduRenderContextLive() || width <= 0 || height <= 0) {
        return;
    }
    GiViewScope giViewScope(*this, true, camera.position);

    GLint previousFramebuffer = 0;
    GLint previousReadFramebuffer = 0;
    GLint previousViewport[4] = {0, 0, 0, 0};
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &previousFramebuffer);
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &previousReadFramebuffer);
    glGetIntegerv(GL_VIEWPORT, previousViewport);
    const GLboolean previousScissor = glIsEnabled(GL_SCISSOR_TEST);
    if (applyPostFX) glDisable(GL_SCISSOR_TEST);
    struct TargetRenderStateRestore {
        GLint framebuffer = 0;
        GLint readFramebuffer = 0;
        GLint viewport[4] = {0, 0, 0, 0};
        GLboolean scissor = GL_FALSE;
        Renderer* renderer = nullptr;

        ~TargetRenderStateRestore() {
            glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
            glBindFramebuffer(GL_READ_FRAMEBUFFER, readFramebuffer);
            glViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
            if (scissor) glEnable(GL_SCISSOR_TEST);
            else glDisable(GL_SCISSOR_TEST);
            if (renderer) {
                renderer->sceneProjectionOverride = nullptr;
                renderer->activeStats = nullptr;
            }
        }
    } restore{previousFramebuffer,
              previousReadFramebuffer,
              {previousViewport[0], previousViewport[1], previousViewport[2], previousViewport[3]},
              previousScissor, this};

    resetStats(viewportStats);
    activeStats = &viewportStats;
    sceneProjectionOverride = &projection;

    unsigned int sceneFramebuffer = targetFramebuffer;
    if (applyPostFX) {
        RenderTargetOptions options;
        options.hdr = true;
        options.depthSampleable = true;
        ensureRenderTarget(externalSceneTarget, width, height, options);
        if (externalSceneTarget.fbo == 0 || externalSceneTarget.texture == 0) return;
        sceneFramebuffer = externalSceneTarget.fbo;
        if (!clearTarget) {
            glBindFramebuffer(GL_READ_FRAMEBUFFER, targetFramebuffer);
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, sceneFramebuffer);
            glBlitFramebuffer(0, 0, width, height, 0, 0, width, height,
                              GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT, GL_NEAREST);
        }
    }

    glBindFramebuffer(GL_FRAMEBUFFER, sceneFramebuffer);
    glViewport(0, 0, width, height);
    if (clearTarget) {
        // glClear obeys the depth write mask; a preceding transparent/UI pass
        // must not leave the next eye testing against stale depth.
        glDepthMask(GL_TRUE);
        if (camera.solidBackground) {
            glClearColor(camera.backgroundColor.r, camera.backgroundColor.g,
                         camera.backgroundColor.b, 1.0f);
        } else {
            glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        }
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    }

    if (!camera.orthographic) {
        MODU_PROFILE_SCOPE("Mirror Targets", ProfilerSampleCategory::RenderDetail);
        updateMirrorTargets(&camera, &projection, 1, sceneObjects, width, height, nearPlane, farPlane);
        glBindFramebuffer(GL_FRAMEBUFFER, sceneFramebuffer);
        glViewport(0, 0, width, height);
    }
    {
        MODU_PROFILE_SCOPE("Scene Draw", ProfilerSampleCategory::RenderDetail);
        sceneDepthTextureForPass = applyPostFX ? externalSceneTarget.depthTexture : 0;
        sceneColorTextureForPass = applyPostFX ? externalSceneTarget.texture : 0;
        renderSceneInternal(camera, sceneObjects, width, height, false, FOV, nearPlane, farPlane,
                            true, true);
        sceneDepthTextureForPass = 0;
        sceneColorTextureForPass = 0;
    }
    if (applyPostFX) {
        // A stable view index, rather than a rotating swapchain framebuffer, identifies
        // each eye. Desktop and preview cameras keep their own matrix history.
        postFxUseExternalTarget = true;
        const unsigned int processed = applyPostProcessing(
            camera, sceneObjects, externalSceneTarget.texture, width, height, false,
            externalSceneTarget.depthTexture, &projection,
            temporalView >= 0 && temporalView < static_cast<int>(xrMotionHistory.size())
                ? &xrMotionHistory[temporalView] : nullptr);
        postFxUseExternalTarget = false;
        const unsigned int presented = processed ? processed : externalSceneTarget.texture;
        const unsigned int sourceFramebuffer = findFramebufferForTexture(presented);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, sourceFramebuffer ? sourceFramebuffer : sceneFramebuffer);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, targetFramebuffer);
        glBlitFramebuffer(0, 0, width, height, 0, 0, width, height,
                          GL_COLOR_BUFFER_BIT, GL_NEAREST);

    }
}

unsigned int Renderer::reusePreview(int previewSlot, int width, int height) {
    const auto it = extraPreviewTargets.find(previewSlot);
    if (it == extraPreviewTargets.end() || it->second.fbo == 0 ||
        it->second.width != width || it->second.height != height) return 0;
    extraPreviewTargetLastUsed[previewSlot] = ++previewTargetUseSerial;
    return it->second.texture;
}

unsigned int Renderer::renderScenePreview(const Camera& camera, const std::vector<SceneObject>& sceneObjects, int width, int height, float fovDeg, float nearPlane, float farPlane, bool applyPostFX, int previewSlot, bool transparentBackground) {
    if (!moduRenderContextLive()) {
        return 0;
    }
    GiViewScope giViewScope(*this, false, camera.position);
    if (width <= 0 || height <= 0 || width > 4096 || height > 4096) {
        return 0;
    }

    GLint previousFramebuffer = 0;
    GLint previousViewport[4] = {0, 0, 0, 0};
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &previousFramebuffer);
    glGetIntegerv(GL_VIEWPORT, previousViewport);
    struct PreviewRenderStateRestore {
        GLint framebuffer = 0;
        GLint viewport[4] = {0, 0, 0, 0};
        Renderer* renderer = nullptr;

        ~PreviewRenderStateRestore() {
            glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
            glViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
            if (renderer) {
                renderer->activeStats = nullptr;
            }
        }
    } restore{previousFramebuffer,
              {previousViewport[0], previousViewport[1], previousViewport[2], previousViewport[3]},
              this};

    resetStats(previewStats);
    activeStats = &previewStats;
    RenderTarget& target = (previewSlot == 0) ? previewTarget : extraPreviewTargets[previewSlot];
    if (previewSlot != 0) {
        extraPreviewTargetLastUsed[previewSlot] = ++previewTargetUseSerial;
        purgePreviewTargetsIfNeeded(previewSlot);
    }
    {
        RenderTargetOptions previewOptions;
        previewOptions.alpha = transparentBackground;
        previewOptions.hdr = true;
        previewOptions.depthSampleable = true;
        ensureRenderTarget(target, width, height, previewOptions);
    }
    if (target.fbo == 0) {
        previewPostStats = {};
        return 0;
    }

    glBindFramebuffer(GL_FRAMEBUFFER, target.fbo);
    glViewport(0, 0, width, height);
    if (transparentBackground) {
        glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    } else if (camera.solidBackground) {
        glClearColor(camera.backgroundColor.r, camera.backgroundColor.g,
                     camera.backgroundColor.b, 1.0f);
    } else {
        glClearColor(0.1f, 0.1f, 0.1f, 1.0f);
    }
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

    if (!camera.orthographic) {
        MODU_PROFILE_SCOPE("Mirror Targets", ProfilerSampleCategory::RenderDetail);
        updateMirrorTargets(camera, sceneObjects, width, height, fovDeg, nearPlane, farPlane);
    }
    {
        MODU_PROFILE_SCOPE("Scene Draw", ProfilerSampleCategory::RenderDetail);
        sceneDepthTextureForPass = target.depthTexture;
        sceneColorTextureForPass = target.texture;
        renderSceneView(camera, sceneObjects, width, height, true, fovDeg, nearPlane, farPlane, true, !transparentBackground);
        sceneDepthTextureForPass = 0;
        sceneColorTextureForPass = 0;
    }
    if (!applyPostFX) {
        previewPostStats = {};
        return target.texture;
    }
    const glm::mat4 projection = BuildCameraProjection(camera, width, height, fovDeg, nearPlane, farPlane);
    unsigned int processed = applyPostProcessing(camera, sceneObjects, target.texture, width, height,
                                                 false, target.depthTexture, &projection,
                                                 &previewMotionHistory[previewSlot]);
    return processed ? processed : target.texture;
}

Mesh* Renderer::capsuleColliderMesh(float radius, float cylinderHalfHeight) {
    if (radius <= 0.0001f) return capsuleMesh;
    const float ratio = std::clamp(cylinderHalfHeight / radius, 0.0f, 64.0f);
    const int key = static_cast<int>(std::lround(ratio * 64.0f));
    auto it = capsuleColliderMeshes.find(key);
    if (it != capsuleColliderMeshes.end()) return it->second;

    if (capsuleColliderMeshes.size() >= 64) {
        for (auto& [existingKey, mesh] : capsuleColliderMeshes) delete mesh;
        capsuleColliderMeshes.clear();
    }

    std::vector<float> verts = generateCapsuleShape(1.0f, static_cast<float>(key) / 64.0f);
    if (verts.empty()) return capsuleMesh;
    Mesh* mesh = new Mesh(verts.data(), verts.size() * sizeof(float));
    capsuleColliderMeshes[key] = mesh;
    return mesh;
}

void Renderer::renderCollisionOverlay(const Camera& camera, const std::vector<SceneObject>& sceneObjects, int width, int height, float fovDeg, float nearPlane, float farPlane, const std::vector<int>* previewIds) {
#if MODULARITY_OPENGL_ES
    (void)camera;
    (void)sceneObjects;
    (void)width;
    (void)height;
    (void)fovDeg;
    (void)nearPlane;
    (void)farPlane;
    (void)previewIds;
    return;
#else
    if (camera.orthographic || !defaultShader || width <= 0 || height <= 0) return;
    std::unordered_set<int> previewSet;
    if (previewIds && !previewIds->empty()) {
        previewSet.insert(previewIds->begin(), previewIds->end());
    }

    GLint prevPoly[2] = { GL_FILL, GL_FILL };
    glGetIntegerv(GL_POLYGON_MODE, prevPoly);
    GLboolean depthTest = glIsEnabled(GL_DEPTH_TEST);
    GLboolean depthMask = GL_TRUE;
    glGetBooleanv(GL_DEPTH_WRITEMASK, &depthMask);
    GLboolean cullFace = glIsEnabled(GL_CULL_FACE);
    GLint prevCullMode = GL_BACK;
    glGetIntegerv(GL_CULL_FACE_MODE, &prevCullMode);
    GLboolean polyOffsetLine = glIsEnabled(GL_POLYGON_OFFSET_LINE);

    glPolygonMode(GL_FRONT_AND_BACK, GL_LINE);
    glDisable(GL_CULL_FACE);
    glEnable(GL_POLYGON_OFFSET_LINE);
    glPolygonOffset(-1.0f, -1.0f);

    Shader* active = defaultShader;
    active->use();
    active->setMat4("view", camera.getViewMatrix());
    active->setMat4("projection", BuildCameraProjection(camera, width, height, fovDeg, nearPlane, farPlane));
    active->setVec3("viewPos", camera.position);
    active->setBool("unlit", true);
    active->setBool("hasOverlay", false);
    active->setBool("hasNormalMap", false);
    active->setInt("lightCount", 0);
    active->setFloat("mixAmount", 0.0f);
    active->setVec3("materialColor", glm::vec3(0.2f, 1.0f, 0.2f));
    active->setFloat("ambientStrength", 1.0f);
    active->setFloat("specularStrength", 0.0f);
    active->setFloat("shininess", 1.0f);
    active->setInt("texture1", 0);
    active->setInt("overlayTex", 1);
    active->setInt("normalMap", 2);

    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, debugWhiteTexture ? debugWhiteTexture : (texture1 ? texture1->GetID() : 0));

    for (const auto& obj : sceneObjects) {
        if (!previewSet.empty() && previewSet.find(obj.id) == previewSet.end()) continue;
        if (!IsObjectEnabledInHierarchy(obj)) continue;
        if (!(obj.hasCollider && obj.collider.enabled) && !(obj.hasRigidbody && obj.rigidbody.enabled)) continue;

        Mesh* meshToDraw = nullptr;
        const OBJLoader::LoadedMesh* partsToDraw = nullptr;   // a model of several material parts
        glm::vec3 scale = obj.scale;
        glm::vec3 colliderOffset(0.0f);

        if (obj.hasCollider && obj.collider.enabled) {
            colliderOffset = obj.collider.offset;
            switch (obj.collider.type) {
                case ColliderType::Box:
                    meshToDraw = cubeMesh;
                    scale = obj.collider.boxSize;
                    break;
                case ColliderType::Capsule: {
                    const float capsuleRadius = std::max(0.01f,
                        std::max(obj.collider.boxSize.x, obj.collider.boxSize.z) * 0.5f);
                    const float capsuleHalfHeight =
                        std::max(0.05f, obj.collider.boxSize.y - capsuleRadius * 2.0f) * 0.5f;
                    meshToDraw = capsuleColliderMesh(capsuleRadius, capsuleHalfHeight);
                    scale = glm::vec3(capsuleRadius);
                    break;
                }
                case ColliderType::Sphere:
                    meshToDraw = sphereMesh;
                    scale = glm::vec3(std::max({obj.collider.boxSize.x, obj.collider.boxSize.y, obj.collider.boxSize.z}));
                    break;
                case ColliderType::Mesh:
                case ColliderType::ConvexMesh:
                    if (const OBJLoader::LoadedMesh* info = ColliderMeshInfo(obj)) {
                        meshToDraw = info->mesh.get();
                        partsToDraw = info;
                    }
                    scale = obj.scale;
                    break;
            }
        } else {
            switch (obj.renderType) {
                case RenderType::Cube:
                    meshToDraw = cubeMesh;
                    break;
                case RenderType::Sphere:
                    meshToDraw = sphereMesh;
                    break;
                case RenderType::Capsule:
                    meshToDraw = capsuleMesh;
                    break;
                case RenderType::Plane:
                    meshToDraw = planeMesh;
                    break;
                case RenderType::Sprite:
                    meshToDraw = planeMesh;
                    break;
                case RenderType::Torus:
                    meshToDraw = sphereMesh;
                    break;
                case RenderType::OBJMesh:
                    if (obj.meshId >= 0) meshToDraw = g_objLoader.getMesh(obj.meshId);
                    break;
                case RenderType::Model:
                    if (obj.meshId >= 0) {
                        meshToDraw = getModelLoader().getMesh(obj.meshId);
                        partsToDraw = getModelLoader().getMeshInfo(obj.meshId);
                    }
                    break;
                default:
                    break;
            }
        }

        if (!meshToDraw && (!partsToDraw || partsToDraw->partMeshIds.empty())) continue;

        glm::mat4 model(1.0f);
        model = glm::translate(model, obj.position);
        model = glm::rotate(model, glm::radians(obj.rotation.x), glm::vec3(1.0f, 0.0f, 0.0f));
        model = glm::rotate(model, glm::radians(obj.rotation.y), glm::vec3(0.0f, 1.0f, 0.0f));
        model = glm::rotate(model, glm::radians(obj.rotation.z), glm::vec3(0.0f, 0.0f, 1.0f));
        model = glm::translate(model, colliderOffset);
        model = glm::scale(model, scale);
        active->setMat4("model", model);

        if (meshToDraw) {
            meshToDraw->draw();
        } else {
            for (int part : partsToDraw->partMeshIds) {
                if (Mesh* mesh = getModelLoader().getMesh(part)) mesh->draw();
            }
        }
    }

    if (!polyOffsetLine) glDisable(GL_POLYGON_OFFSET_LINE);
    if (cullFace) glEnable(GL_CULL_FACE);
    if (depthTest) glEnable(GL_DEPTH_TEST);
    glPolygonMode(GL_FRONT_AND_BACK, prevPoly[0]);
#endif
}

#if !MODULARITY_RUNTIME_ONLY
void Renderer::renderPresenceAvatars(const Camera& camera, int width, int height, float fovDeg, float nearPlane, float farPlane) {
    if (presenceAvatars.empty() || !defaultShader || width <= 0 || height <= 0) return;

    GLboolean depthTest = glIsEnabled(GL_DEPTH_TEST);
    GLboolean cullFace = glIsEnabled(GL_CULL_FACE);
    glEnable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);  // imported art may have either winding

    Shader* active = defaultShader;
    active->use();
    active->setMat4("view", camera.getViewMatrix());
    active->setMat4("projection", BuildCameraProjection(camera, width, height, fovDeg, nearPlane, farPlane));
    active->setVec3("viewPos", camera.position);
    active->setBool("unlit", true);
    active->setBool("hasOverlay", false);
    active->setBool("hasNormalMap", false);
    active->setInt("lightCount", 0);
    active->setFloat("mixAmount", 0.0f);
    active->setFloat("ambientStrength", 1.0f);
    active->setFloat("specularStrength", 0.0f);
    active->setFloat("shininess", 1.0f);
    active->setInt("texture1", 0);
    active->setInt("overlayTex", 1);
    active->setInt("normalMap", 2);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, debugWhiteTexture ? debugWhiteTexture : (texture1 ? texture1->GetID() : 0));

    // Solid body in the member's colour.
    for (const PresenceAvatarDraw& avatar : presenceAvatars) {
        if (!avatar.meshIndices) continue;
        active->setMat4("model", avatar.model);
        active->setVec3("materialColor", avatar.color);
        for (int meshIndex : *avatar.meshIndices) {
            if (Mesh* mesh = getModelLoader().getMesh(meshIndex)) mesh->draw();
        }
    }

    if (!depthTest) glDisable(GL_DEPTH_TEST);
    if (cullFace) glEnable(GL_CULL_FACE);
}
#endif

bool Renderer::getObjectLocalBounds(const SceneObject& object,glm::vec3& center,glm::vec3& extents) {
    return TryGetObjectLocalBounds(object,center,extents);
}

void Renderer::renderSelectionOutline(const Camera& camera, const std::vector<SceneObject>& objects,
    const std::vector<int>& ids, float fovDeg, float nearPlane, float farPlane) {
    renderSelectionOutlinePass(camera, objects, ids,
        BuildCameraProjection(camera,currentWidth,currentHeight,fovDeg,nearPlane,farPlane),
        framebuffer,currentWidth,currentHeight,nearPlane,2.7f,.95f,true,framebuffer);
}

#if !MODULARITY_RUNTIME_ONLY
void Renderer::renderSelectionOutlineToTarget(const Camera& camera, const std::vector<SceneObject>& objects,
    const std::vector<int>& ids, const glm::mat4& projection, unsigned int targetFramebuffer,
    int width, int height, float nearPlane, float radiusPx, float opacity, bool animateSelection) {
    renderSelectionOutlinePass(camera,objects,ids,projection,targetFramebuffer,width,height,nearPlane,
                              std::clamp(radiusPx,.5f,8.f),std::clamp(opacity,0.f,1.f),animateSelection,
                              externalSceneTarget.fbo ? externalSceneTarget.fbo : targetFramebuffer);
}
#endif

void Renderer::renderSelectionOutlinePass(const Camera& camera, const std::vector<SceneObject>& allObjects,
    const std::vector<int>& selectedIds, const glm::mat4& projection, unsigned int targetFramebuffer,
    int width, int height, float nearPlane, float radiusPx, float opacity, bool animateSelection,
    unsigned int depthFramebuffer, const glm::vec3* colorOverride) {
    if (camera.orthographic) {
        return;
    }
    if (animateSelection) {
    const double nowSec = glfwGetTime();
    if (selectionOutlineLastUpdateSec <= 0.0 || nowSec < selectionOutlineLastUpdateSec) {
        selectionOutlineLastUpdateSec = nowSec;
    }
    float dt = static_cast<float>(nowSec - selectionOutlineLastUpdateSec);
    selectionOutlineLastUpdateSec = nowSec;
    dt = std::clamp(dt, 0.0f, 0.25f);

    selectionOutlineInputScratch.clear();
    selectionOutlineInputScratch.reserve(selectedIds.size());
    for (int id : selectedIds) {
        if (id >= 0) selectionOutlineInputScratch.push_back(id);
    }
    std::sort(selectionOutlineInputScratch.begin(), selectionOutlineInputScratch.end());
    selectionOutlineInputScratch.erase(
        std::unique(selectionOutlineInputScratch.begin(), selectionOutlineInputScratch.end()),
        selectionOutlineInputScratch.end());

    constexpr float kFadeInSeconds = 0.05f;
    constexpr float kFadeOutSeconds = 0.05f;
    constexpr float kSwapSeconds = 0.10f;
    const bool hasSelection = !selectionOutlineInputScratch.empty();
    if (hasSelection) {
        if (selectionOutlineVisualIds.empty()) {
            selectionOutlineVisualIds = selectionOutlineInputScratch;
            selectionOutlinePrevIds.clear();
            selectionOutlineSwapBlend = 1.0f;
        } else if (selectionOutlineVisualIds != selectionOutlineInputScratch) {
            selectionOutlinePrevIds = selectionOutlineVisualIds;
            selectionOutlineVisualIds = selectionOutlineInputScratch;
            selectionOutlineSwapBlend = 0.0f;
        }
    }

    const float targetBlend = hasSelection ? 1.0f : 0.0f;
    if (selectionOutlineBlend < targetBlend) {
        selectionOutlineBlend = std::min(targetBlend, selectionOutlineBlend + dt / kFadeInSeconds);
    } else if (selectionOutlineBlend > targetBlend) {
        selectionOutlineBlend = std::max(targetBlend, selectionOutlineBlend - dt / kFadeOutSeconds);
    }

    if (!hasSelection) {
        selectionOutlinePrevIds.clear();
        selectionOutlineSwapBlend = 1.0f;
    } else if (!selectionOutlinePrevIds.empty()) {
        selectionOutlineSwapBlend = std::min(1.0f, selectionOutlineSwapBlend + dt / kSwapSeconds);
        if (selectionOutlineSwapBlend >= 0.999f) {
            selectionOutlineSwapBlend = 1.0f;
            selectionOutlinePrevIds.clear();
        }
    } else {
        selectionOutlineSwapBlend = 1.0f;
    }

    if (!hasSelection && selectionOutlineBlend <= 0.001f) {
        selectionOutlineBlend = 0.0f;
        selectionOutlineVisualIds.clear();
        selectionOutlinePrevIds.clear();
        selectionOutlineSwapBlend = 1.0f;
        return;
    }
    }
    if (!defaultShader || width <= 0 || height <= 0) return;
    if (animateSelection && (selectionOutlineVisualIds.empty() || selectionOutlineBlend <= 0.001f)) return;

    auto resolveMesh = [this](const SceneObject& obj) -> Mesh* {
        if (obj.renderType == RenderType::Cube) return cubeMesh;
        if (obj.renderType == RenderType::Sphere) return sphereMesh;
        if (obj.renderType == RenderType::Capsule) return capsuleMesh;
        if (obj.renderType == RenderType::Plane) return planeMesh;
        if (obj.renderType == RenderType::Mirror) return planeMesh;
        if (obj.renderType == RenderType::Sprite) return planeMesh;
        if (obj.renderType == RenderType::Torus) return torusMesh;
        if (obj.renderType == RenderType::OBJMesh && obj.meshId >= 0) return g_objLoader.getMesh(obj.meshId);
        if (obj.renderType == RenderType::Model && obj.meshId >= 0) return modelMeshFor(obj);
        return nullptr;
    };

    const RenderableList sceneObjects = renderables(allObjects);
    auto buildDrawItems = [&](const std::vector<int>& ids, std::vector<MaskDrawItem>& drawItems) {
        selectionOutlineSelectedScratch.clear();
        selectionOutlineSelectedScratch.reserve(ids.size());
        for (int id : ids) {
            selectionOutlineSelectedScratch.insert(id);
        }

        drawItems.clear();
        drawItems.reserve(selectionOutlineSelectedScratch.size());

        for (const auto& obj : sceneObjects) {
            if (!IsObjectEnabledInHierarchy(obj)) continue;
            if (selectionOutlineSelectedScratch.find(RenderOwnerId(obj)) == selectionOutlineSelectedScratch.end()) continue;
            if (!DrawsOwnMesh(obj)) continue;

            Mesh* meshToDraw = resolveMesh(obj);
            if (!meshToDraw) continue;

            bool wantsGpuSkinning = obj.hasSkeletalAnimation && obj.skeletal.enabled && obj.skeletal.useGpuSkinning;
            int boneLimit = obj.skeletal.maxBones;
            int availableBones = static_cast<int>(obj.skeletal.finalMatrices.size());
            if (obj.hasSkeletalAnimation && obj.skeletal.enabled &&
                obj.skeletal.allowCpuFallback && boneLimit > 0 && availableBones > boneLimit) {
                wantsGpuSkinning = false;
            }

            if (obj.renderType == RenderType::Model && obj.meshId >= 0 &&
                obj.hasSkeletalAnimation && obj.skeletal.enabled && !wantsGpuSkinning) {
                applyModelCpuSkinning(obj);
            }

            drawItems.push_back({
                &obj,
                meshToDraw,
                wantsGpuSkinning,
                (obj.renderType == RenderType::Sprite || obj.renderType == RenderType::Mirror)
            });
        }
    };

    buildDrawItems(animateSelection ? selectionOutlineVisualIds : selectedIds, selectionOutlineCurrentDrawScratch);
    selectionOutlinePreviousDrawScratch.clear();
    if (animateSelection && !selectionOutlinePrevIds.empty() && selectionOutlineSwapBlend < 0.999f) {
        buildDrawItems(selectionOutlinePrevIds, selectionOutlinePreviousDrawScratch);
    }
    if (animateSelection && selectionOutlinePreviousDrawScratch.empty()) {
        selectionOutlinePrevIds.clear();
        selectionOutlineSwapBlend = 1.0f;
    }
    if (selectionOutlineCurrentDrawScratch.empty() && selectionOutlinePreviousDrawScratch.empty()) return;

    ensureRenderTarget(selectionMaskTarget, width, height);
    if (selectionMaskTarget.fbo == 0 || selectionMaskTarget.texture == 0) return;

    Shader* staticMaskShader = getShader(selectionMaskVertPath, selectionMaskFragPath);
    Shader* skinnedMaskShader = getShader(skinnedVertPath, selectionMaskFragPath);
    Shader* outlineShader = getShader(postVertPath, selectionOutlineFragPath);
    if (!staticMaskShader || !skinnedMaskShader || !outlineShader) return;
    const bool staticMaskShaderFallbackToDefault = (staticMaskShader == defaultShader);
    const bool skinnedMaskShaderFallbackToDefault = (skinnedMaskShader == defaultShader);
    const bool outlineShaderFallbackToDefault = (outlineShader == defaultShader);
    if (outlineShaderFallbackToDefault) return;

    // Optional coarse occupancy pre-pass (selection_outline_coarse_frag.glsl) that lets the outline
    // shader skip its neighbourhood search away from the selection. Without it the outline still
    // renders, it just searches every pixel.
    static const std::string kSelectionOutlineCoarseFragPath =
        "Resources/Shaders/selection_outline_coarse_frag.glsl";
    Shader* coarseMaskShader = getShader(postVertPath, kSelectionOutlineCoarseFragPath);
    if (coarseMaskShader == defaultShader || (coarseMaskShader && coarseMaskShader->ID == 0)) {
        coarseMaskShader = nullptr;
    }
    // A reserved slot in the renderer-owned auxiliary target map, so the coarse target is created,
    // resized and released with the renderer without widening Rendering.h.
    constexpr int kSelectionCoarseMaskSlot = -7101;
    constexpr int kCoarseBlockSize = 8;

    GLint prevDrawFbo = 0;
    GLint prevReadFbo = 0;
    GLint prevViewport[4] = { 0, 0, width, height };
    GLint prevActiveTex = GL_TEXTURE0;
    GLint prevBlendSrcRGB = GL_ONE;
    GLint prevBlendDstRGB = GL_ZERO;
    GLint prevBlendSrcAlpha = GL_ONE;
    GLint prevBlendDstAlpha = GL_ZERO;
    GLint prevDepthFunc = GL_LESS;
    GLfloat prevPolyOffsetFactor = 0.0f;
    GLfloat prevPolyOffsetUnits = 0.0f;
#if !MODULARITY_OPENGL_ES
    GLint prevPoly[2] = { GL_FILL, GL_FILL };
#endif
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &prevDrawFbo);
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &prevReadFbo);
    glGetIntegerv(GL_VIEWPORT, prevViewport);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &prevActiveTex);
    glGetIntegerv(GL_BLEND_SRC_RGB, &prevBlendSrcRGB);
    glGetIntegerv(GL_BLEND_DST_RGB, &prevBlendDstRGB);
    glGetIntegerv(GL_BLEND_SRC_ALPHA, &prevBlendSrcAlpha);
    glGetIntegerv(GL_BLEND_DST_ALPHA, &prevBlendDstAlpha);
    glGetIntegerv(GL_DEPTH_FUNC, &prevDepthFunc);
#if !MODULARITY_OPENGL_ES
    glGetIntegerv(GL_POLYGON_MODE, prevPoly);
#endif
    glGetFloatv(GL_POLYGON_OFFSET_FACTOR, &prevPolyOffsetFactor);
    glGetFloatv(GL_POLYGON_OFFSET_UNITS, &prevPolyOffsetUnits);

    GLboolean depthTest = glIsEnabled(GL_DEPTH_TEST);
    GLboolean depthMask = GL_TRUE;
    glGetBooleanv(GL_DEPTH_WRITEMASK, &depthMask);
    GLboolean cullFace = glIsEnabled(GL_CULL_FACE);
    GLint prevCullMode = GL_BACK;
    glGetIntegerv(GL_CULL_FACE_MODE, &prevCullMode);
    GLboolean blendEnabled = glIsEnabled(GL_BLEND);
    GLboolean stencilEnabled = glIsEnabled(GL_STENCIL_TEST);
    GLboolean scissorEnabled = glIsEnabled(GL_SCISSOR_TEST);
    GLint prevScissorBox[4] = { 0, 0, width, height };
    glGetIntegerv(GL_SCISSOR_BOX, prevScissorBox);
    GLboolean polyOffsetFill = glIsEnabled(GL_POLYGON_OFFSET_FILL);
    GLboolean prevColorMask[4] = { GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE };
    glGetBooleanv(GL_COLOR_WRITEMASK, prevColorMask);

    const glm::mat4 view = camera.getViewMatrix();
    const glm::mat4 viewProjection = projection * view;

    // The outline shader searches a neighbourhood of the mask per pixel, so run over the whole
    // viewport it cost tens of millions of texture fetches per frame to draw a few-pixel border.
    // An outline pixel can only appear within the search radius of the selected object, and the
    // untouched: restricting the pass to the box is the same image for a fraction of the fill.
    // These match the uniforms the pass sets below.
    const float kOutlineRadiusPx = radiusPx;
    constexpr float kOutlineSoftnessPx = 1.15f;
    const int outlineMarginPx =
        static_cast<int>(std::ceil(kOutlineRadiusPx + kOutlineSoftnessPx)) + 1;

    struct ScreenBox {
        int x = 0;
        int y = 0;
        int w = 0;
        int h = 0;
        bool valid = false;   // false: projection not trusted, keep the full viewport
        bool empty = false;   // wholly off screen, nothing to draw
    };

    // Conservative screen rect (GL pixels, bottom-left origin) of the objects being outlined: the
    // object's bounding box, clipped against the near plane so geometry that surrounds the camera
    // (a floor plane) still gets a partial rect instead of the whole viewport.
    auto computeScreenBox = [&](const std::vector<MaskDrawItem>& drawItems, int marginPx) -> ScreenBox {
        ScreenBox box;
        const float clipW = std::max(nearPlane, 0.0001f);
        float minX = FLT_MAX, minY = FLT_MAX, maxX = -FLT_MAX, maxY = -FLT_MAX;
        bool anyInFront = false;
        auto accumulate = [&](const glm::vec4& clip) {
            const float sx = (clip.x / clip.w * 0.5f + 0.5f) * static_cast<float>(width);
            const float sy = (clip.y / clip.w * 0.5f + 0.5f) * static_cast<float>(height);
            if (!std::isfinite(sx) || !std::isfinite(sy)) return false;
            minX = std::min(minX, sx);
            minY = std::min(minY, sy);
            maxX = std::max(maxX, sx);
            maxY = std::max(maxY, sy);
            return true;
        };
        for (const auto& drawItem : drawItems) {
            if (!drawItem.obj) return box;
            // Skinned meshes can deform past their bind-pose bounds.
            if (drawItem.obj->hasSkeletalAnimation && drawItem.obj->skeletal.enabled) return box;
            glm::vec3 localCenter(0.0f);
            glm::vec3 localExtents(0.0f);
            if (!TryGetObjectLocalBounds(*drawItem.obj, localCenter, localExtents)) return box;
            const glm::mat4 mvp = viewProjection *
                BuildSceneObjectModelMatrix(*drawItem.obj, &camera.position, &camera.up);

            std::array<glm::vec4, 8> clip;
            for (int corner = 0; corner < 8; ++corner) {
                const glm::vec3 local(
                    localCenter.x + ((corner & 1) ? localExtents.x : -localExtents.x),
                    localCenter.y + ((corner & 2) ? localExtents.y : -localExtents.y),
                    localCenter.z + ((corner & 4) ? localExtents.z : -localExtents.z));
                clip[corner] = mvp * glm::vec4(local, 1.0f);
            }
            for (int corner = 0; corner < 8; ++corner) {
                if (clip[corner].w >= clipW) {
                    anyInFront = true;
                    if (!accumulate(clip[corner])) return box;
                }
                // Each box edge that crosses the near plane contributes its crossing point.
                for (int axisBit : {1, 2, 4}) {
                    if (corner & axisBit) continue;
                    const glm::vec4& a = clip[corner];
                    const glm::vec4& b = clip[corner | axisBit];
                    if ((a.w >= clipW) == (b.w >= clipW)) continue;
                    const float t = (clipW - a.w) / (b.w - a.w);
                    if (!accumulate(glm::mix(a, b, t))) return box;
                }
            }
        }
        box.valid = true;
        if (!anyInFront) {
            box.empty = true; // wholly behind the camera
            return box;
        }

        const float marginF = static_cast<float>(marginPx);
        const float fx0 = std::max(0.0f, std::floor(minX) - marginF);
        const float fy0 = std::max(0.0f, std::floor(minY) - marginF);
        const float fx1 = std::min(static_cast<float>(width), std::ceil(maxX) + marginF);
        const float fy1 = std::min(static_cast<float>(height), std::ceil(maxY) + marginF);
        box.empty = (fx1 <= fx0 || fy1 <= fy0);
        box.x = static_cast<int>(fx0);
        box.y = static_cast<int>(fy0);
        box.w = box.empty ? 0 : static_cast<int>(fx1 - fx0);
        box.h = box.empty ? 0 : static_cast<int>(fy1 - fy0);
        return box;
    };

    auto drawOutlinePass = [&](const std::vector<MaskDrawItem>& drawItems, float passWeight) {
        if (drawItems.empty() || passWeight <= 0.001f) return;

        // Box the outline can cover, and the mask region it reads: outline pixels at the edge of
        // their box still sample up to the search radius further out, so the mask has to be
        // cleared and filled over a box one margin larger again.
        const ScreenBox outlineBox = computeScreenBox(drawItems, outlineMarginPx);
        const ScreenBox maskBox = computeScreenBox(drawItems, outlineMarginPx * 2);
        const bool useScissor = outlineBox.valid && maskBox.valid;
        if (useScissor && (outlineBox.empty || maskBox.empty)) {
            return; // selection is off screen; the pass would be a no-op
        }
        if (useScissor) {
            glEnable(GL_SCISSOR_TEST);
            glScissor(maskBox.x, maskBox.y, maskBox.w, maskBox.h);
        } else {
            glDisable(GL_SCISSOR_TEST);
        }

        glBindFramebuffer(GL_READ_FRAMEBUFFER, depthFramebuffer);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, selectionMaskTarget.fbo);
        glBlitFramebuffer(0, 0, width, height,
                          0, 0, width, height,
                          GL_DEPTH_BUFFER_BIT, GL_NEAREST);

        glBindFramebuffer(GL_FRAMEBUFFER, selectionMaskTarget.fbo);
        glViewport(0, 0, width, height);
        glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glDepthMask(GL_FALSE);
        glEnable(GL_DEPTH_TEST);
        glDepthFunc(GL_LEQUAL);
#if !MODULARITY_OPENGL_ES
        glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
#endif
        glDisable(GL_BLEND);
        glDisable(GL_STENCIL_TEST);
        glEnable(GL_POLYGON_OFFSET_FILL);
        glPolygonOffset(-1.0f, -1.0f);

        for (const auto& drawItem : drawItems) {
            Shader* maskShader = drawItem.wantsGpuSkinning ? skinnedMaskShader : staticMaskShader;
            if (!maskShader) continue;

            if (drawItem.doubleSided) {
                glDisable(GL_CULL_FACE);
            } else {
                glEnable(GL_CULL_FACE);
                glCullFace(GL_BACK);
            }

            glm::mat4 model = BuildSceneObjectModelMatrix(*drawItem.obj, &camera.position, &camera.up);

            maskShader->use();
            maskShader->setMat4("view", view);
            maskShader->setMat4("projection", projection);
            maskShader->setMat4("model", model);

            const bool maskShaderFallbackToDefault =
                drawItem.wantsGpuSkinning ? skinnedMaskShaderFallbackToDefault : staticMaskShaderFallbackToDefault;
            if (maskShaderFallbackToDefault) {
                maskShader->setVec3("viewPos", camera.position);
                maskShader->setBool("unlit", true);
                maskShader->setBool("hasOverlay", false);
                maskShader->setBool("hasNormalMap", false);
                maskShader->setInt("lightCount", 0);
                maskShader->setFloat("mixAmount", 0.0f);
                maskShader->setVec3("materialColor", glm::vec3(1.0f));
                maskShader->setFloat("ambientStrength", 1.0f);
                maskShader->setFloat("specularStrength", 0.0f);
                maskShader->setFloat("shininess", 1.0f);
                maskShader->setInt("texture1", 0);
                maskShader->setInt("overlayTex", 1);
                maskShader->setInt("normalMap", 2);
                glActiveTexture(GL_TEXTURE0);
                glBindTexture(GL_TEXTURE_2D, debugWhiteTexture ? debugWhiteTexture : (texture1 ? texture1->GetID() : 0));
            }

            if (drawItem.wantsGpuSkinning && drawItem.obj->hasSkeletalAnimation && drawItem.obj->skeletal.enabled) {
                int boneCount = std::min<int>(static_cast<int>(drawItem.obj->skeletal.finalMatrices.size()),
                                              std::max(0, drawItem.obj->skeletal.maxBones));
                if (boneCount > 0) {
                    maskShader->setInt("boneCount", boneCount);
                    maskShader->setMat4Array("bones", drawItem.obj->skeletal.finalMatrices.data(), boneCount);
                    maskShader->setBool("useSkinning", true);
                } else {
                    maskShader->setBool("useSkinning", false);
                }
            } else {
                maskShader->setBool("useSkinning", false);
            }

            drawItem.mesh->draw();
        }

        glDisable(GL_DEPTH_TEST);
        glDepthMask(GL_FALSE);
        glDisable(GL_CULL_FACE);

        unsigned int coarseMaskTexture = 0;
        if (coarseMaskShader) {
            const int coarseWidth = (width + kCoarseBlockSize - 1) / kCoarseBlockSize;
            const int coarseHeight = (height + kCoarseBlockSize - 1) / kCoarseBlockSize;
            RenderTarget& coarseTarget = extraPreviewTargets[kSelectionCoarseMaskSlot];
            extraPreviewTargetLastUsed[kSelectionCoarseMaskSlot] = ++previewTargetUseSerial;
            RenderTargetOptions coarseOptions;
            coarseOptions.depth = false;
            ensureRenderTarget(coarseTarget, coarseWidth, coarseHeight, coarseOptions);
            if (coarseTarget.fbo != 0 && coarseTarget.texture != 0) {
                glBindFramebuffer(GL_FRAMEBUFFER, coarseTarget.fbo);
                glViewport(0, 0, coarseWidth, coarseHeight);
                glDisable(GL_BLEND);
                if (useScissor) {
                    // Blocks covering the mask box: every block the outline pass reads lies inside.
                    const int bx0 = maskBox.x / kCoarseBlockSize;
                    const int by0 = maskBox.y / kCoarseBlockSize;
                    const int bx1 = (maskBox.x + maskBox.w + kCoarseBlockSize - 1) / kCoarseBlockSize;
                    const int by1 = (maskBox.y + maskBox.h + kCoarseBlockSize - 1) / kCoarseBlockSize;
                    glEnable(GL_SCISSOR_TEST);
                    glScissor(bx0, by0, std::max(0, bx1 - bx0), std::max(0, by1 - by0));
                }
                glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
                glClear(GL_COLOR_BUFFER_BIT);
                coarseMaskShader->use();
                coarseMaskShader->setInt("maskTex", 0);
                coarseMaskShader->setVec2("maskSize", glm::vec2(static_cast<float>(width),
                                                                static_cast<float>(height)));
                glActiveTexture(GL_TEXTURE0);
                glBindTexture(GL_TEXTURE_2D, selectionMaskTarget.texture);
                drawFullscreenQuad();
                coarseMaskTexture = coarseTarget.texture;
            }
        }

        glBindFramebuffer(GL_FRAMEBUFFER, targetFramebuffer);
        glViewport(0, 0, width, height);
        glEnable(GL_BLEND);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

        outlineShader->use();
        outlineShader->setInt("maskTex", 0);
        outlineShader->setVec2("texelSize", glm::vec2(1.0f / (float)width, 1.0f / (float)height));
        outlineShader->setVec3("outlineColor", colorOverride ? *colorOverride : glm::vec3(0.48f, 0.43f, 1.0f));
        outlineShader->setFloat("outlineRadiusPx", radiusPx);
        outlineShader->setFloat("outlineSoftnessPx", 1.15f);
        outlineShader->setFloat("outlineOpacity", opacity * (animateSelection ? selectionOutlineBlend : 1.f) * passWeight);
        outlineShader->setInt("coarseMaskTex", 1);
        outlineShader->setBool("useCoarseMask", coarseMaskTexture != 0);
        outlineShader->setVec2("maskSize", glm::vec2(static_cast<float>(width),
                                                     static_cast<float>(height)));
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, coarseMaskTexture);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, selectionMaskTarget.texture);
        if (useScissor) {
            glEnable(GL_SCISSOR_TEST);
            glScissor(outlineBox.x, outlineBox.y, outlineBox.w, outlineBox.h);
        }
        drawFullscreenQuad();
        glDisable(GL_SCISSOR_TEST);
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, 0);
        glActiveTexture(GL_TEXTURE0);
    };

    float currentPassWeight = 1.0f;
    float previousPassWeight = 0.0f;
    if (!selectionOutlinePreviousDrawScratch.empty() && selectionOutlineSwapBlend < 0.999f) {
        previousPassWeight = 1.0f - selectionOutlineSwapBlend;
        currentPassWeight = selectionOutlineSwapBlend;
    }

    drawOutlinePass(selectionOutlinePreviousDrawScratch, previousPassWeight);
    drawOutlinePass(selectionOutlineCurrentDrawScratch, currentPassWeight);

    glColorMask(prevColorMask[0], prevColorMask[1], prevColorMask[2], prevColorMask[3]);
    if (depthTest) glEnable(GL_DEPTH_TEST); else glDisable(GL_DEPTH_TEST);
    glDepthMask(depthMask);
    if (cullFace) {
        glEnable(GL_CULL_FACE);
        glCullFace(prevCullMode);
    } else {
        glDisable(GL_CULL_FACE);
    }
    if (blendEnabled) glEnable(GL_BLEND); else glDisable(GL_BLEND);
    glBlendFuncSeparate(prevBlendSrcRGB, prevBlendDstRGB, prevBlendSrcAlpha, prevBlendDstAlpha);
    if (stencilEnabled) glEnable(GL_STENCIL_TEST); else glDisable(GL_STENCIL_TEST);
    if (scissorEnabled) glEnable(GL_SCISSOR_TEST); else glDisable(GL_SCISSOR_TEST);
    glScissor(prevScissorBox[0], prevScissorBox[1], prevScissorBox[2], prevScissorBox[3]);
    if (polyOffsetFill) glEnable(GL_POLYGON_OFFSET_FILL); else glDisable(GL_POLYGON_OFFSET_FILL);
    glPolygonOffset(prevPolyOffsetFactor, prevPolyOffsetUnits);
    glDepthFunc(prevDepthFunc);
#if !MODULARITY_OPENGL_ES
    glPolygonMode(GL_FRONT, prevPoly[0]);
    glPolygonMode(GL_BACK, prevPoly[1]);
#endif

    glActiveTexture(prevActiveTex);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, prevReadFbo);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, prevDrawFbo);
    glBindFramebuffer(GL_FRAMEBUFFER, prevDrawFbo);
    glViewport(prevViewport[0], prevViewport[1], prevViewport[2], prevViewport[3]);
}

void Renderer::endRender() {
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    Runtime2DCountStateBind();
}
