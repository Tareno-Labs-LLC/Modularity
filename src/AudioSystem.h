#pragma once
#include "Common.h"
#include "SceneObject.h"
#include "Camera.h"
#include "AudioFX.h"
#include "AudioEnvironmentReverb.h"
#include "../include/ThirdParty/miniaudio.h"
#include <unordered_map>
#include <unordered_set>
#include <memory>
#include <atomic>
#include <array>
#include <chrono>
struct AudioClipPreview {
    bool loaded = false;
    std::string path;
    uint32_t channels = 0;
    uint32_t sampleRate = 0;
    double durationSeconds = 0.0;
    std::vector<float> waveform;
    std::vector<float> waveformLeft;
    std::vector<float> waveformRight;
};
class AudioSystem {
public:
    struct DecodedAudioData {
        std::vector<float> pcmFrames;
        ma_audio_buffer_ref buffer{};
        ma_uint32 channels = 0;
        ma_uint32 sampleRate = 0;
        ma_uint64 frameCount = 0;
        bool initialized = false;
    };
    bool init();
    void shutdown();
    bool isReady() const { return initialized; }
    // Whole-mix output gain (0..1) on the miniaudio engine endpoint. Runtime only, not saved.
    void setMasterVolume(float volume);
    float getMasterVolume();
    void onPlayStart(const std::vector<SceneObject>& objects);
    void onPlayStop();
    void update(const std::vector<SceneObject>& objects, const Camera& listenerCamera, bool playing);
    bool playPreview(const std::string& path, float volume = 1.0f, bool loop = false);
    bool playOneShot(const std::string& path, float volume = 1.0f, float pitch = 1.0f);
    // Editor interface sounds. Dry (never through the scene's reverb), never in the preview slot
    // the asset / Inspector audio player uses, and not cut when Play mode starts or stops.
    bool playUiSound(const std::string& path, float volume);
    void stopPreview();
    bool playWeatherAmbience(const std::string& path, float volume);
    void stopWeatherAmbience();
    const std::string& getWeatherAmbiencePath() const { return weatherAmbiencePath; }
    bool isPreviewing(const std::string& path) const;
    const AudioClipPreview* getPreview(const std::string& path);
    bool getPreviewTime(const std::string& path, double& cursorSeconds, double& durationSeconds) const;
    bool seekPreview(const std::string& path, double seconds);
    bool setPreviewLoop(bool loop);
    bool setPreviewVolume(float volume);
    void setPrefer2DSpatialAudio(bool enabled) { prefer2DSpatialAudio = enabled; }
    bool playObjectSound(const SceneObject& obj);
    bool playObjectOneShot(const SceneObject& obj, const std::string& clipPathOverride = "", float volumeScale = 1.0f);
    bool stopObjectSound(int objectId);
    bool setObjectLoop(const SceneObject& obj, bool loop);
    bool setObjectVolume(const SceneObject& obj, float volume);
    bool attachVideoStream(int streamId, ma_data_source* dataSource);
    void detachVideoStream(int streamId);
    bool configureVideoStream(int streamId, const SceneObject* routeObject, float volume, bool muted, bool loop, float pitch);
    bool setVideoStreamPlaying(int streamId, bool playing);
    bool seekVideoStreamToSeconds(int streamId, double seconds);
    bool getVideoStreamCursorSeconds(int streamId, double& cursorSeconds) const;

    void setGlobalAudioFX(const AudioFXChain& chain);
    AudioFXChain getGlobalAudioFX() const { return globalFXChain; }

    // Microphone input for scripts. Opened on request and kept open until released or play
    // stops. On Android the first request raises the RECORD_AUDIO prompt and the device
    // opens once it is granted, so a request can sit in WaitingForPermission for a while.
    enum class MicrophoneState { Off, WaitingForPermission, Active, Failed };
    void requestMicrophone();
    void releaseMicrophone();
    MicrophoneState getMicrophoneState() const { return micState; }
    const std::string& getMicrophoneStatus() const { return micStatus; }
    float getMicrophoneLevel() const;  // RMS, 0..1, smoothed over ~50 ms
    float getMicrophonePeak() const;   // decaying peak, 0..1

    struct AudioFXNode {
        ma_node_base baseNode;
        AudioFXProcessor* processor = nullptr;
        int channels = 0;
    };
    struct SimpleReverbNode {
        ma_node_base baseNode;
        int channels = 0;
        int sampleRate = 0;
        std::vector<std::vector<float>> combBuffers;
        std::vector<size_t> combIndex;
        std::vector<std::vector<float>> allpassBuffers;
        std::vector<size_t> allpassIndex;
        std::vector<float> preDelayBuffer;
        size_t preDelayIndex = 0;
        std::vector<float> reflectionsBuffer;
        size_t reflectionsIndex = 0;
        std::vector<float> lpState;
        float wetGain = 0.0f;
        float reflectionsGain = 0.0f;
        float decayTime = 1.5f;
        float decayHFRatio = 0.5f;
        float diffusion = 100.0f;
        float density = 100.0f;
        float hfReference = 5000.0f;
        float preDelaySeconds = 0.01f;
        float reflectionsDelaySeconds = 0.01f;
        size_t preDelayMaxFrames = 0;
        size_t reflectionsMaxFrames = 0;
        // Audio-thread only: set while no legacy zone is audible and the output filter has
        // settled, so the node skips its comb/allpass work entirely.
        bool idle = false;
    };
private:
    struct ReverbSettings {
        float room = -10000.0f;
        float roomHF = -10000.0f;
        float roomLF = -10000.0f;
        float decayTime = 1.5f;
        float decayHFRatio = 0.5f;
        float reflections = -10000.0f;
        float reflectionsDelay = 0.01f;
        float reverb = -10000.0f;
        float reverbDelay = 0.01f;
        float hfReference = 5000.0f;
        float lfReference = 250.0f;
        float roomRolloffFactor = 0.0f;
        float diffusion = 100.0f;
        float density = 100.0f;
        float dry = 1.0f;
    };
    struct ActiveSound {
        ma_sound sound;
        std::string clipPath;
        bool spatial = true;
        bool started = false;
        std::shared_ptr<DecodedAudioData> decodedData;
        std::unique_ptr<AudioFXProcessor> fxProcessor;
        AudioFXNode fxNode{};
        bool fxNodeReady = false;
        std::string fxSignature;
        // Environmental reverb send tap (created only while an environmental zone is audible).
        ReverbSendNode sendNode;
        bool sendNodeReady = false;
    };
    struct OneShotSound {
        ma_sound sound{};
        std::shared_ptr<DecodedAudioData> decodedData;
        ReverbSendNode sendNode;
        bool sendNodeReady = false;
    };
    // Environmental Reverb Zone, flattened per frame (no pointers into the scene, so one-shots
    // fired by scripts between frames can still use it safely).
    struct EnvZoneInfo {
        int objectId = -1;
        glm::vec3 center = glm::vec3(0.0f);
        ReverbZoneShape shape = ReverbZoneShape::Box;
        glm::vec3 halfSize = glm::vec3(1.0f);
        float blendDistance = 0.0f;
        float radius = 1.0f, minDistance = 0.0f, maxDistance = 1.0f;
        float exteriorLevel = 0.0f;     // 0..1
        float exteriorDistance = 0.0f;
        int priority = 0;
        float volume = 0.0f;
        float transitionTime = 0.6f;
        ReverbEnvironmentSettings settings;
        float listenerWeight = 0.0f;    // composited (overlaps never sum above 1)
        int slot = -1;
    };
    struct EnvSlotState {
        int zoneId = -1;                // -1 = free
        float weight = 0.0f;            // smoothed listener weight (power)
        float transitionTime = 0.6f;
        float releaseSeconds = 0.0f;
        float maxTailSeconds = 1.0f;
        ReverbEnvironmentSettings settings;
    };
    struct VideoStreamSound {
        ma_sound sound{};
        ma_data_source* dataSource = nullptr;
    };
    ma_engine engine{};
    ma_resource_manager resourceManager{};
    bool resourceManagerInitialized = false;
    bool initialized = false;
    std::unordered_map<int, std::unique_ptr<ActiveSound>> activeSounds;
    std::vector<std::unique_ptr<OneShotSound>> oneShotSounds;
    std::vector<std::unique_ptr<OneShotSound>> uiSounds;  // playUiSound(); only shutdown clears it
    std::unordered_map<int, std::unique_ptr<VideoStreamSound>> videoStreams;
    std::unordered_map<std::string, AudioClipPreview> previewCache;
    std::unordered_set<std::string> missingClips;
    SimpleReverbNode reverbNode{};
    // Environmental reverb: one shared bank of EnvReverb::kSlotCount acoustic environments.
    std::unique_ptr<EnvironmentReverbBank> envBank;
    EnvironmentReverbBankNode envBankNode{};
    bool envBankReady = false;
    std::array<EnvSlotState, EnvReverb::kSlotCount> envSlots{};
    std::vector<EnvZoneInfo> envZones;          // reused every frame (no per-frame allocation)
    std::array<float, EnvReverb::kSlotCount> envListenerWeights{};
    int envActiveSlotCount = 0;
    std::chrono::steady_clock::time_point envLastUpdate{};
    bool envHasLastUpdate = false;
    ma_splitter_node reverbSplitter{};
    ma_sound_group reverbGroup{};
    bool reverbReady = false;
    ReverbSettings currentReverb{};
    AudioFXProcessor globalFXProcessor;
    AudioFXNode globalFXNode{};
    bool globalFXReady = false;
    AudioFXChain globalFXChain;
    std::string globalFXSignature;
    bool globalFXFromComponent = false;
    ma_sound previewSound{};
    bool previewActive = false;
    std::string previewPath;
    std::shared_ptr<DecodedAudioData> previewDecodedData;

    ma_sound weatherSound{};
    bool weatherActive = false;
    std::string weatherAmbiencePath;
    std::shared_ptr<DecodedAudioData> weatherDecodedData;
    // The engine asks for the ambience every frame, so a path that fails to load is left
    // alone until this time (steady clock, seconds) instead of re-read from disk each frame.
    std::string weatherFailedPath;
    double weatherRetryAfterSec = 0.0;
    bool prefer2DSpatialAudio = false;
    glm::vec3 lastListenerPosition = glm::vec3(0.0f);

    // Written on the capture thread, read from scripts on the main thread.
    struct MicrophoneMeter {
        std::atomic<float> meanSquare{0.0f};
        std::atomic<float> peak{0.0f};
        ma_uint32 sampleRate = 48000;
    };
    std::unique_ptr<ma_device> micDevice;
    std::unique_ptr<MicrophoneMeter> micMeter;
    bool micWanted = false;
    bool micPermissionRequested = false;
    double micPermissionAskedAtSec = 0.0;
    unsigned micPermissionAskedResumeCount = 0;
    MicrophoneState micState = MicrophoneState::Off;
    std::string micStatus = "Off";
    std::string micListeningStatus;
    double micRetryAfterSec = 0.0;
    void pumpMicrophone();
    bool openMicrophoneDevice();
    void closeMicrophoneDevice();
    static void microphoneDataCallback(ma_device* device, void* output, const void* input, ma_uint32 frameCount);

    void destroyActiveSounds();
    void destroyOneShotSounds();
    void destroyVideoStreams();
    void cleanupFinishedOneShots();
    void cleanupFinishedUiSounds(bool destroyAll);
    bool ensureSoundFor(const SceneObject& obj);
    void refreshSoundParams(const SceneObject& obj, ActiveSound& snd);
    void applyAudioSourceParams(const SceneObject& obj, ma_sound& sound, float baseGain, bool loop);
    bool shouldUsePlanar2DAudio(const SceneObject& obj) const;
    float computePlanarPan(const SceneObject& obj, const glm::vec3& listenerPos, float spatialBlend) const;
    float computeDistanceAttenuation(const SceneObject& obj, const glm::vec3& listenerPos, const glm::vec3& sourcePos) const;
    glm::vec3 computeSpatializedPosition(const SceneObject& obj, float spatialBlend, const glm::vec3& listenerPos) const;
    float computeCustomAttenuation(const SceneObject& obj, const glm::vec3& listenerPos, const glm::vec3& sourcePos) const;
    AudioClipPreview loadPreview(const std::string& path);
    std::shared_ptr<DecodedAudioData> decodeClipToMemory(const std::string& path);
    bool initSoundFromPath(const std::string& path, ma_uint32 flags, ma_sound_group* group, ma_sound& sound, std::shared_ptr<DecodedAudioData>& decodedData);
    void releaseDecodedAudio(std::shared_ptr<DecodedAudioData>& decodedData);
    void updateReverb(const std::vector<SceneObject>& objects, const glm::vec3& listenerPos);
    ReverbSettings getReverbTarget(const std::vector<SceneObject>& objects, const glm::vec3& listenerPos, float& outBlend) const;
    void applyReverbSettings(const ReverbSettings& target, float blend);
    void shutdownReverbGraph();
    void initEnvironmentReverb(ma_uint32 channels, ma_uint32 sampleRate);
    static float envZoneWeightAt(const EnvZoneInfo& zone, const glm::vec3& position, bool* outInside);
    void updateEnvironmentReverb(const std::vector<SceneObject>& objects, const glm::vec3& listenerPos);
    bool computeReverbSendGains(const SceneObject& obj, float* outGains) const;
    float computeReverbSendCompensation(const SceneObject& obj) const;
    bool ensureSendNode(ReverbSendNode& node, bool& ready, ma_node* upstream, const float* initialGains);
    void updateSourceReverbSend(const SceneObject& obj, ActiveSound& snd);
    ma_node* sourceChainTarget(ActiveSound& snd);
    ma_node* masterBusInputNode() const;
    void initGlobalFXNode(ma_uint32 channels, ma_uint32 sampleRate);
    void updateGlobalFXFromObjects(const std::vector<SceneObject>& objects);
    void updateSourceFX(const SceneObject& obj, ActiveSound& snd);
    void destroySourceFX(ActiveSound& snd);
    void teardownSound(ActiveSound& snd);
};
