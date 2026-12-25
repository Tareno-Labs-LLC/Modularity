#include "../EditorLocalization.h"
#include "Engine.h"
#include "GIBakeFields.h"
#include "ModelLoader.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <cstdlib>
#include <cfloat>
#include <cmath>
#include <functional>
#include <sstream>
#include <unordered_set>
#include <optional>
#include <future>
#include <chrono>
#include <future>

#ifdef _WIN32
#include <shlobj.h>
#endif

namespace Loc = Modularity::Loc;

namespace {

bool envFloatDiffers(float a, float b) {
    return std::abs(a - b) > 0.0001f;
}

bool envWeatherDiffers(const WeatherSettings& a, const WeatherSettings& b) {
    return a.enabled != b.enabled ||
        a.mode != b.mode ||
        envFloatDiffers(a.intensity, b.intensity) ||
        envFloatDiffers(a.windSpeed, b.windSpeed) ||
        envFloatDiffers(a.rainOpacity, b.rainOpacity) ||
        envFloatDiffers(a.rainSpeed, b.rainSpeed) ||
        envFloatDiffers(a.rainScale, b.rainScale) ||
        a.rain3D != b.rain3D ||
        envFloatDiffers(a.rainDensity, b.rainDensity) ||
        envFloatDiffers(a.lightningInterval, b.lightningInterval) ||
        envFloatDiffers(a.lightningIntensity, b.lightningIntensity) ||
        a.clearSoundPath != b.clearSoundPath ||
        a.overcastSoundPath != b.overcastSoundPath ||
        a.rainSoundPath != b.rainSoundPath ||
        a.heavyRainSoundPath != b.heavyRainSoundPath ||
        a.thunderSoundPath != b.thunderSoundPath ||
        envFloatDiffers(a.ambienceVolume, b.ambienceVolume) ||
        envFloatDiffers(a.heavyRainThreshold, b.heavyRainThreshold);
}

bool envWindDiffers(const WindSettings& a, const WindSettings& b) {
    return a.enabled != b.enabled ||
        envFloatDiffers(a.yawDegrees, b.yawDegrees) ||
        envFloatDiffers(a.pitchDegrees, b.pitchDegrees) ||
        envFloatDiffers(a.main, b.main) ||
        envFloatDiffers(a.turbulence, b.turbulence) ||
        envFloatDiffers(a.pulseMagnitude, b.pulseMagnitude) ||
        envFloatDiffers(a.pulseFrequency, b.pulseFrequency) ||
        envFloatDiffers(a.multiplier, b.multiplier) ||
        a.followWeather != b.followWeather;
}

// True when the scene's sky settings no longer match what the panel last synced
// from or wrote. Every field the panel mirrors has to be listed: a field left out
// keeps its stale ui* copy across a scene load, and the next widget edit then
// writes that stale value back over the loaded scene.
bool envSkySettingsDiffer(const SkyboxSettings& a, const SkyboxSettings& b) {
    return a.mode != b.mode ||
        a.cachedSky != b.cachedSky ||
        a.sunTexturePath != b.sunTexturePath ||
        a.moonTexturePath != b.moonTexturePath ||
        a.scrollingTexturePath != b.scrollingTexturePath ||
        envFloatDiffers(a.scrollingRepeatX, b.scrollingRepeatX) ||
        envFloatDiffers(a.scrollingRepeatY, b.scrollingRepeatY) ||
        envFloatDiffers(a.scrollingLookSensitivity, b.scrollingLookSensitivity) ||
        envFloatDiffers(a.scrollingVerticalInfluence, b.scrollingVerticalInfluence) ||
        a.environmentReflections != b.environmentReflections ||
        envFloatDiffers(a.environmentReflectionIntensity, b.environmentReflectionIntensity) ||
        envFloatDiffers(a.reflectionDistanceFadeStart, b.reflectionDistanceFadeStart) ||
        envFloatDiffers(a.reflectionDistanceFadeEnd, b.reflectionDistanceFadeEnd) ||
        envFloatDiffers(a.environmentLightingIntensity, b.environmentLightingIntensity) ||
        a.skyLightingReflections != b.skyLightingReflections ||
        envFloatDiffers(a.wetness, b.wetness) ||
        envFloatDiffers(a.puddleAmount, b.puddleAmount) ||
        a.fogEnabled != b.fogEnabled ||
        a.fogMode != b.fogMode ||
        envFloatDiffers(a.fogStart, b.fogStart) ||
        envFloatDiffers(a.fogEnd, b.fogEnd) ||
        envFloatDiffers(a.fogDensity, b.fogDensity) ||
        envFloatDiffers(a.fogHeight, b.fogHeight) ||
        envFloatDiffers(a.fogHeightFalloff, b.fogHeightFalloff) ||
        glm::length(a.fogColor - b.fogColor) > 0.0001f ||
        a.sunFollowsDirectionalLight != b.sunFollowsDirectionalLight ||
        a.atmosphereModel != b.atmosphereModel ||
        envFloatDiffers(a.turbidity, b.turbidity) ||
        envFloatDiffers(a.sunSize, b.sunSize) ||
        envFloatDiffers(a.sunIntensity, b.sunIntensity) ||
        a.fogMatchSky != b.fogMatchSky ||
        a.cloudMode != b.cloudMode ||
        envFloatDiffers(a.cloudCoverage, b.cloudCoverage) ||
        envFloatDiffers(a.cloudDensity, b.cloudDensity) ||
        a.cloudSteps != b.cloudSteps ||
        a.cloudLightSteps != b.cloudLightSteps ||
        envFloatDiffers(a.cloudBottom, b.cloudBottom) ||
        envFloatDiffers(a.cloudTop, b.cloudTop) ||
        envFloatDiffers(a.cloudWind, b.cloudWind) ||
        envFloatDiffers(a.cloudDarkness, b.cloudDarkness) ||
        envFloatDiffers(a.cloudHorizonFade, b.cloudHorizonFade) ||
        a.skyResolution != b.skyResolution ||
        envFloatDiffers(a.skyRefreshInterval, b.skyRefreshInterval) ||
        envWeatherDiffers(a.weather, b.weather) ||
        envWindDiffers(a.wind, b.wind) ||
        a.volumetricEnabled != b.volumetricEnabled ||
        envFloatDiffers(a.volumetricIntensity, b.volumetricIntensity) ||
        a.volumetricSteps != b.volumetricSteps ||
        envFloatDiffers(a.volumetricScattering, b.volumetricScattering) ||
        envFloatDiffers(a.volumetricDensity, b.volumetricDensity) ||
        envFloatDiffers(a.volumetricMaxDistance, b.volumetricMaxDistance) ||
        a.volumetricHalfResolution != b.volumetricHalfResolution ||
        envFloatDiffers(a.volumetricMaxIntensity, b.volumetricMaxIntensity) ||
        a.volumetricDenoise != b.volumetricDenoise ||
        a.volumetricDenoiseRadius != b.volumetricDenoiseRadius ||
        a.ssrEnabled != b.ssrEnabled ||
        envFloatDiffers(a.ssrIntensity, b.ssrIntensity) ||
        a.ssrSteps != b.ssrSteps ||
        a.ssrRefineSteps != b.ssrRefineSteps ||
        envFloatDiffers(a.ssrMaxDistance, b.ssrMaxDistance) ||
        envFloatDiffers(a.ssrThickness, b.ssrThickness) ||
        envFloatDiffers(a.ssrMaxRoughness, b.ssrMaxRoughness) ||
        a.ssrHalfResolution != b.ssrHalfResolution ||
        a.giBakedEnabled != b.giBakedEnabled ||
        a.giBakePath != b.giBakePath ||
        envFloatDiffers(a.giBakeProbeSpacing, b.giBakeProbeSpacing) ||
        a.giBakeResolution != b.giBakeResolution ||
        envFloatDiffers(a.giBakeNormalOffset, b.giBakeNormalOffset) ||
        envFloatDiffers(a.giBakedIntensity, b.giBakedIntensity) ||
        envFloatDiffers(a.giBakedAoStrength, b.giBakedAoStrength) ||
        a.giEnabled != b.giEnabled ||
        envFloatDiffers(a.giIntensity, b.giIntensity) ||
        a.giResolution != b.giResolution ||
        envFloatDiffers(a.giMaxExtent, b.giMaxExtent) ||
        a.giConeSteps != b.giConeSteps ||
        a.giBounces != b.giBounces ||
        a.giVolumeMode != b.giVolumeMode ||
        envFloatDiffers(a.giAoStrength, b.giAoStrength) ||
        envFloatDiffers(a.giSpecular, b.giSpecular) ||
        envFloatDiffers(a.giUpdateRate, b.giUpdateRate) ||
        a.giDynamicObjects != b.giDynamicObjects ||
        a.giVoxelShadows != b.giVoxelShadows ||
        a.giViewMode != b.giViewMode ||
        a.giDiffuseCones != b.giDiffuseCones ||
        a.giScreenSpace != b.giScreenSpace ||
        envFloatDiffers(a.giScreenScale, b.giScreenScale) ||
        envFloatDiffers(a.giUpsampleSharpness, b.giUpsampleSharpness) ||
        a.giCullOffscreen != b.giCullOffscreen ||
        envFloatDiffers(a.giCullMargin, b.giCullMargin);
}

} // namespace

#pragma region Environment Window
namespace ViewportRenderHelpers {
// Defined in Panels/ViewportRenderHelpers.cpp.
bool CanSkipHiddenPanelBody(bool beginVisible, double *railState);
}

void Engine::renderEnvironmentWindow() {
    if (!showEnvironmentWindow) return;
    const bool environmentVisible =
        ImGui::Begin(Loc::Window("WINDOW_ENVIRONMENT", "Environment"), &showEnvironmentWindow);
    // The body only mirrors scene sky settings into widget state and draws; it re-syncs from
    // the scene on its next visible frame (lastUiSkySettings), so a hidden tab can skip it.
    {
        static double environmentRailState[2] = { -1.0, -1.0 };
        if (ViewportRenderHelpers::CanSkipHiddenPanelBody(environmentVisible, environmentRailState)) {
            ImGui::End();
            return;
        }
    }

    const bool vulkanPreviewMode = usingVulkan();

    Skybox* skybox = renderer.getSkybox();
    float tod = getSceneTimeOfDay();
    SkyboxSettings skySettings = getSceneSkyboxSettings();

    static char sunTexBuf[512] = {};
    static char moonTexBuf[512] = {};
    static char scrollTexBuf[512] = {};
    static SkyboxSettings lastUiSkySettings;
    static int uiSkyMode = static_cast<int>(SkyboxMode::Procedural);
    static float uiScrollRepeat[2] = { 2.0f, 1.0f };
    static float uiScrollLookSensitivity = 1.0f;
    static float uiScrollVerticalInfluence = 0.18f;
    static bool uiCachedSky = true;
    static bool uiSunFollowsLight = false;
    static int uiAtmosphereModel = 1;
    static float uiTurbidity = 2.5f;
    static float uiSunSize = 0.8f;
    static float uiSunIntensity = 1.0f;
    static bool uiFogMatchSky = true;
    static bool uiEnvironmentReflections = false;
    static float uiEnvironmentReflectionIntensity = 0.5f;
    static float uiReflectionDistanceFade[2] = { 4.0f, 24.0f };
    static float uiEnvironmentLighting = 1.0f;
    static bool uiSkyLightingReflections = true;
    static bool uiWetnessAuto = true;
    static float uiWetness = 0.0f;
    static float uiPuddleAmount = 0.5f;
    static bool uiFogEnabled = false;
    static int uiFogMode = 0;
    static glm::vec3 uiFogColor = glm::vec3(0.65f, 0.72f, 0.78f);
    static float uiFogStart = 20.0f;
    static float uiFogEnd = 120.0f;
    static float uiFogDensity = 0.015f;
    static float uiFogHeight = 0.0f;
    static float uiFogHeightFalloff = 0.0f;
    static float uiVolumetricMaxIntensity = 2.0f;
    static bool uiVolumetricDenoise = true;
    static int uiVolumetricDenoiseRadius = 3;
    static float uiCloudHorizonFade = 0.16f;
    static int uiSkyResolution = 256;
    static float uiSkyRefreshInterval = 0.1f;
    static int uiCloudMode = 0;
    static float uiCloudCoverage = 0.45f;
    static float uiCloudDensity = 1.0f;
    static int uiCloudSteps = 24;
    static int uiCloudLightSteps = 4;
    static float uiCloudBottom = 900.0f;
    static float uiCloudTop = 2400.0f;
    static float uiCloudWind = 1.0f;
    static bool uiWeatherEnabled = false;
    static int uiWeatherMode = 0;
    static float uiWeatherIntensity = 1.0f;
    static float uiWeatherWindSpeed = 1.0f;
    static float uiWeatherRainOpacity = 0.55f;
    static float uiWeatherRainSpeed = 1.6f;
    static float uiWeatherRainScale = 1.0f;
    static bool uiWeatherRain3D = true;
    static float uiWeatherRainDensity = 1.0f;
    static float uiWeatherLightningInterval = 11.0f;
    static float uiWeatherLightningIntensity = 2.5f;
    static float uiWeatherAmbienceVolume = 0.7f;
    static float uiWeatherHeavyThreshold = 0.65f;
    static std::string uiWeatherClearSound;
    static std::string uiWeatherOvercastSound;
    static std::string uiWeatherRainSound;
    static std::string uiWeatherHeavyRainSound;
    static std::string uiWeatherThunderSound;
    static bool uiWindEnabled = true;
    static float uiWindYaw = 0.0f;
    static float uiWindPitch = 0.0f;
    static float uiWindMain = 1.0f;
    static float uiWindTurbulence = 0.5f;
    static float uiWindPulseMagnitude = 0.5f;
    static float uiWindPulseFrequency = 0.25f;
    static float uiWindMultiplier = 1.0f;
    static bool uiWindFollowWeather = true;
    static bool uiVolumetricEnabled = false;
    static float uiVolumetricIntensity = 1.0f;
    static int uiVolumetricSteps = 32;
    static float uiVolumetricScattering = 0.6f;
    static float uiVolumetricDensity = 0.05f;
    static float uiVolumetricMaxDistance = 60.0f;
    static bool uiVolumetricHalfResolution = true;
    static bool uiSsrEnabled = false;
    static float uiSsrIntensity = 1.0f;
    static int uiSsrSteps = 48;
    static int uiSsrRefineSteps = 6;
    static float uiSsrMaxDistance = 40.0f;
    static float uiSsrThickness = 0.5f;
    static float uiSsrMaxRoughness = 0.6f;
    static bool uiSsrHalfResolution = true;
    static bool uiGiEnabled = false;
    static float uiGiIntensity = 1.0f;
    static int uiGiResolution = 128;
    static float uiGiMaxExtent = 60.0f;
    static int uiGiConeSteps = 24;
    static int uiGiBounces = 2;
    static int uiGiVolumeMode = 0;
    static float uiGiAoStrength = 1.0f;
    static bool uiGiBakedEnabled = false;
    static std::string uiGiBakePath;
    static float uiGiBakeProbeSpacing = 0.5f;
    static int uiGiBakeResolution = 256;
    static float uiGiBakeNormalOffset = 0.35f;
    static float uiGiBakedIntensity = 1.0f;
    static float uiGiBakedAoStrength = 1.0f;
    static float uiGiSpecular = 0.0f;
    static float uiGiUpdateRate = 30.0f;
    static bool uiGiDynamicObjects = true;
    static bool uiGiVoxelShadows = true;
    static int uiGiViewMode = 0;
    static int uiGiDiffuseCones = 6;
    static bool uiGiScreenSpace = true;
    static float uiGiScreenScale = 0.5f;
    static float uiGiUpsampleSharpness = 1.0f;
    static bool uiGiCullOffscreen = true;
    static float uiGiCullMargin = 10.0f;
    static bool skyUiInitialized = false;
    if (!skyUiInitialized || envSkySettingsDiffer(lastUiSkySettings, skySettings)) {
        std::snprintf(sunTexBuf, sizeof(sunTexBuf), "%s", skySettings.sunTexturePath.c_str());
        std::snprintf(moonTexBuf, sizeof(moonTexBuf), "%s", skySettings.moonTexturePath.c_str());
        std::snprintf(scrollTexBuf, sizeof(scrollTexBuf), "%s", skySettings.scrollingTexturePath.c_str());
        uiSkyMode = static_cast<int>(skySettings.mode);
        uiScrollRepeat[0] = skySettings.scrollingRepeatX;
        uiScrollRepeat[1] = skySettings.scrollingRepeatY;
        uiScrollLookSensitivity = skySettings.scrollingLookSensitivity;
        uiScrollVerticalInfluence = skySettings.scrollingVerticalInfluence;
        uiCachedSky = skySettings.cachedSky;
        uiSunFollowsLight = skySettings.sunFollowsDirectionalLight;
        uiAtmosphereModel = skySettings.atmosphereModel;
        uiTurbidity = skySettings.turbidity;
        uiSunSize = skySettings.sunSize;
        uiSunIntensity = skySettings.sunIntensity;
        uiFogMatchSky = skySettings.fogMatchSky;
        uiVolumetricMaxIntensity = skySettings.volumetricMaxIntensity;
        uiVolumetricDenoise = skySettings.volumetricDenoise;
        uiVolumetricDenoiseRadius = skySettings.volumetricDenoiseRadius;
        uiCloudHorizonFade = skySettings.cloudHorizonFade;
        uiSkyResolution = skySettings.skyResolution;
        uiSkyRefreshInterval = skySettings.skyRefreshInterval;
        uiCloudMode = skySettings.cloudMode;
        uiCloudCoverage = skySettings.cloudCoverage;
        uiCloudDensity = skySettings.cloudDensity;
        uiCloudSteps = skySettings.cloudSteps;
        uiCloudLightSteps = skySettings.cloudLightSteps;
        uiCloudBottom = skySettings.cloudBottom;
        uiCloudTop = skySettings.cloudTop;
        uiCloudWind = skySettings.cloudWind;
        uiWeatherEnabled = skySettings.weather.enabled;
        uiWeatherMode = static_cast<int>(skySettings.weather.mode);
        uiWeatherIntensity = skySettings.weather.intensity;
        uiWeatherWindSpeed = skySettings.weather.windSpeed;
        uiWeatherRainOpacity = skySettings.weather.rainOpacity;
        uiWeatherRainSpeed = skySettings.weather.rainSpeed;
        uiWeatherRainScale = skySettings.weather.rainScale;
        uiWeatherRain3D = skySettings.weather.rain3D;
        uiWeatherRainDensity = skySettings.weather.rainDensity;
        uiWeatherLightningInterval = skySettings.weather.lightningInterval;
        uiWeatherLightningIntensity = skySettings.weather.lightningIntensity;
        uiWeatherAmbienceVolume = skySettings.weather.ambienceVolume;
        uiWeatherHeavyThreshold = skySettings.weather.heavyRainThreshold;
        uiWeatherClearSound = skySettings.weather.clearSoundPath;
        uiWeatherOvercastSound = skySettings.weather.overcastSoundPath;
        uiWeatherRainSound = skySettings.weather.rainSoundPath;
        uiWeatherHeavyRainSound = skySettings.weather.heavyRainSoundPath;
        uiWeatherThunderSound = skySettings.weather.thunderSoundPath;
        uiWindEnabled = skySettings.wind.enabled;
        uiWindYaw = skySettings.wind.yawDegrees;
        uiWindPitch = skySettings.wind.pitchDegrees;
        uiWindMain = skySettings.wind.main;
        uiWindTurbulence = skySettings.wind.turbulence;
        uiWindPulseMagnitude = skySettings.wind.pulseMagnitude;
        uiWindPulseFrequency = skySettings.wind.pulseFrequency;
        uiWindMultiplier = skySettings.wind.multiplier;
        uiWindFollowWeather = skySettings.wind.followWeather;
        uiVolumetricEnabled = skySettings.volumetricEnabled;
        uiVolumetricIntensity = skySettings.volumetricIntensity;
        uiVolumetricSteps = skySettings.volumetricSteps;
        uiVolumetricScattering = skySettings.volumetricScattering;
        uiVolumetricDensity = skySettings.volumetricDensity;
        uiVolumetricMaxDistance = skySettings.volumetricMaxDistance;
        uiVolumetricHalfResolution = skySettings.volumetricHalfResolution;
        uiSsrEnabled = skySettings.ssrEnabled;
        uiSsrIntensity = skySettings.ssrIntensity;
        uiSsrSteps = skySettings.ssrSteps;
        uiSsrRefineSteps = skySettings.ssrRefineSteps;
        uiSsrMaxDistance = skySettings.ssrMaxDistance;
        uiSsrThickness = skySettings.ssrThickness;
        uiSsrMaxRoughness = skySettings.ssrMaxRoughness;
        uiSsrHalfResolution = skySettings.ssrHalfResolution;
        uiGiEnabled = skySettings.giEnabled;
        uiGiIntensity = skySettings.giIntensity;
        uiGiResolution = skySettings.giResolution;
        uiGiMaxExtent = skySettings.giMaxExtent;
        uiGiConeSteps = skySettings.giConeSteps;
        uiGiBounces = skySettings.giBounces;
        uiGiVolumeMode = skySettings.giVolumeMode;
        uiGiAoStrength = skySettings.giAoStrength;
        uiGiBakedEnabled = skySettings.giBakedEnabled;
        uiGiBakePath = skySettings.giBakePath;
        uiGiBakeProbeSpacing = skySettings.giBakeProbeSpacing;
        uiGiBakeResolution = skySettings.giBakeResolution;
        uiGiBakeNormalOffset = skySettings.giBakeNormalOffset;
        uiGiBakedIntensity = skySettings.giBakedIntensity;
        uiGiBakedAoStrength = skySettings.giBakedAoStrength;
        uiGiSpecular = skySettings.giSpecular;
        uiGiUpdateRate = skySettings.giUpdateRate;
        uiGiDynamicObjects = skySettings.giDynamicObjects;
        uiGiVoxelShadows = skySettings.giVoxelShadows;
        uiGiViewMode = skySettings.giViewMode;
        uiGiDiffuseCones = skySettings.giDiffuseCones;
        uiGiScreenSpace = skySettings.giScreenSpace;
        uiGiScreenScale = skySettings.giScreenScale;
        uiGiUpsampleSharpness = skySettings.giUpsampleSharpness;
        uiGiCullOffscreen = skySettings.giCullOffscreen;
        uiGiCullMargin = skySettings.giCullMargin;
        uiEnvironmentReflections = skySettings.environmentReflections;
        uiEnvironmentReflectionIntensity = skySettings.environmentReflectionIntensity;
        uiReflectionDistanceFade[0] = skySettings.reflectionDistanceFadeStart;
        uiReflectionDistanceFade[1] = skySettings.reflectionDistanceFadeEnd;
        uiEnvironmentLighting = skySettings.environmentLightingIntensity;
        uiSkyLightingReflections = skySettings.skyLightingReflections;
        uiWetnessAuto = skySettings.wetness < 0.0f;
        uiWetness = std::clamp(skySettings.wetness, 0.0f, 1.0f);
        uiPuddleAmount = skySettings.puddleAmount;
        uiFogEnabled = skySettings.fogEnabled;
        uiFogMode = skySettings.fogMode;
        uiFogColor = skySettings.fogColor;
        uiFogStart = skySettings.fogStart;
        uiFogEnd = skySettings.fogEnd;
        uiFogDensity = skySettings.fogDensity;
        uiFogHeight = skySettings.fogHeight;
        uiFogHeightFalloff = skySettings.fogHeightFalloff;
        lastUiSkySettings = skySettings;
        skyUiInitialized = true;
    }

    bool selectionIsTexture = false;
    if (!fileBrowser.selectedFile.empty() && fs::exists(fileBrowser.selectedFile)) {
        selectionIsTexture = fileBrowser.getFileCategory(fs::directory_entry(fileBrowser.selectedFile)) == FileCategory::Texture;
    }

    auto beginSettingsTable = [&] (const char* id) {
        const float width = ImGui::GetContentRegionAvail().x;
        const float labelWidth = std::clamp(width * 0.28f, 78.0f, 118.0f);
        if (!ImGui::BeginTable(id, 2, ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_NoSavedSettings)) {
            return false;
        }
        ImGui::TableSetupColumn("Setting", ImGuiTableColumnFlags_WidthFixed, labelWidth);
        ImGui::TableSetupColumn("Value", ImGuiTableColumnFlags_WidthStretch);
        return true;
    };

    auto drawSettingRow = [&] (const char* label, const std::function<void()>& drawControl) {
        ImGui::TableNextRow();
        ImGui::TableSetColumnIndex(0);
        ImGui::AlignTextToFramePadding();
        ImGui::TextDisabled("%s", label);
        ImGui::TableSetColumnIndex(1);
        ImGui::SetNextItemWidth(-1);
        drawControl();
    };

    auto drawSection = [] (const char* label) {
        ImGui::Separator();
        ImGui::TextDisabled("%s", label);
    };

    auto applySkySettings = [&] () {
        SkyboxSettings updated = skySettings;
        updated.mode = (uiSkyMode == static_cast<int>(SkyboxMode::Scrolling)) ? SkyboxMode::Scrolling : SkyboxMode::Procedural;
        updated.sunTexturePath = sunTexBuf;
        updated.moonTexturePath = moonTexBuf;
        updated.scrollingTexturePath = scrollTexBuf;
        updated.scrollingRepeatX = uiScrollRepeat[0];
        updated.scrollingRepeatY = uiScrollRepeat[1];
        updated.scrollingLookSensitivity = uiScrollLookSensitivity;
        updated.scrollingVerticalInfluence = uiScrollVerticalInfluence;
        updated.cachedSky = uiCachedSky;
        updated.sunFollowsDirectionalLight = uiSunFollowsLight;
        updated.atmosphereModel = std::clamp(uiAtmosphereModel, 0, 1);
        updated.turbidity = std::clamp(uiTurbidity, 1.0f, 10.0f);
        updated.sunSize = std::clamp(uiSunSize, 0.05f, 20.0f);
        updated.sunIntensity = std::clamp(uiSunIntensity, 0.0f, 10.0f);
        updated.fogMatchSky = uiFogMatchSky;
        updated.environmentReflections = uiEnvironmentReflections;
        updated.environmentReflectionIntensity = std::clamp(uiEnvironmentReflectionIntensity, 0.0f, 2.0f);
        updated.reflectionDistanceFadeStart = std::max(0.0f, uiReflectionDistanceFade[0]);
        updated.reflectionDistanceFadeEnd = std::max(updated.reflectionDistanceFadeStart + 0.01f, uiReflectionDistanceFade[1]);
        updated.environmentLightingIntensity = std::clamp(uiEnvironmentLighting, 0.0f, 4.0f);
        updated.skyLightingReflections = uiSkyLightingReflections;
        updated.wetness = uiWetnessAuto ? -1.0f : std::clamp(uiWetness, 0.0f, 1.0f);
        updated.puddleAmount = std::clamp(uiPuddleAmount, 0.0f, 1.0f);
        updated.fogEnabled = uiFogEnabled;
        updated.fogMode = std::clamp(uiFogMode, 0, 2);
        updated.fogColor = uiFogColor;
        updated.fogStart = std::max(0.0f, uiFogStart);
        updated.fogEnd = std::max(updated.fogStart + 0.01f, uiFogEnd);
        updated.fogDensity = std::clamp(uiFogDensity, 0.0f, 1.0f);
        updated.fogHeight = uiFogHeight;
        updated.fogHeightFalloff = std::clamp(uiFogHeightFalloff, 0.0f, 1.0f);
        updated.volumetricMaxIntensity = std::max(0.0f, uiVolumetricMaxIntensity);
        updated.volumetricDenoise = uiVolumetricDenoise;
        updated.volumetricDenoiseRadius = std::clamp(uiVolumetricDenoiseRadius, 0, 8);
        updated.cloudHorizonFade = std::clamp(uiCloudHorizonFade, 0.0f, 1.0f);
        updated.skyResolution = std::clamp(uiSkyResolution, 64, 2048);
        updated.skyRefreshInterval = std::clamp(uiSkyRefreshInterval, 0.0f, 5.0f);
        updated.cloudMode = std::clamp(uiCloudMode, 0, 1);
        updated.cloudCoverage = std::clamp(uiCloudCoverage, 0.0f, 1.0f);
        updated.cloudDensity = std::max(0.0f, uiCloudDensity);
        updated.cloudSteps = std::clamp(uiCloudSteps, 4, 64);
        updated.cloudLightSteps = std::clamp(uiCloudLightSteps, 1, 8);
        updated.cloudBottom = std::max(1.0f, uiCloudBottom);
        updated.cloudTop = std::max(uiCloudBottom + 1.0f, uiCloudTop);
        updated.cloudWind = std::max(0.0f, uiCloudWind);
        updated.weather.enabled = uiWeatherEnabled;
        updated.weather.mode = static_cast<WeatherMode>(std::clamp(uiWeatherMode, 0, 4));
        updated.weather.intensity = std::clamp(uiWeatherIntensity, 0.0f, 1.0f);
        updated.weather.windSpeed = std::max(0.0f, uiWeatherWindSpeed);
        updated.weather.rainOpacity = std::clamp(uiWeatherRainOpacity, 0.0f, 2.0f);
        updated.weather.rainSpeed = std::max(0.0f, uiWeatherRainSpeed);
        updated.weather.rainScale = std::max(0.05f, uiWeatherRainScale);
        updated.weather.rain3D = uiWeatherRain3D;
        updated.weather.rainDensity = std::clamp(uiWeatherRainDensity, 0.0f, 4.0f);
        updated.weather.lightningInterval = std::max(0.5f, uiWeatherLightningInterval);
        updated.weather.lightningIntensity = std::max(0.0f, uiWeatherLightningIntensity);
        updated.weather.ambienceVolume = std::clamp(uiWeatherAmbienceVolume, 0.0f, 1.0f);
        updated.weather.heavyRainThreshold = std::clamp(uiWeatherHeavyThreshold, 0.0f, 1.0f);
        updated.weather.clearSoundPath = uiWeatherClearSound;
        updated.weather.overcastSoundPath = uiWeatherOvercastSound;
        updated.weather.rainSoundPath = uiWeatherRainSound;
        updated.weather.heavyRainSoundPath = uiWeatherHeavyRainSound;
        updated.weather.thunderSoundPath = uiWeatherThunderSound;
        updated.wind.enabled = uiWindEnabled;
        updated.wind.yawDegrees = std::clamp(uiWindYaw, -180.0f, 180.0f);
        updated.wind.pitchDegrees = std::clamp(uiWindPitch, -89.0f, 89.0f);
        updated.wind.main = std::max(0.0f, uiWindMain);
        updated.wind.turbulence = std::max(0.0f, uiWindTurbulence);
        updated.wind.pulseMagnitude = std::max(0.0f, uiWindPulseMagnitude);
        updated.wind.pulseFrequency = std::max(0.0f, uiWindPulseFrequency);
        updated.wind.multiplier = std::max(0.0f, uiWindMultiplier);
        updated.wind.followWeather = uiWindFollowWeather;
        updated.volumetricEnabled = uiVolumetricEnabled;
        updated.volumetricIntensity = std::max(0.0f, uiVolumetricIntensity);
        updated.volumetricSteps = std::clamp(uiVolumetricSteps, 4, 256);
        updated.volumetricScattering = std::clamp(uiVolumetricScattering, -0.95f, 0.95f);
        updated.volumetricDensity = std::max(0.0f, uiVolumetricDensity);
        updated.volumetricMaxDistance = std::max(0.01f, uiVolumetricMaxDistance);
        updated.volumetricHalfResolution = uiVolumetricHalfResolution;
        updated.ssrEnabled = uiSsrEnabled;
        updated.ssrIntensity = std::max(0.0f, uiSsrIntensity);
        updated.ssrSteps = std::clamp(uiSsrSteps, 8, 256);
        updated.ssrRefineSteps = std::clamp(uiSsrRefineSteps, 0, 16);
        updated.ssrMaxDistance = std::max(0.01f, uiSsrMaxDistance);
        updated.ssrThickness = std::max(0.001f, uiSsrThickness);
        updated.ssrMaxRoughness = std::clamp(uiSsrMaxRoughness, 0.0f, 1.0f);
        updated.ssrHalfResolution = uiSsrHalfResolution;
        updated.giEnabled = uiGiEnabled;
        updated.giIntensity = std::max(0.0f, uiGiIntensity);
        updated.giResolution = std::clamp(uiGiResolution, 32, 512);
        updated.giMaxExtent = std::max(1.0f, uiGiMaxExtent);
        updated.giConeSteps = std::clamp(uiGiConeSteps, 4, 64);
        updated.giBounces = std::clamp(uiGiBounces, 1, 4);
        updated.giVolumeMode = std::clamp(uiGiVolumeMode, 0, 1);
        updated.giAoStrength = std::clamp(uiGiAoStrength, 0.0f, 4.0f);
        updated.giBakedEnabled = uiGiBakedEnabled;
        updated.giBakePath = uiGiBakePath;
        updated.giBakeProbeSpacing = std::clamp(uiGiBakeProbeSpacing, 0.1f, 4.0f);
        updated.giBakeResolution = NormalizeGIBakeResolution(uiGiBakeResolution);
        updated.giBakeNormalOffset = std::clamp(uiGiBakeNormalOffset, 0.0f, 1.0f);
        updated.giBakedIntensity = std::max(0.0f, uiGiBakedIntensity);
        updated.giBakedAoStrength = std::clamp(uiGiBakedAoStrength, 0.0f, 4.0f);
        updated.giSpecular = std::clamp(uiGiSpecular, 0.0f, 4.0f);
        updated.giUpdateRate = std::clamp(uiGiUpdateRate, 0.0f, 240.0f);
        updated.giDynamicObjects = uiGiDynamicObjects;
        updated.giVoxelShadows = uiGiVoxelShadows;
        updated.giViewMode = std::clamp(uiGiViewMode, 0, 5);
        updated.giDiffuseCones = uiGiDiffuseCones <= 4 ? 4 : 6;
        updated.giScreenSpace = uiGiScreenSpace;
        updated.giScreenScale = std::clamp(uiGiScreenScale, 0.25f, 1.0f);
        updated.giUpsampleSharpness = std::clamp(uiGiUpsampleSharpness, 0.05f, 8.0f);
        updated.giCullOffscreen = uiGiCullOffscreen;
        updated.giCullMargin = std::clamp(uiGiCullMargin, 0.0f, 500.0f);
        applySceneSkyboxSettings(updated);
        projectManager.currentProject.hasUnsavedChanges = true;
        lastUiSkySettings = updated;
    };

    auto drawWeatherSoundRow = [&] (const char* label, const char* id, std::string& path) {
        drawSettingRow(label, [&] {
            char buffer[512] = {};
            std::snprintf(buffer, sizeof(buffer), "%s", path.c_str());
            if (ImGui::InputTextWithHint(id, "Drop an audio clip here", buffer, sizeof(buffer))) {
                path = buffer;
                applySkySettings();
            }
            if (ImGui::BeginDragDropTarget()) {
                if (const ImGuiPayload* payload = ImGui::AcceptDragDropPayload("FILE_PATH")) {
                    path = static_cast<const char*>(payload->Data);
                    applySkySettings();
                }
                ImGui::EndDragDropTarget();
            }
            if (!path.empty()) {
                ImGui::SameLine();
                if (ImGui::SmallButton((std::string("x") + id).c_str())) {
                    path.clear();
                    applySkySettings();
                }
            }
        });
    };

    const char* skyModeLabels[] = { "Procedural Day/Night", "Scrolling 2.5D Background" };
    const char* fogModeLabels[] = { "Linear", "Exponential", "Exponential Squared" };

    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(5.0f, 3.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(6.0f, 4.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(4.0f, 2.0f));
    if (ImGui::BeginTabBar("##EnvironmentTabs", ImGuiTabBarFlags_FittingPolicyScroll)) {
        if (ImGui::BeginTabItem("Skydome")) {
            if (beginSettingsTable("##EnvironmentSkyTable")) {
                drawSettingRow("Day / Night", [&] {
                    if (ImGui::SliderFloat("##EnvDayNight", &tod, 0.0f, 1.0f, "%.2f")) {
                        applySceneTimeOfDay(tod);
                        projectManager.currentProject.hasUnsavedChanges = true;
                    }
                });
                drawSettingRow("Mode", [&] {
                    ImGui::Combo("##SkyMode", &uiSkyMode, skyModeLabels, IM_ARRAYSIZE(skyModeLabels));
                });
                drawSettingRow("Cached Sky", [&] {
                    if (ImGui::Checkbox("##CachedSky", &uiCachedSky)) {
                        applySkySettings();
                    }
                    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                        ImGui::SetTooltip("Bake the procedural sky into a cubemap refreshed a few times per second\n"
                                          "instead of evaluating it per pixel every frame. Large speedup; star twinkle\n"
                                          "and cloud motion update in small steps.");
                    }
                });
                drawSettingRow("Sun Follows Light", [&] {
                    if (ImGui::Checkbox("##SunFollowsLight", &uiSunFollowsLight)) {
                        applySkySettings();
                    }
                    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                        ImGui::SetTooltip("Place the sun and moon where the scene's directional light points from,\n"
                                          "instead of on the Day / Night arc. The first enabled Directional light in\n"
                                          "the hierarchy wins - the same one the renderer treats as the sun - so the\n"
                                          "sky and the shading always agree. Day / Night still drives sky colour.");
                    }
                });
                drawSettingRow("Atmosphere", [&] {
                    const char* atmosphereLabels[] = { "Legacy Gradient", "Physical (Rayleigh + Mie)" };
                    if (ImGui::Combo("##AtmosphereModel", &uiAtmosphereModel, atmosphereLabels, IM_ARRAYSIZE(atmosphereLabels))) {
                        applySkySettings();
                    }
                    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                        ImGui::SetTooltip("Physical integrates sunlight scattering through the air: deep blue zenith,\n"
                                          "hazy horizon, golden low sun, a real sun disk and glow. Its Day / Night arc\n"
                                          "runs 0.25 sunrise, 0.5 noon, 0.75 sunset. Legacy is the original look.");
                    }
                });
                ImGui::BeginDisabled(uiAtmosphereModel != 1);
                drawSettingRow("Turbidity", [&] {
                    if (ImGui::SliderFloat("##SkyTurbidity", &uiTurbidity, 1.0f, 10.0f, "%.2f")) {
                        applySkySettings();
                    }
                    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                        ImGui::SetTooltip("Haze in the air. 2.5 is a clear day; higher whitens the horizon\n"
                                          "and widens the glow around the sun.");
                    }
                });
                drawSettingRow("Sun Size", [&] {
                    if (ImGui::SliderFloat("##SkySunSize", &uiSunSize, 0.1f, 5.0f, "%.2f deg")) {
                        applySkySettings();
                    }
                });
                drawSettingRow("Sun Intensity", [&] {
                    if (ImGui::SliderFloat("##SkySunIntensity", &uiSunIntensity, 0.0f, 4.0f, "%.2f")) {
                        applySkySettings();
                    }
                });
                ImGui::EndDisabled();
                drawSettingRow("Repeat", [&] {
                    ImGui::DragFloat2("##ScrollRepeat", uiScrollRepeat, 0.05f, 0.01f, 32.0f, "%.2f");
                });
                drawSettingRow("Look", [&] {
                    ImGui::SliderFloat("##LookSensitivity", &uiScrollLookSensitivity, 0.0f, 4.0f, "%.2f");
                });
                drawSettingRow("Vertical", [&] {
                    ImGui::SliderFloat("##VerticalLookSensitivity", &uiScrollVerticalInfluence, 0.0f, 1.0f, "%.2f");
                });
                ImGui::EndTable();
            }

            drawSection("Textures");
            if (beginSettingsTable("##EnvironmentTextureTable")) {
                drawSettingRow("Sun", [&] {
                    ImGui::InputText("##SunTexture", sunTexBuf, sizeof(sunTexBuf));
                });
                drawSettingRow("Moon", [&] {
                    ImGui::InputText("##MoonTexture", moonTexBuf, sizeof(moonTexBuf));
                });
                drawSettingRow("Background", [&] {
                    ImGui::InputText("##ScrollingBackground", scrollTexBuf, sizeof(scrollTexBuf));
                });
                drawSettingRow("Use Selection", [&] {
                    ImGui::BeginDisabled(!selectionIsTexture);
                    if (ImGui::Button("Sun")) {
                        std::snprintf(sunTexBuf, sizeof(sunTexBuf), "%s", fileBrowser.selectedFile.string().c_str());
                    }
                    ImGui::SameLine();
                    if (ImGui::Button("Moon")) {
                        std::snprintf(moonTexBuf, sizeof(moonTexBuf), "%s", fileBrowser.selectedFile.string().c_str());
                    }
                    ImGui::SameLine();
                    if (ImGui::Button("Background")) {
                        std::snprintf(scrollTexBuf, sizeof(scrollTexBuf), "%s", fileBrowser.selectedFile.string().c_str());
                    }
                    ImGui::EndDisabled();
                });
                drawSettingRow("Actions", [&] {
                    if (ImGui::Button("Built-in Sun/Moon")) {
                        std::snprintf(sunTexBuf, sizeof(sunTexBuf), "%s", "Resources/Engine-Root/Skybox/Sun Skybox.png");
                        std::snprintf(moonTexBuf, sizeof(moonTexBuf), "%s", "Resources/Engine-Root/Skybox/Moon Skybox.png");
                    }
                    ImGui::SameLine();
                    if (ImGui::Button("Apply")) {
                        applySkySettings();
                        // Settings changes only reload a texture whose path changed; Apply
                        // also picks up a file that was edited in place.
                        if (skybox) skybox->reloadTextures();
                    }
                });
                ImGui::EndTable();
            }

            if (skybox && !vulkanPreviewMode) {
                static char skyVertBuf[256] = {};
                static char skyFragBuf[256] = {};
                if (skyVertBuf[0] == '\0') std::snprintf(skyVertBuf, sizeof(skyVertBuf), "%s", skybox->getVertPath().c_str());
                if (skyFragBuf[0] == '\0') std::snprintf(skyFragBuf, sizeof(skyFragBuf), "%s", skybox->getFragPath().c_str());

                bool selectionIsShader = false;
                if (!fileBrowser.selectedFile.empty() && fs::exists(fileBrowser.selectedFile)) {
                    selectionIsShader = fileBrowser.getFileCategory(fs::directory_entry(fileBrowser.selectedFile)) == FileCategory::Shader;
                }

                drawSection("Skydome Shader");
                if (beginSettingsTable("##EnvironmentShaderTable")) {
                    drawSettingRow("Vertex", [&] {
                        ImGui::InputText("##SkyVert", skyVertBuf, sizeof(skyVertBuf));
                    });
                    drawSettingRow("Fragment", [&] {
                        ImGui::InputText("##SkyFrag", skyFragBuf, sizeof(skyFragBuf));
                    });
                    drawSettingRow("Use Selection", [&] {
                        ImGui::BeginDisabled(!selectionIsShader);
                        if (ImGui::Button("Vertex")) {
                            std::snprintf(skyVertBuf, sizeof(skyVertBuf), "%s", fileBrowser.selectedFile.string().c_str());
                        }
                        ImGui::SameLine();
                        if (ImGui::Button("Fragment")) {
                            std::snprintf(skyFragBuf, sizeof(skyFragBuf), "%s", fileBrowser.selectedFile.string().c_str());
                        }
                        ImGui::EndDisabled();
                    });
                    drawSettingRow("Actions", [&] {
                        if (ImGui::Button("Reload")) {
                            skybox->setShaderPaths(skyVertBuf, skyFragBuf);
                        }
                    });
                    ImGui::EndTable();
                }
            } else if (vulkanPreviewMode) {
                drawSection("Skydome Shader");
                ImGui::TextWrapped("Built-in Vulkan sky rendering is active. Custom OpenGL Skydome shader paths are edited only in OpenGL mode.");
            } else {
                ImGui::TextDisabled("Skydome not available in this backend");
            }
            ImGui::EndTabItem();
        }

        if (ImGui::BeginTabItem("Environment")) {
            ImGui::TextDisabled("Environment Lighting");
            if (beginSettingsTable("##EnvironmentLightingTable")) {
                drawSettingRow("Sky Light", [&] {
                    ImGui::SliderFloat("##EnvironmentLighting", &uiEnvironmentLighting, 0.0f, 4.0f, "%.2f");
                    if (ImGui::IsItemHovered()) {
                        ImGui::SetTooltip("Image-based lighting from the sky: diffuse sky light on\n"
                                          "every lit surface and roughness-filtered reflections on\n"
                                          "PBR materials. 0 restores the flat ambient colour.");
                    }
                });
                drawSettingRow("Sky Reflections", [&] {
                    ImGui::Checkbox("##SkyLightingReflections", &uiSkyLightingReflections);
                    if (ImGui::IsItemHovered()) {
                        ImGui::SetTooltip("Reflect the sky on PBR materials and water.\n"
                                          "Diffuse sky lighting remains enabled.");
                    }
                });
                drawSettingRow("Auto Wetness", [&] {
                    ImGui::Checkbox("##WetnessAuto", &uiWetnessAuto);
                    if (ImGui::IsItemHovered()) {
                        ImGui::SetTooltip("Follow the weather: rain wets surfaces over ~20 s,\n"
                                          "they dry over ~60 s once it stops.");
                    }
                });
                ImGui::BeginDisabled(uiWetnessAuto);
                drawSettingRow("Wetness", [&] {
                    ImGui::SliderFloat("##Wetness", &uiWetness, 0.0f, 1.0f, "%.2f");
                });
                ImGui::EndDisabled();
                drawSettingRow("Puddles", [&] {
                    ImGui::SliderFloat("##PuddleAmount", &uiPuddleAmount, 0.0f, 1.0f, "%.2f");
                });
                ImGui::EndTable();
            }

            drawSection("Reflections");
            if (beginSettingsTable("##EnvironmentReflectionTable")) {
                drawSettingRow("Enabled", [&] {
                    ImGui::Checkbox("##EnvironmentReflections", &uiEnvironmentReflections);
                });
                ImGui::BeginDisabled(!uiEnvironmentReflections);
                drawSettingRow("Intensity", [&] {
                    ImGui::SliderFloat("##ReflectionIntensity", &uiEnvironmentReflectionIntensity, 0.0f, 2.0f, "%.2f");
                });
                drawSettingRow("Distance", [&] {
                    if (ImGui::DragFloat2("##ReflectionDistanceFade", uiReflectionDistanceFade, 0.25f, 0.0f, 10000.0f, "%.1f")) {
                        uiReflectionDistanceFade[0] = std::max(0.0f, uiReflectionDistanceFade[0]);
                        uiReflectionDistanceFade[1] = std::max(uiReflectionDistanceFade[0] + 0.01f, uiReflectionDistanceFade[1]);
                    }
                });
                ImGui::EndDisabled();
                ImGui::EndTable();
            }

            drawSection("Fog");
            if (beginSettingsTable("##EnvironmentFogTable")) {
                drawSettingRow("Enabled", [&] {
                    ImGui::Checkbox("##EnableFog", &uiFogEnabled);
                });
                ImGui::BeginDisabled(!uiFogEnabled);
                drawSettingRow("Mode", [&] {
                    ImGui::Combo("##FogMode", &uiFogMode, fogModeLabels, IM_ARRAYSIZE(fogModeLabels));
                });
                drawSettingRow("Match Sky", [&] {
                    if (ImGui::Checkbox("##FogMatchSky", &uiFogMatchSky)) {
                        applySkySettings();
                    }
                    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                        ImGui::SetTooltip("Use the procedural sky's horizon colour for the fog, updated with the\n"
                                          "sun and weather, so distant geometry fades into the sky. Color below is\n"
                                          "used when this is off or a scrolling background is showing.");
                    }
                });
                drawSettingRow("Color", [&] {
                    ImGui::ColorEdit3("##FogColor", &uiFogColor.x, ImGuiColorEditFlags_DisplayRGB);
                });
                drawSettingRow("Start", [&] {
                    if (ImGui::DragFloat("##FogStart", &uiFogStart, 0.25f, 0.0f, 10000.0f, "%.1f")) {
                        uiFogStart = std::max(0.0f, uiFogStart);
                        uiFogEnd = std::max(uiFogStart + 0.01f, uiFogEnd);
                    }
                });
                drawSettingRow("End", [&] {
                    if (ImGui::DragFloat("##FogEnd", &uiFogEnd, 0.25f, 0.01f, 10000.0f, "%.1f")) {
                        uiFogEnd = std::max(uiFogStart + 0.01f, uiFogEnd);
                    }
                });
                drawSettingRow("Density", [&] {
                    ImGui::SliderFloat("##FogDensity", &uiFogDensity, 0.0f, 0.2f, "%.3f");
                });
                drawSettingRow("Height", [&] {
                    ImGui::DragFloat("##FogHeight", &uiFogHeight, 0.05f, -10000.0f, 10000.0f, "%.2f");
                });
                drawSettingRow("Falloff", [&] {
                    ImGui::SliderFloat("##FogHeightFalloff", &uiFogHeightFalloff, 0.0f, 1.0f, "%.2f");
                });
                ImGui::EndDisabled();
                ImGui::EndTable();
            }

            drawSection("Realtime Global Illumination");
            {
                const std::string giReason = renderer.giUnsupportedReason();
                const bool giAvailable = giReason.empty();
                if (!giAvailable) {
                    ImGui::TextWrapped("Not available: %s.", giReason.c_str());
                }
                ImGui::BeginDisabled(!giAvailable);
                if (beginSettingsTable("##EnvironmentGiTable")) {
                    drawSettingRow("Enabled", [&] {
                        if (ImGui::Checkbox("##EnableGi", &uiGiEnabled)) {
                            applySkySettings();
                        }
                        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                            ImGui::SetTooltip("Voxel cone traced bounce light. The scene is rasterized into a\n"
                                              "voxel volume, lit there, and every lit surface gathers indirect\n"
                                              "light from it (after VCTRenderer). Static geometry is voxelized\n"
                                              "once; moving objects and lights refresh it at Update Rate.\n"
                                              "\n"
                                              "Works alongside baked lightmaps rather than replacing them:\n"
                                              "bakes are ordinary textures and are not counted as a separate\n"
                                              "lighting term, so turn Intensity down on a lightmapped scene\n"
                                              "and this fills in the bounce the bake could not see.");
                        }
                    });
                    ImGui::BeginDisabled(!uiGiEnabled);
                    drawSettingRow("Quality", [&] {
                        // Presets only write the rows below; editing any of them afterwards
                        // shows "Custom". Low is sized for R9 380 / RX 470 class cards.
                        struct GiPreset { int resolution; int coneSteps; int bounces; float updateRate; int cones; };
                        static const GiPreset presets[4] = {
                            {64, 12, 1, 20.0f, 4},
                            {128, 16, 2, 30.0f, 6},
                            {192, 24, 2, 30.0f, 6},
                            {256, 32, 3, 30.0f, 6},
                        };
                        int current = 4;
                        for (int i = 0; i < 4; ++i) {
                            if (presets[i].resolution == uiGiResolution && presets[i].coneSteps == uiGiConeSteps &&
                                presets[i].bounces == uiGiBounces && presets[i].cones == uiGiDiffuseCones &&
                                std::abs(presets[i].updateRate - uiGiUpdateRate) < 0.01f) {
                                current = i;
                            }
                        }
                        const char* labels[] = { "Low", "Medium", "High", "Ultra", "Custom" };
                        if (ImGui::Combo("##GiQuality", &current, labels, 5) && current < 4) {
                            uiGiResolution = presets[current].resolution;
                            uiGiConeSteps = presets[current].coneSteps;
                            uiGiBounces = presets[current].bounces;
                            uiGiUpdateRate = presets[current].updateRate;
                            uiGiDiffuseCones = presets[current].cones;
                            applySkySettings();
                        }
                        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                            ImGui::SetTooltip("Low: 64 voxels, 4 cones x 12 steps, 1 bounce - older GPUs.\n"
                                              "Medium: 128 voxels, 6 cones x 16 steps, 2 bounces.\n"
                                              "High: 192 voxels, 6 cones x 24 steps, 2 bounces.\n"
                                              "Ultra: 256 voxels, 6 cones x 32 steps, 3 bounces.\n"
                                              "All refresh moving things at 20-30 Hz.");
                        }
                    });
                    drawSettingRow("View", [&] {
                        const char* labels[] = { "Direct + Indirect + AO", "Direct + Indirect", "Direct Only",
                                                 "Indirect Only", "Ambient Occlusion", "Upsample Fallback" };
                        if (ImGui::Combo("##GiViewMode", &uiGiViewMode, labels, 6)) {
                            applySkySettings();
                        }
                        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                            ImGui::SetTooltip("What the GI contributes, after VCTRenderer's modes. The\n"
                                              "inspection views help find light leaks and AO problems;\n"
                                              "leave it on the first for a real scene. Upsample Fallback\n"
                                              "shows red where a pixel traced at full resolution because\n"
                                              "the screen-space result did not match it (lots of red =\n"
                                              "lower Upsample Sharpness).");
                        }
                    });
                    drawSettingRow("Intensity", [&] {
                        if (ImGui::SliderFloat("##GiIntensity", &uiGiIntensity, 0.0f, 4.0f, "%.2f")) {
                            applySkySettings();
                        }
                    });
                    drawSettingRow("Resolution", [&] {
                        static const int giResValues[] = { 32, 64, 96, 128, 160, 192, 256, 320, 384, 512 };
                        constexpr int kGiResCount = static_cast<int>(sizeof(giResValues) / sizeof(giResValues[0]));
                        static char giResLabelStore[kGiResCount][48];
                        static const char* giResLabels[kGiResCount];
                        static int giResLabelBounces = -1;
                        const bool withDirect = uiGiBounces > 1;
                        if (giResLabelBounces != (withDirect ? 1 : 0)) {
                            giResLabelBounces = withDirect ? 1 : 0;
                            for (int i = 0; i < kGiResCount; ++i) {
                                const double mb = static_cast<double>(
                                    Renderer::estimateVoxelGIBytes(giResValues[i], withDirect)) / (1024.0 * 1024.0);
                                if (mb >= 1024.0) {
                                    std::snprintf(giResLabelStore[i], sizeof(giResLabelStore[i]), "%d  (~%.1f GB)",
                                                  giResValues[i], mb / 1024.0);
                                } else {
                                    std::snprintf(giResLabelStore[i], sizeof(giResLabelStore[i]), "%d  (~%.0f MB)",
                                                  giResValues[i], mb);
                                }
                                giResLabels[i] = giResLabelStore[i];
                            }
                        }
                        int index = 3;
                        int bestDiff = 1 << 30;
                        for (int i = 0; i < kGiResCount; ++i) {
                            const int diff = std::abs(giResValues[i] - uiGiResolution);
                            if (diff < bestDiff) { bestDiff = diff; index = i; }
                        }
                        if (ImGui::Combo("##GiResolution", &index, giResLabels, kGiResCount)) {
                            uiGiResolution = giResValues[std::clamp(index, 0, kGiResCount - 1)];
                            applySkySettings();
                        }
                        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                            ImGui::SetTooltip("Voxels per axis; the voxel size is Max Extent divided by this.\n"
                                              "Smaller voxels mean less light leaking through thin walls and\n"
                                              "tighter contact shadows. Video memory grows with the cube -\n"
                                              "the figure beside each option. Lighting cost grows only with\n"
                                              "the occupied voxels, so the volume itself is cheap to raise;\n"
                                              "per-pixel cost is set by Cone Steps and Diffuse Cones.");
                        }
                    });
                    drawSettingRow("Max Extent", [&] {
                        if (ImGui::DragFloat("##GiMaxExtent", &uiGiMaxExtent, 0.5f, 1.0f, 2000.0f, "%.1f")) {
                            uiGiMaxExtent = std::max(1.0f, uiGiMaxExtent);
                            applySkySettings();
                        }
                        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                            ImGui::SetTooltip("Largest volume size in metres. Voxel size is this divided by\n"
                                              "Resolution, so a smaller extent gives sharper GI. Past it,\n"
                                              "the volume follows the camera.");
                        }
                    });
                    drawSettingRow("Bounces", [&] {
                        if (ImGui::SliderInt("##GiBounces", &uiGiBounces, 1, 4)) {
                            applySkySettings();
                        }
                        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                            ImGui::SetTooltip("How many times light is allowed to bounce. Each extra\n"
                                              "bounce is one compute pass inside the volume, so a wall\n"
                                              "lit on bounce 1 becomes a light source on bounce 2 -\n"
                                              "this is what fills a room lit only through a window.\n"
                                              "Paid when the volume is re-lit, not per pixel.");
                        }
                    });
                    drawSettingRow("Cone Steps", [&] {
                        if (ImGui::SliderInt("##GiConeSteps", &uiGiConeSteps, 4, 64)) {
                            applySkySettings();
                        }
                        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                            ImGui::SetTooltip("How far each of the six cones marches. This is the per-pixel\n"
                                              "cost of GI; the volume bake is separate and far rarer.");
                        }
                    });
                    drawSettingRow("Diffuse Cones", [&] {
                        int coneIndex = uiGiDiffuseCones <= 4 ? 0 : 1;
                        const char* labels[] = { "4 (faster)", "6 (smoother)" };
                        if (ImGui::Combo("##GiDiffuseCones", &coneIndex, labels, 2)) {
                            uiGiDiffuseCones = coneIndex == 0 ? 4 : 6;
                            applySkySettings();
                        }
                        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                            ImGui::SetTooltip("Cones traced per pixel for bounce light. This and Cone Steps\n"
                                              "are the per-pixel cost of GI at your screen resolution.");
                        }
                    });
                    drawSettingRow("Screen-Space Gather", [&] {
                        const bool screenOk = renderer.voxelGIScreenSupportedPublic();
                        ImGui::BeginDisabled(!screenOk);
                        if (ImGui::Checkbox("##GiScreenSpace", &uiGiScreenSpace)) {
                            applySkySettings();
                        }
                        ImGui::EndDisabled();
                        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort | ImGuiHoveredFlags_AllowWhenDisabled)) {
                            ImGui::SetTooltip("Trace the GI cones once per pixel of a depth/normal pre-pass\n"
                                              "at Resolution Scale, then upsample with depth/normal-aware\n"
                                              "filtering. Only visible surfaces are traced and overdraw no\n"
                                              "longer multiplies the cost. Pixels the upsample cannot match\n"
                                              "(silhouettes, cut-outs) trace at full resolution.%s",
                                              screenOk ? "" : "\n\nNeeds 26 texture units; this GPU has fewer.");
                        }
                    });
                    ImGui::BeginDisabled(!uiGiScreenSpace);
                    drawSettingRow("Resolution Scale", [&] {
                        float percent = uiGiScreenScale * 100.0f;
                        if (ImGui::SliderFloat("##GiScreenScale", &percent, 25.0f, 100.0f, "%.0f%%")) {
                            uiGiScreenScale = std::clamp(percent / 100.0f, 0.25f, 1.0f);
                            applySkySettings();
                        }
                        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                            ImGui::SetTooltip("Resolution of the GI trace relative to the view. 50%% traces a\n"
                                              "quarter of the pixels; 25%% a sixteenth. Bounce light is soft,\n"
                                              "so 50%% is usually indistinguishable from 100%%.");
                        }
                    });
                    drawSettingRow("Upsample Sharpness", [&] {
                        if (ImGui::SliderFloat("##GiUpsampleSharpness", &uiGiUpsampleSharpness, 0.1f, 4.0f, "%.2f")) {
                            applySkySettings();
                        }
                        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                            ImGui::SetTooltip("How strictly the upsample keeps to the same surface. Higher\n"
                                              "stops GI bleeding across depth edges but sends more edge\n"
                                              "pixels to the full-resolution fallback.");
                        }
                    });
                    ImGui::EndDisabled();
                    drawSettingRow("Cull Off-screen Updates", [&] {
                        if (ImGui::Checkbox("##GiCullOffscreen", &uiGiCullOffscreen)) {
                            applySkySettings();
                        }
                        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                            ImGui::SetTooltip("Moving objects and changing lights outside the view (plus\n"
                                              "Cull Margin) do not trigger volume updates. They stay in the\n"
                                              "volume - light from behind the camera still bounces into\n"
                                              "view - and the next update brings them up to date.");
                        }
                    });
                    ImGui::BeginDisabled(!uiGiCullOffscreen);
                    drawSettingRow("Cull Margin", [&] {
                        if (ImGui::DragFloat("##GiCullMargin", &uiGiCullMargin, 0.25f, 0.0f, 500.0f, "%.1f m")) {
                            uiGiCullMargin = std::clamp(uiGiCullMargin, 0.0f, 500.0f);
                            applySkySettings();
                        }
                        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                            ImGui::SetTooltip("How far outside the view changes still count. Raise it if\n"
                                              "bounce light from just off-screen updates too late.");
                        }
                    });
                    ImGui::EndDisabled();
                    drawSettingRow("Volume", [&] {
                        const char* labels[] = { "Fit Scene", "Follow Camera" };
                        if (ImGui::Combo("##GiVolumeMode", &uiGiVolumeMode, labels, 2)) {
                            applySkySettings();
                        }
                        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                            ImGui::SetTooltip("Fit Scene: sized to the static scene, up to Max Extent; a\n"
                                              "larger scene is covered around the camera instead.\n"
                                              "Follow Camera: always a Max Extent volume around the camera,\n"
                                              "for big levels. It moves in eighths of its size, and each\n"
                                              "move re-voxelizes the static scene once.");
                        }
                    });
                    drawSettingRow("Ambient Occlusion", [&] {
                        if (ImGui::SliderFloat("##GiAoStrength", &uiGiAoStrength, 0.0f, 4.0f, "%.2f")) {
                            applySkySettings();
                        }
                        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                            ImGui::SetTooltip("Cone-traced occlusion applied to ambient and sky light.\n"
                                              "Free: it comes out of the same cones as the bounce.");
                        }
                    });
                    drawSettingRow("Reflections", [&] {
                        if (ImGui::SliderFloat("##GiSpecular", &uiGiSpecular, 0.0f, 2.0f, "%.2f")) {
                            applySkySettings();
                        }
                        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                            ImGui::SetTooltip("Traces one more cone along the reflection for glossy\n"
                                              "reflections of nearby lit geometry. 0 skips it entirely;\n"
                                              "above 0 it costs about a third more per pixel.");
                        }
                    });
                    drawSettingRow("Update Rate", [&] {
                        if (ImGui::SliderFloat("##GiUpdateRate", &uiGiUpdateRate, 0.0f, 120.0f,
                                               uiGiUpdateRate <= 0.0f ? "Every frame" : "%.0f Hz")) {
                            applySkySettings();
                        }
                        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                            ImGui::SetTooltip("How often moving objects and changed lights refresh the\n"
                                              "volume. Changes to static geometry always apply at once.");
                        }
                    });
                    drawSettingRow("Dynamic Objects", [&] {
                        if (ImGui::Checkbox("##GiDynamicObjects", &uiGiDynamicObjects)) {
                            applySkySettings();
                        }
                        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                            ImGui::SetTooltip("Moving, skinned and physics objects bounce light and cast\n"
                                              "GI occlusion. Off: they only receive it.");
                        }
                    });
                    drawSettingRow("Voxel Shadows", [&] {
                        if (ImGui::Checkbox("##GiVoxelShadows", &uiGiVoxelShadows)) {
                            applySkySettings();
                        }
                        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                            ImGui::SetTooltip("Lights without a shadow map are occluded by marching the\n"
                                              "voxel grid, so they do not light the far side of walls in\n"
                                              "the bounce. Costs only when the volume is re-lit.");
                        }
                    });
                    drawSettingRow("GPU Update", [&] {
                        const Renderer::VoxelGIStats giStats = renderer.voxelGIStats();
                        if (giStats.gpuMs < 0.0) {
                            ImGui::TextDisabled("-");
                        } else {
                            ImGui::Text("%.2f ms x %d/s  (%.0f MB)", giStats.gpuMs, giStats.updatesPerSecond,
                                        static_cast<double>(giStats.vramBytes) / (1024.0 * 1024.0));
                        }
                    });
                    drawSettingRow("GPU Per Frame", [&] {
                        const Renderer::VoxelGIStats giStats = renderer.voxelGIStats();
                        ImGui::Text("pre %.2f  trace %.2f  view %.2f ms",
                                    std::max(0.0, giStats.prepassMs), std::max(0.0, giStats.traceMs),
                                    std::max(0.0, giStats.viewMs));
                        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                            ImGui::SetTooltip("GPU time of the screen-space GI pre-pass and cone trace, and of\n"
                                              "the whole editor viewport / player view for comparison. The\n"
                                              "full-resolution fallback trace runs inside the surface pass and\n"
                                              "counts toward view only.");
                        }
                        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                            ImGui::SetTooltip("GPU time of the last volume update (voxelize, light, mips,\n"
                                              "bounces), how many ran in the last second, and the volume's\n"
                                              "video memory. The per-pixel gather is not included.");
                        }
                    });
                    ImGui::EndDisabled();
                    ImGui::EndTable();
                }
                ImGui::EndDisabled();
            }

            drawSection("Baked GI");
            if (beginSettingsTable("##EnvironmentBakedGiTable")) {
                drawSettingRow("Use Baked GI", [&] {
                    if (ImGui::Checkbox("##GiBakedEnabled", &uiGiBakedEnabled)) {
                        applySkySettings();
                    }
                    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                        ImGui::SetTooltip("Light invariable objects from a baked probe grid instead of the\n"
                                          "live voxel GI. Works in the player and on Quest. Falls back to\n"
                                          "the live behaviour when no valid bake is loaded.");
                    }
                });
                drawSettingRow("Probe Spacing", [&] {
                    if (ImGui::DragFloat("##GiBakeSpacing", &uiGiBakeProbeSpacing, 0.01f, 0.1f, 4.0f, "%.2f m")) {
                        uiGiBakeProbeSpacing = std::clamp(uiGiBakeProbeSpacing, 0.1f, 4.0f);
                        applySkySettings();
                    }
                    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                        ImGui::SetTooltip("Desired distance between probes. Smaller is sharper and larger on disk.\nThe bake increases spacing automatically if the grid exceeds memory or texture limits.");
                    }
                });
                drawSettingRow("Bake Resolution", [&] {
                    if (GIBakeResolutionField("##GiBakeResolution", uiGiBakeResolution, false)) applySkySettings();
                });
                drawSettingRow("Normal Offset", [&] {
                    if (ImGui::SliderFloat("##GiBakeNormalOffset", &uiGiBakeNormalOffset, 0.0f, 1.0f, "%.2f")) {
                        applySkySettings();
                    }
                    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                        ImGui::SetTooltip("Runtime sample offset along the surface normal, as a fraction of\n"
                                          "the probe spacing. Raise it to fix light leaking / darkening.");
                    }
                });
                drawSettingRow("Baked Intensity", [&] {
                    if (ImGui::SliderFloat("##GiBakedIntensity", &uiGiBakedIntensity, 0.0f, 4.0f, "%.2f")) {
                        applySkySettings();
                    }
                    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                        ImGui::SetTooltip("Multiplies GI Intensity for the bake only. 1 matches the live GI.");
                    }
                });
                drawSettingRow("Baked AO Strength", [&] {
                    if (ImGui::SliderFloat("##GiBakedAoStrength", &uiGiBakedAoStrength, 0.0f, 4.0f, "%.2f")) {
                        applySkySettings();
                    }
                });
                drawSettingRow("Bake", [&] {
                    const bool canBake = renderer.giSupported();
                    ImGui::BeginDisabled(!canBake);
                    if (ImGui::Button("Bake GI")) {
                        renderer.requestGIBake();
                    }
                    ImGui::EndDisabled();
                    if (!canBake && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                        ImGui::SetTooltip("Baking needs compute shaders: %s", renderer.giUnsupportedReason().c_str());
                    } else if (canBake && ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                        ImGui::SetTooltip("Bakes GI for objects marked Invariable into a probe grid, plus\n"
                                          "Reflection Cast probes, and saves it next to the project.");
                    }
                    ImGui::SameLine();
                    ImGui::BeginDisabled(uiGiBakePath.empty());
                    if (ImGui::Button("Clear Bake")) {
                        uiGiBakePath.clear();
                        // Bake Config areas use the same switch; clearing the scene bake keeps them.
                        if (renderer.bakeAreaCount() == 0) uiGiBakedEnabled = false;
                        applySkySettings();
                    }
                    ImGui::EndDisabled();
                });
                const bool sceneHasBakeAreas = std::any_of(sceneObjects.begin(), sceneObjects.end(),
                    [](const SceneObject& candidate) { return candidate.hasBakeConfig; });
                if (sceneHasBakeAreas) {
                    drawSettingRow("Areas", [&] {
                        ImGui::BeginDisabled(!renderer.giSupported());
                        if (ImGui::Button("Bake All Areas")) requestGIBakeAllAreas();
                        ImGui::EndDisabled();
                        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                            ImGui::SetTooltip("Bakes every Bake Config area and each of its variants, one after\n"
                                              "another. Areas switched off in the Hierarchy are included.");
                        }
                        ImGui::SameLine();
                        ImGui::TextDisabled("%zu in use", renderer.bakeAreaCount());
                    });
                }
                drawSettingRow("Status", [&] {
                    if (uiGiBakePath.empty()) {
                        ImGui::TextDisabled("No bake");
                    } else {
                        std::error_code ec;
                        const fs::path abs = projectManager.currentProject.projectPath / fs::path(uiGiBakePath);
                        const bool exists = fs::exists(abs, ec);
                        ImGui::TextWrapped("%s  [%s]", uiGiBakePath.c_str(), exists ? "Found" : "Missing");
                    }
                    const Renderer::BakedGIInfo bakeInfo = renderer.bakedGIInfo();
                    if (bakeInfo.valid) {
                        ImGui::Text("%dx%dx%d probes, %.1f MB, %d reflection(s)%s", bakeInfo.dims.x,
                                    bakeInfo.dims.y, bakeInfo.dims.z,
                                    static_cast<double>(bakeInfo.gpuBytes) / (1024.0 * 1024.0),
                                    static_cast<int>(bakeInfo.reflections),
                                    bakeInfo.hasDirect ? ", baked lights" : "");
                        // Hashing walks the scene; a few times a second is plenty for a status line.
                        static uint64_t cachedInputHash = 0;
                        static int hashCountdown = 0;
                        if (--hashCountdown <= 0) {
                            cachedInputHash = renderer.giBakeInputHash(sceneObjects, skySettings);
                            hashCountdown = 20;
                        }
                        if (cachedInputHash == bakeInfo.inputHash) {
                            ImGui::TextColored(ImVec4(0.45f, 0.85f, 0.45f, 1.0f), "Up to date");
                        } else {
                            ImGui::TextColored(ImVec4(0.95f, 0.75f, 0.3f, 1.0f),
                                               "Stale: invariable objects, lights or bake settings changed");
                        }
                    } else if (!bakeInfo.error.empty() && !uiGiBakePath.empty()) {
                        ImGui::TextColored(ImVec4(0.95f, 0.4f, 0.4f, 1.0f), "Load failed: %s", bakeInfo.error.c_str());
                    }
                    if (!renderer.giBakeStatusText.empty()) {
                        ImGui::TextWrapped("%s", renderer.giBakeStatusText.c_str());
                    }
                });
                ImGui::EndTable();
            }

            drawSection("Screen Space Reflections");
            if (beginSettingsTable("##EnvironmentSsrTable")) {
                drawSettingRow("Enabled", [&] {
                    if (ImGui::Checkbox("##EnableSsr", &uiSsrEnabled)) {
                        applySkySettings();
                    }
                    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                        ImGui::SetTooltip("Reflects what is already on screen, tracing the depth buffer.\n"
                                          "Falls back to the reflection cube above wherever the ray\n"
                                          "leaves the frame, so enabling those too is worth it.\n"
                                          "Costs an extra pass over opaque geometry while on.");
                    }
                });
                ImGui::BeginDisabled(!uiSsrEnabled);
                drawSettingRow("Intensity", [&] {
                    if (ImGui::SliderFloat("##SsrIntensity", &uiSsrIntensity, 0.0f, 2.0f, "%.2f")) {
                        applySkySettings();
                    }
                });
                drawSettingRow("Distance", [&] {
                    if (ImGui::DragFloat("##SsrMaxDistance", &uiSsrMaxDistance, 0.25f, 0.5f, 1000.0f, "%.1f")) {
                        uiSsrMaxDistance = std::max(0.01f, uiSsrMaxDistance);
                        applySkySettings();
                    }
                });
                drawSettingRow("Max Roughness", [&] {
                    if (ImGui::SliderFloat("##SsrMaxRoughness", &uiSsrMaxRoughness, 0.0f, 1.0f, "%.2f")) {
                        applySkySettings();
                    }
                    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                        ImGui::SetTooltip("Rougher surfaces than this are left to the reflection cube.\n"
                                          "Screen-space tracing is a mirror technique - one ray\n"
                                          "blurred is a smear, not a rough reflection.");
                    }
                });
                drawSettingRow("Thickness", [&] {
                    if (ImGui::SliderFloat("##SsrThickness", &uiSsrThickness, 0.01f, 5.0f, "%.2f")) {
                        applySkySettings();
                    }
                    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                        ImGui::SetTooltip("How far behind a surface a ray may land and still count as\n"
                                          "hitting it. Too low breaks reflections up on grazing\n"
                                          "geometry; too high lets rays hit the back of thin objects.");
                    }
                });
                drawSettingRow("Steps", [&] {
                    if (ImGui::SliderInt("##SsrSteps", &uiSsrSteps, 8, 256)) {
                        applySkySettings();
                    }
                    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                        ImGui::SetTooltip("A ceiling, not a fixed cost. The march takes one step per\n"
                                          "pixel the reflection crosses on screen, so short\n"
                                          "reflections are cheap however high this is - raise it\n"
                                          "until long reflections stop breaking up.");
                    }
                });
                drawSettingRow("Refine", [&] {
                    if (ImGui::SliderInt("##SsrRefineSteps", &uiSsrRefineSteps, 0, 16)) {
                        applySkySettings();
                    }
                    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                        ImGui::SetTooltip("Binary-search passes that sharpen a crossing once the march\n"
                                          "has stepped through a surface. Far cheaper than raising\n"
                                          "Steps, and this is what removes the staircase.");
                    }
                });
                drawSettingRow("Half Res", [&] {
                    if (ImGui::Checkbox("##SsrHalfRes", &uiSsrHalfResolution)) {
                        applySkySettings();
                    }
                });
                ImGui::EndDisabled();
                ImGui::EndTable();
            }

            drawSection("Clouds");
            if (beginSettingsTable("##EnvironmentCloudTable")) {
                drawSettingRow("Sky Resolution", [&] {
                    const int options[] = { 64, 128, 256, 512, 1024 };
                    const char* labels[] = { "64", "128", "256 (recommended)", "512", "1024" };
                    int idx = 2;
                    for (int i = 0; i < 5; ++i) {
                        if (options[i] == uiSkyResolution) { idx = i; break; }
                    }
                    if (ImGui::Combo("##SkyResolution", &idx, labels, IM_ARRAYSIZE(labels))) {
                        uiSkyResolution = options[std::clamp(idx, 0, 4)];
                        applySkySettings();
                    }
                    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                        ImGui::SetTooltip("Cube face size for the cached sky. The cloud march runs per\n"
                                          "baked pixel across six faces, so this is the biggest cost\n"
                                          "lever there is - 1024 is 16x the work of 256 for a sky that\n"
                                          "is mostly smooth gradient either way.");
                    }
                });
                drawSettingRow("Sky Refresh", [&] {
                    if (ImGui::SliderFloat("##SkyRefresh", &uiSkyRefreshInterval, 0.0f, 1.0f, "%.2f s")) {
                        applySkySettings();
                    }
                    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                        ImGui::SetTooltip("How often the whole cube is rebuilt. All six faces are baked\n"
                                          "together - lower is smoother cloud motion and more cost.");
                    }
                });
                drawSettingRow("Mode", [&] {
                    const char* modes[] = { "Flat band (cheap)", "Volumetric (ray-marched)" };
                    if (ImGui::Combo("##CloudMode", &uiCloudMode, modes, IM_ARRAYSIZE(modes))) {
                        applySkySettings();
                    }
                    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                        ImGui::SetTooltip("Volumetric marches a cloud slab with a light march toward\n"
                                          "the sun, so clouds have interior shading and a silver lining\n"
                                          "instead of being a flat sheet.\n"
                                          "\n"
                                          "Far more expensive per pixel - keep Cached Sky on, which\n"
                                          "bakes the sky a cubemap face at a time instead of paying\n"
                                          "for it per screen pixel every frame.");
                    }
                });
                ImGui::BeginDisabled(uiCloudMode != 1);
                drawSettingRow("Coverage", [&] {
                    if (ImGui::SliderFloat("##CloudCoverage", &uiCloudCoverage, 0.0f, 1.0f, "%.2f")) {
                        applySkySettings();
                    }
                    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                        ImGui::SetTooltip("Overridden while Weather is enabled - the mode drives it.");
                    }
                });
                drawSettingRow("Density", [&] {
                    if (ImGui::SliderFloat("##CloudDensity", &uiCloudDensity, 0.0f, 3.0f, "%.2f")) {
                        applySkySettings();
                    }
                });
                drawSettingRow("Base Height", [&] {
                    if (ImGui::DragFloat("##CloudBottom", &uiCloudBottom, 10.0f, 1.0f, 20000.0f, "%.0f")) {
                        applySkySettings();
                    }
                });
                drawSettingRow("Top Height", [&] {
                    if (ImGui::DragFloat("##CloudTop", &uiCloudTop, 10.0f, 2.0f, 40000.0f, "%.0f")) {
                        applySkySettings();
                    }
                });
                drawSettingRow("Wind", [&] {
                    if (ImGui::SliderFloat("##CloudWind", &uiCloudWind, 0.0f, 5.0f, "%.2f")) {
                        applySkySettings();
                    }
                });
                drawSettingRow("Horizon Fade", [&] {
                    if (ImGui::SliderFloat("##CloudHorizonFade", &uiCloudHorizonFade, 0.0f, 0.6f, "%.3f")) {
                        applySkySettings();
                    }
                    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                        ImGui::SetTooltip("Fades clouds out toward the horizon, so the finite edge of\n"
                                          "the layer and the point where the noise repeats dissolve\n"
                                          "into haze instead of visibly ending.");
                    }
                });
                drawSettingRow("Steps", [&] {
                    if (ImGui::SliderInt("##CloudSteps", &uiCloudSteps, 4, 64)) {
                        applySkySettings();
                    }
                });
                drawSettingRow("Light Steps", [&] {
                    if (ImGui::SliderInt("##CloudLightSteps", &uiCloudLightSteps, 1, 8)) {
                        applySkySettings();
                    }
                    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                        ImGui::SetTooltip("Samples toward the sun per cloud sample. This is what gives\n"
                                          "a cloud an interior; at 1 it reads as a flat cut-out.");
                    }
                });
                ImGui::EndDisabled();
                ImGui::EndTable();
            }

            drawSection("Weather");
            if (beginSettingsTable("##EnvironmentWeatherTable")) {
                drawSettingRow("Enabled", [&] {
                    if (ImGui::Checkbox("##EnableWeather", &uiWeatherEnabled)) {
                        applySkySettings();
                    }
                    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                        ImGui::SetTooltip("Drives cloud cover, rain, lightning and an ambience track\n"
                                          "from one control. Off by default, and while off it writes\n"
                                          "to none of them - a scene keeps whatever it was authored with.");
                    }
                });
                ImGui::BeginDisabled(!uiWeatherEnabled);
                drawSettingRow("Condition", [&] {
                    const char* modes[] = { "Clear", "Overcast", "Dark Cloudy", "Rain", "Thunderstorm" };
                    if (ImGui::Combo("##WeatherMode", &uiWeatherMode, modes, IM_ARRAYSIZE(modes))) {
                        applySkySettings();
                    }
                });
                drawSettingRow("Intensity", [&] {
                    if (ImGui::SliderFloat("##WeatherIntensity", &uiWeatherIntensity, 0.0f, 1.0f, "%.2f")) {
                        applySkySettings();
                    }
                    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                        ImGui::SetTooltip("Blends from clear toward the chosen condition, so light rain\n"
                                          "and a downpour are one mode at two strengths.");
                    }
                });
                drawSettingRow("Wind Speed", [&] {
                    if (ImGui::SliderFloat("##WeatherWind", &uiWeatherWindSpeed, 0.0f, 4.0f, "%.2f")) {
                        applySkySettings();
                    }
                });
                drawSettingRow("Rain Opacity", [&] {
                    if (ImGui::SliderFloat("##WeatherRainOpacity", &uiWeatherRainOpacity, 0.0f, 2.0f, "%.2f")) {
                        applySkySettings();
                    }
                });
                drawSettingRow("Rain Speed", [&] {
                    if (ImGui::SliderFloat("##WeatherRainSpeed", &uiWeatherRainSpeed, 0.0f, 6.0f, "%.2f")) {
                        applySkySettings();
                    }
                });
                drawSettingRow("Rain Scale", [&] {
                    if (ImGui::SliderFloat("##WeatherRainScale", &uiWeatherRainScale, 0.05f, 4.0f, "%.2f")) {
                        applySkySettings();
                    }
                });
                drawSettingRow("3D Rain", [&] {
                    if (ImGui::Checkbox("##WeatherRain3D", &uiWeatherRain3D)) {
                        applySkySettings();
                    }
                    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                        ImGui::SetTooltip("World-space rain streaks and splashes, stopped by roofs and\n"
                                          "overhangs. Replaces the screen-space streaks when on.");
                    }
                });
                if (uiWeatherRain3D) {
                    drawSettingRow("Rain Density", [&] {
                        if (ImGui::SliderFloat("##WeatherRainDensity", &uiWeatherRainDensity, 0.0f, 4.0f, "%.2f")) {
                            applySkySettings();
                        }
                        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                            ImGui::SetTooltip("Scales how many streaks and splashes 3D rain draws.\n"
                                              "Cost grows roughly linearly with it.");
                        }
                    });
                }
                drawSettingRow("Lightning Interval", [&] {
                    if (ImGui::SliderFloat("##WeatherLightningInterval", &uiWeatherLightningInterval, 0.5f, 60.0f, "%.1f s")) {
                        applySkySettings();
                    }
                    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                        ImGui::SetTooltip("Average gap between strikes. The real gap is randomised\n"
                                          "around it so a storm does not tick like a metronome.");
                    }
                });
                drawSettingRow("Lightning Intensity", [&] {
                    if (ImGui::SliderFloat("##WeatherLightningIntensity", &uiWeatherLightningIntensity, 0.0f, 8.0f, "%.2f")) {
                        applySkySettings();
                    }
                });
                ImGui::EndDisabled();
                ImGui::EndTable();
            }

            drawSection("Weather Sounds");
            if (beginSettingsTable("##EnvironmentWeatherSoundTable")) {
                ImGui::BeginDisabled(!uiWeatherEnabled);
                drawSettingRow("Volume", [&] {
                    if (ImGui::SliderFloat("##WeatherVolume", &uiWeatherAmbienceVolume, 0.0f, 1.0f, "%.2f")) {
                        applySkySettings();
                    }
                });
                drawSettingRow("Heavy Rain At", [&] {
                    if (ImGui::SliderFloat("##WeatherHeavyThreshold", &uiWeatherHeavyThreshold, 0.0f, 1.0f, "%.2f")) {
                        applySkySettings();
                    }
                    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                        ImGui::SetTooltip("Intensity at which Rain swaps to the heavy loop.");
                    }
                });
                drawWeatherSoundRow("Clear", "##WxClear", uiWeatherClearSound);
                drawWeatherSoundRow("Overcast", "##WxOvercast", uiWeatherOvercastSound);
                drawWeatherSoundRow("Rain", "##WxRain", uiWeatherRainSound);
                drawWeatherSoundRow("Heavy Rain", "##WxHeavyRain", uiWeatherHeavyRainSound);
                drawWeatherSoundRow("Thunder", "##WxThunder", uiWeatherThunderSound);
                ImGui::EndDisabled();
                ImGui::EndTable();
            }

            drawSection("Wind");
            if (beginSettingsTable("##EnvironmentWindTable")) {
                drawSettingRow("Enabled", [&] {
                    if (ImGui::Checkbox("##WindEnabled", &uiWindEnabled)) {
                        applySkySettings();
                    }
                    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                        ImGui::SetTooltip("Scene wind for project shader materials. One wind drives every\n"
                                          "tree and bush, like a directional WindZone in Unity. Off\n"
                                          "leaves foliage standing still.");
                    }
                });
                ImGui::BeginDisabled(!uiWindEnabled);
                drawSettingRow("Direction Yaw", [&] {
                    if (ImGui::SliderFloat("##WindYaw", &uiWindYaw, -180.0f, 180.0f, "%.0f deg")) {
                        applySkySettings();
                    }
                    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                        ImGui::SetTooltip("Heading the wind blows toward: 0 is world +Z, 90 is +X.");
                    }
                });
                drawSettingRow("Direction Pitch", [&] {
                    if (ImGui::SliderFloat("##WindPitch", &uiWindPitch, -89.0f, 89.0f, "%.0f deg")) {
                        applySkySettings();
                    }
                    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                        ImGui::SetTooltip("Tilts the wind up (positive) or down. Usually left at 0.");
                    }
                });
                drawSettingRow("Main", [&] {
                    if (ImGui::SliderFloat("##WindMain", &uiWindMain, 0.0f, 10.0f, "%.2f")) {
                        applySkySettings();
                    }
                    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                        ImGui::SetTooltip("Base strength - how far trunks and branches bend.");
                    }
                });
                drawSettingRow("Turbulence", [&] {
                    if (ImGui::SliderFloat("##WindTurbulence", &uiWindTurbulence, 0.0f, 10.0f, "%.2f")) {
                        applySkySettings();
                    }
                    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                        ImGui::SetTooltip("Leaf flutter and edge bending. Scaled by Main, so it has\n"
                                          "no effect while Main is 0.");
                    }
                });
                drawSettingRow("Pulse Magnitude", [&] {
                    if (ImGui::SliderFloat("##WindPulseMagnitude", &uiWindPulseMagnitude, 0.0f, 10.0f, "%.2f")) {
                        applySkySettings();
                    }
                    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                        ImGui::SetTooltip("How much gusts add on top of Main.");
                    }
                });
                drawSettingRow("Pulse Frequency", [&] {
                    if (ImGui::SliderFloat("##WindPulseFrequency", &uiWindPulseFrequency, 0.0f, 5.0f, "%.2f")) {
                        applySkySettings();
                    }
                    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                        ImGui::SetTooltip("How often gusts come and go.");
                    }
                });
                drawSettingRow("Multiplier", [&] {
                    if (ImGui::SliderFloat("##WindMultiplier", &uiWindMultiplier, 0.0f, 10.0f, "%.2f")) {
                        applySkySettings();
                    }
                    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                        ImGui::SetTooltip("Scales strength and turbulence together.");
                    }
                });
                drawSettingRow("Follow Weather", [&] {
                    if (ImGui::Checkbox("##WindFollowWeather", &uiWindFollowWeather)) {
                        applySkySettings();
                    }
                    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                        ImGui::SetTooltip("While Weather is enabled, scale the wind by the current\n"
                                          "condition, so a storm bends the trees harder than a clear day.");
                    }
                });
                ImGui::EndDisabled();
                ImGui::EndTable();
            }

            drawSection("Volumetric Lighting");
            if (beginSettingsTable("##EnvironmentVolumetricTable")) {
                drawSettingRow("Enabled", [&] {
                    if (ImGui::Checkbox("##EnableVolumetric", &uiVolumetricEnabled)) {
                        applySkySettings();
                    }
                    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                        ImGui::SetTooltip("Light scattering in the air between the camera and what it sees:\n"
                                          "god rays, visible spot cones, haze picking up the sun.\n"
                                          "Only shadow-casting lights take part - the effect is their\n"
                                          "shadow map sampled along the view ray, so a light without one\n"
                                          "has nothing to cut its beams.");
                    }
                });
                ImGui::BeginDisabled(!uiVolumetricEnabled);
                drawSettingRow("Intensity", [&] {
                    if (ImGui::SliderFloat("##VolumetricIntensity", &uiVolumetricIntensity, 0.0f, 4.0f, "%.2f")) {
                        applySkySettings();
                    }
                });
                drawSettingRow("Density", [&] {
                    if (ImGui::SliderFloat("##VolumetricDensity", &uiVolumetricDensity, 0.0f, 0.5f, "%.3f")) {
                        applySkySettings();
                    }
                    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                        ImGui::SetTooltip("How much medium there is per world unit. Prefer this over\n"
                                          "Intensity for the overall level - it is the physical knob.");
                    }
                });
                drawSettingRow("Scattering", [&] {
                    if (ImGui::SliderFloat("##VolumetricScattering", &uiVolumetricScattering, -0.95f, 0.95f, "%.2f")) {
                        applySkySettings();
                    }
                    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                        ImGui::SetTooltip("Forward scattering. Positive makes beams blaze when you look\n"
                                          "toward the light and fade when you look away; 0 scatters evenly.");
                    }
                });
                drawSettingRow("Distance", [&] {
                    if (ImGui::DragFloat("##VolumetricMaxDistance", &uiVolumetricMaxDistance, 0.5f, 1.0f, 10000.0f, "%.1f")) {
                        uiVolumetricMaxDistance = std::max(0.01f, uiVolumetricMaxDistance);
                        applySkySettings();
                    }
                });
                drawSettingRow("Max Intensity", [&] {
                    if (ImGui::SliderFloat("##VolumetricMaxIntensity", &uiVolumetricMaxIntensity, 0.0f, 8.0f, "%.2f")) {
                        applySkySettings();
                    }
                    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                        ImGui::SetTooltip("Ceiling on in-scattered light, rolled off smoothly rather\n"
                                          "than clipped. The pass only ever ADDS light, so a shaft\n"
                                          "crossing an already-bright surface blows out and then blooms.\n"
                                          "0 removes the limit.");
                    }
                });
                drawSettingRow("Denoise", [&] {
                    if (ImGui::Checkbox("##VolumetricDenoise", &uiVolumetricDenoise)) {
                        applySkySettings();
                    }
                    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                        ImGui::SetTooltip("Depth-aware blur over the volumetric buffer. The march\n"
                                          "dithers each ray so its error lands as grain rather than\n"
                                          "rings; this clears the grain, which is what makes a low\n"
                                          "step count usable.");
                    }
                });
                drawSettingRow("Denoise Radius", [&] {
                    ImGui::BeginDisabled(!uiVolumetricDenoise);
                    if (ImGui::SliderInt("##VolumetricDenoiseRadius", &uiVolumetricDenoiseRadius, 1, 8)) {
                        applySkySettings();
                    }
                    ImGui::EndDisabled();
                });
                drawSettingRow("Steps", [&] {
                    if (ImGui::SliderInt("##VolumetricSteps", &uiVolumetricSteps, 4, 256)) {
                        applySkySettings();
                    }
                    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                        ImGui::SetTooltip("Samples along each view ray. Cost is this times the number of\n"
                                          "shadowed lights, per pixel - raise it only until the banding\n"
                                          "stops, because past that it buys nothing.");
                    }
                });
                drawSettingRow("Half Res", [&] {
                    if (ImGui::Checkbox("##VolumetricHalfRes", &uiVolumetricHalfResolution)) {
                        applySkySettings();
                    }
                    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                        ImGui::SetTooltip("March at half width and height and upsample. About a quarter of\n"
                                          "the cost, and rarely visible - the effect is low-frequency.");
                    }
                });
                ImGui::EndDisabled();
                ImGui::EndTable();
            }

            drawSection("Global Ambient");
            glm::vec3 ambient = renderer.getAmbientColor();
            if (beginSettingsTable("##EnvironmentAmbientTable")) {
                drawSettingRow("Color", [&] {
                    if (ImGui::ColorEdit3("##AmbientColor", &ambient.x, ImGuiColorEditFlags_DisplayRGB)) {
                        renderer.setAmbientColor(ambient);
                        projectManager.currentProject.hasUnsavedChanges = true;
                    }
                });
                ImGui::EndTable();
            }
            ImGui::EndTabItem();
        }

        if (ImGui::BeginTabItem("Lighting")) {
            int active3DLights = 0;
            for (const SceneObject& obj : sceneObjects) {
                if (IsObjectEnabledInHierarchy(obj) && obj.hasLight && obj.light.enabled && obj.light.intensity > 0.0f) {
                    ++active3DLights;
                }
            }

            ImGui::TextDisabled("Realtime Lighting");
            if (beginSettingsTable("##EnvironmentLightingTable")) {
                int maxLights = renderer.getMaxRealtimeLights();
                drawSettingRow("Max 3D Lights", [&] {
                    if (ImGui::SliderInt("##MaxRealtimeLights", &maxLights, 1, kRendererMaxRealtimeLights)) {
                        renderer.setMaxRealtimeLights(maxLights);
                        saveEditorUserSettings();
                    }
                });
                int shadowResolution = renderer.getShadowMapResolution();
                drawSettingRow("Shadow Res", [&] {
                    if (ImGui::DragInt("##DefaultShadowResolution", &shadowResolution, 64.0f, 128, 4096)) {
                        renderer.setShadowMapResolution(shadowResolution);
                    }
                });
                bool shaderAutoReload = renderer.isShaderAutoReloadEnabled();
                drawSettingRow("Shader Reload", [&] {
                    if (ImGui::Checkbox("##ShaderAutoReload", &shaderAutoReload)) {
                        renderer.setShaderAutoReload(shaderAutoReload);
                    }
                });
                drawSettingRow("Lighting Res", [&] {
                    bool resChanged = ImGui::Checkbox("Auto##Light2DResAuto", &buildSettings.light2DLightingResolutionAuto);
                    ImGui::SameLine();
                    if (ImGui::SliderFloat("##Light2DRes", &buildSettings.light2DLightingResolution, 0.25f, 1.0f, "%.2fx")) {
                        buildSettings.light2DLightingResolution = std::clamp(buildSettings.light2DLightingResolution, 0.25f, 1.0f);
                        resChanged = true;
                    }
                    if (ImGui::IsItemHovered()) {
                        ImGui::SetTooltip("Internal render scale for the 2D light buffers (ships with the game).\n"
                                          "Auto: adaptive downscale at high resolution / many lights.\n"
                                          "Off: render lighting at exactly this scale.");
                    }
                    if (resChanged) saveBuildSettings();
                });
                drawSettingRow("Lighting Filter", [&] {
                    if (ImGui::Checkbox("Pixel (Nearest)##Light2DPixelFilter", &buildSettings.light2DLightingPixelFilter)) {
                        saveBuildSettings();
                    }
                    if (ImGui::IsItemHovered()) {
                        ImGui::SetTooltip("How the 2D lighting output is filtered (ships with the game).\n"
                                          "Off: bilinear (smooth light).\n"
                                          "On: nearest — crisp pixel-art light, and skips the bilinear taps when\n"
                                          "sampling the light buffers (a little cheaper per pixel).");
                    }
                });
                drawSettingRow("Lighting Depth", [&] {
                    if (ImGui::Checkbox("SDR 8-bit##Light2DSDR", &buildSettings.light2DLightingSDR)) {
                        saveBuildSettings();
                    }
                    if (ImGui::IsItemHovered()) {
                        ImGui::SetTooltip("Internal format of the 2D lighting buffers (ships with the game).\n"
                                          "Off: HDR RGBA16F.\n"
                                          "On: SDR RGBA8 — halves the lighting-buffer bandwidth (runs faster),\n"
                                          "but overbright/additive light is clamped at white (no HDR overshoot).");
                    }
                });
                drawSettingRow("Active 3D", [&] {
                    ImGui::Text("%d / %d", active3DLights, renderer.getMaxRealtimeLights());
                });
                drawSettingRow("Active 2D", [&] {
                    ImGui::Text("%d", light2DActiveCountLastFrame);
                });
                drawSettingRow("Shadow Maps", [&] {
                    ImGui::Text("4 realtime shadow maps");
                });
                ImGui::EndTable();
            }
            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();
    }
    ImGui::PopStyleVar(3);

    ImGui::End();
}
#pragma endregion

#pragma region Camera Window
void Engine::renderCameraWindow() {
    if (!showCameraWindow) return;
    const bool cameraVisible =
        ImGui::Begin(Loc::Window("WINDOW_CAMERA", "Camera"), &showCameraWindow);
    {
        static double cameraRailState[2] = { -1.0, -1.0 };
        if (ViewportRenderHelpers::CanSkipHiddenPanelBody(cameraVisible, cameraRailState)) {
            ImGui::End();
            return;
        }
    }

    ImGui::TextDisabled("Movement");
    ImGui::SetNextItemWidth(-1);
    if (ImGui::DragFloat("Base Speed", &camera.moveSpeed, 0.1f, 0.1f, 100.0f, "%.2f")) {
        camera.moveSpeed = std::max(0.01f, camera.moveSpeed);
    }
    ImGui::SetNextItemWidth(-1);
    if (ImGui::DragFloat("Sprint Speed", &camera.sprintSpeed, 0.1f, 0.1f, 200.0f, "%.2f")) {
        camera.sprintSpeed = std::max(camera.moveSpeed, camera.sprintSpeed);
    }
    ImGui::Checkbox("Smooth Movement", &camera.smoothMovement);
    ImGui::BeginDisabled(!camera.smoothMovement);
    ImGui::SetNextItemWidth(-1);
    ImGui::DragFloat("Acceleration", &camera.acceleration, 0.1f, 0.1f, 100.0f, "%.2f");
    ImGui::EndDisabled();

    ImGui::End();
}
#pragma endregion
