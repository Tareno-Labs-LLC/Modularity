#pragma once
// Shared environmental reverb for non-legacy Reverb Zones.
//
// Signal flow (built by AudioSystem):
//
//   ma_sound -> [per-source AudioFX] -> ReverbSendNode --bus0 (dry, untouched)--> master group
//                                                    \--bus1 (mono send, kSlotCount ch)--> EnvironmentReverbBankNode
//   EnvironmentReverbBankNode (stereo, diffuse) -> master group
//
// Each source taps its already-spatialised output, folds it to mono and sends it into one
// channel per environment slot with its own (ramped) send gain. The bank runs one reverb per
// *active acoustic environment* (slot), not per source, and outputs decorrelated stereo, so the
// wet signal is diffuse and surrounds the listener while the dry path keeps its position,
// attenuation and pan. Tails survive the source: the bank keeps processing after senders go
// away (MA_NODE_FLAG_CONTINUOUS_PROCESSING) until the slot is silent.
//
// Threading: everything prefixed "main thread" is called from the engine thread; process()
// runs on the miniaudio thread and never allocates, locks or touches the filesystem.
// Parameters cross threads through a lock-free triple buffer and relaxed/acq-rel atomics.

#include "ReverbEnvironment.h"
#include "../include/ThirdParty/miniaudio.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>

namespace EnvReverb {
constexpr int kSlotCount = 4;        // simultaneously audible acoustic environments
constexpr int kLineCount = 8;        // FDN order (Hadamard 8x8)
constexpr int kEarlyTapCount = 24;   // early-reflection taps (density selects how many are live)
constexpr int kDiffuserCount = 4;    // series input allpass diffusers
}

// DSP targets derived from ReverbEnvironmentSettings for one slot. Built on the main thread,
// smoothed on the audio thread.
struct EnvironmentReverbTargets {
    float preDelay = 0.0f;                                  // samples
    float lateOffset = 0.0f;                                // samples after preDelay where late input is taken
    float lineDelay[EnvReverb::kLineCount] = {};            // samples
    float t60Mid = 1.0f, t60Low = 1.0f, t60High = 1.0f;     // seconds
    float lowPole = 0.0f, highPole = 0.0f;                  // one-pole crossover coefficients
    float diffuserGain = 0.5f;
    float earlyTime[EnvReverb::kEarlyTapCount] = {};        // samples after preDelay
    float earlyGainL[EnvReverb::kEarlyTapCount] = {};       // includes wet * reflections level
    float earlyGainR[EnvReverb::kEarlyTapCount] = {};
    float lateGain = 0.0f;                                  // wet * late level (FDN energy normalisation is applied live)
    float width = 1.0f;                                     // 0..1
    float modDepth = 0.0f;                                  // samples
};

// Single-producer / single-consumer lock-free triple buffer. The writer always publishes a
// complete value; the reader only ever sees complete values.
template <typename T>
class EnvReverbTripleBuffer {
public:
    T& writeBuffer() { return buffers_[back_]; }
    void publish() {
        const int previous = middle_.exchange(back_ | kDirty, std::memory_order_acq_rel);
        back_ = previous & kIndexMask;
    }
    // Returns true when a newer value was picked up.
    bool update() {
        if ((middle_.load(std::memory_order_acquire) & kDirty) == 0) return false;
        const int previous = middle_.exchange(front_, std::memory_order_acq_rel);
        front_ = previous & kIndexMask;
        return true;
    }
    const T& read() const { return buffers_[front_]; }

private:
    static constexpr int kDirty = 4;
    static constexpr int kIndexMask = 3;
    T buffers_[3]{};
    std::atomic<int> middle_{1};
    int back_ = 0;   // writer-owned
    int front_ = 2;  // reader-owned
};

class EnvironmentReverbBank {
public:
    EnvironmentReverbBank();
    ~EnvironmentReverbBank();
    EnvironmentReverbBank(const EnvironmentReverbBank&) = delete;
    EnvironmentReverbBank& operator=(const EnvironmentReverbBank&) = delete;

    // Main thread, before the bank's node is attached. Allocates every delay line once.
    bool configure(int sampleRate, int outputChannels);
    int sampleRate() const { return sampleRate_; }
    int outputChannels() const { return outputChannels_; }

    // Main thread. activateSlot() publishes settings and makes the slot jump straight to them
    // (no glide from whatever the slot was used for before) and clears stale audio.
    void activateSlot(int slot, const ReverbEnvironmentSettings& settings);
    void setSlotSettings(int slot, const ReverbEnvironmentSettings& settings);
    void setSlotOutputGain(int slot, float gain);      // ramped on the audio thread
    void deactivateSlot(int slot);                     // stops processing; buffers are kept
    // Recent peak of the slot's wet output before its output gain (linear). Used by the main
    // thread to decide when a released slot's tail has died away.
    float slotLevel(int slot) const;
    bool slotActive(int slot) const;

    // Audio thread. `input` holds kSlotCount interleaved mono send channels (may be null for
    // silence); `output` (outputChannels interleaved) is overwritten.
    void process(const float* input, float* output, uint32_t frameCount);

    static EnvironmentReverbTargets BuildTargets(const ReverbEnvironmentSettings& settings, float sampleRate);

private:
    struct Slot;
    void renderSlot(Slot& slot, const float* input, uint32_t frameCount);
    std::vector<std::unique_ptr<Slot>> slots_;
    std::vector<float> scratchL_, scratchR_;
    int sampleRate_ = 0;
    int outputChannels_ = 0;
    uint32_t maxFrames_ = 0;
};

// ---- miniaudio nodes ------------------------------------------------------------------------

// Per-source tap: bus 0 = input unchanged (dry), bus 1 = mono fold-down scaled by one ramped
// send gain per environment slot (EnvReverb::kSlotCount channels).
struct ReverbSendNode {
    ma_node_base base;  // must stay first: the struct is used as an ma_node*
    uint32_t inputChannels = 0;
    std::atomic<float> targetGain[EnvReverb::kSlotCount];
    float currentGain[EnvReverb::kSlotCount];
};
ma_result ReverbSendNodeInit(ma_node_graph* graph, uint32_t channels, ReverbSendNode* node);
void ReverbSendNodeUninit(ReverbSendNode* node);
void ReverbSendNodeSetGains(ReverbSendNode* node, const float* gains /* kSlotCount */);
// Starts the ramp from the given gains instead of zero (one-shots that begin at full send).
void ReverbSendNodeSnapGains(ReverbSendNode* node, const float* gains /* kSlotCount */);

struct EnvironmentReverbBankNode {
    ma_node_base base;  // must stay first
    EnvironmentReverbBank* bank = nullptr;
};
ma_result EnvironmentReverbBankNodeInit(ma_node_graph* graph, uint32_t outputChannels,
                                        EnvironmentReverbBank* bank, EnvironmentReverbBankNode* node);
void EnvironmentReverbBankNodeUninit(EnvironmentReverbBankNode* node);
