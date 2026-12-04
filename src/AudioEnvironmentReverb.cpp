#include "AudioEnvironmentReverb.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#if defined(__SSE__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 1)
#include <xmmintrin.h>
#define MODU_ENVREVERB_HAS_MXCSR 1
#else
#define MODU_ENVREVERB_HAS_MXCSR 0
#endif

using namespace EnvReverb;

namespace {

constexpr float kTwoPi = 6.28318530717958647692f;
constexpr float kLn1000 = 6.90775527898213705205f;   // ln(10^3): RT60 is a 60 dB (= x1000) amplitude drop
constexpr uint32_t kSubBlock = 32;                    // parameter-smoothing granularity (frames)

// Buffer sizing (milliseconds). Every delay line is allocated once in configure().
constexpr float kMaxPreDelayMs = ReverbEnvironmentLimits::kPreDelayMax;
constexpr float kMaxEarlySpanMs = 100.0f;
constexpr float kMaxLineBaseMs = 110.0f;
constexpr float kLineRatioMax = 1.95f;
constexpr float kMaxModulationMs = 0.35f;

// Mutually incommensurate FDN line ratios spread over roughly an octave. Lengths are snapped
// to primes in BuildTargets, so no two lines share a common period (avoids metallic modes).
constexpr float kLineRatio[kLineCount] = { 1.000f, 1.127f, 1.253f, 1.381f, 1.511f, 1.637f, 1.789f, 1.950f };
// Slow, unrelated LFO rates (Hz) that gently detune each line so resonances never settle.
constexpr float kLfoRate[kLineCount] = { 0.11f, 0.17f, 0.23f, 0.29f, 0.37f, 0.43f, 0.53f, 0.61f };
// Input diffuser lengths (ms): short, mutually prime-ish, below the echo-perception threshold.
constexpr float kDiffuserMs[kDiffuserCount] = { 1.31f, 2.13f, 3.47f, 5.21f };

// Rows of the 8x8 Sylvester-Hadamard matrix used as injection / output vectors. Orthogonal
// rows give decorrelated left/right outputs from the same network.
constexpr float kInjectSign[kLineCount]  = { +1, +1, +1, +1, -1, -1, -1, -1 };
constexpr float kOutLSign[kLineCount]    = { +1, -1, +1, -1, +1, -1, +1, -1 };
constexpr float kOutRSign[kLineCount]    = { +1, +1, -1, -1, +1, +1, -1, -1 };
const float kInvSqrt8 = 0.35355339059327376220f;

// Late-reverb energy calibration. With injection/output vectors of unit norm and an
// orthogonal feedback matrix, total impulse-response energy is ~ kLateCal^2 / (1 - g^2).
// Scaling the late output by kLateCal * sqrt(1 - g^2) makes the wet level independent of
// decay time and room size (measured by the offline harness: tools/reverb_harness).
// Measured: with kLateCal = 1 the late impulse-response energy sits at -9.5 dB (+-0.4 dB over
// room size 1..100 m x decay 0.1..30 s), so 10^(9.5/20) puts late reverb at 0 dB energy.
constexpr float kLateCal = 2.985f;

// Smoothing time constants (seconds).
constexpr float kTauGain = 0.030f;
constexpr float kTauTone = 0.060f;
constexpr float kTauDecay = 0.120f;
constexpr float kTauDelay = 0.250f;
// Max rate a delay may change per sample while gliding (pitch deviation ~5 %), so dragging
// Room Size warbles gently instead of zipping.
constexpr float kMaxDelaySlew = 0.05f;

uint32_t NextPow2(uint32_t v) {
    uint32_t p = 1;
    while (p < v && p < (1u << 30)) p <<= 1;
    return p;
}

bool IsPrime(int n) {
    if (n < 2) return false;
    if (n % 2 == 0) return n == 2;
    for (int d = 3; d * d <= n; d += 2) {
        if (n % d == 0) return false;
    }
    return true;
}

int NearestPrime(int n) {
    if (n <= 2) return 2;
    for (int off = 0; off < 512; ++off) {
        if (IsPrime(n + off)) return n + off;
        if (n - off > 2 && IsPrime(n - off)) return n - off;
    }
    return n;
}

float DbToGain(float db) { return std::pow(10.0f, db / 20.0f); }

float Smooth(float current, float target, float coeff) { return current + (target - current) * coeff; }

// Deterministic pseudo-random tap table shared by every slot (identical settings -> identical
// sound on every run and platform).
struct EarlyTapTable {
    float position[kEarlyTapCount];   // 0..1 of the early span
    float weight[kEarlyTapCount];     // 0.6..1 random amplitude spread
    float sign[kEarlyTapCount];
    float pan[kEarlyTapCount];        // -1..1
    EarlyTapTable() {
        uint32_t state = 0x9E3779B9u;
        auto next = [&state]() {
            state ^= state << 13; state ^= state >> 17; state ^= state << 5;
            return static_cast<float>(state & 0xFFFFFF) / static_cast<float>(0x1000000);
        };
        for (int i = 0; i < kEarlyTapCount; ++i) {
            // Stratified over the span so every density setting covers the whole span.
            const float stratum = (static_cast<float>(i) + 0.15f + 0.7f * next()) / static_cast<float>(kEarlyTapCount);
            position[i] = stratum;
            weight[i] = 0.6f + 0.4f * next();
            sign[i] = next() < 0.5f ? -1.0f : 1.0f;
            pan[i] = (i % 2 == 0 ? -1.0f : 1.0f) * (0.25f + 0.75f * next());
        }
        // Interleave the order taps are switched on by density so low densities still span
        // early and late reflections instead of only the first few milliseconds.
        static const int kOrder[kEarlyTapCount] = { 0, 12, 6, 18, 3, 15, 9, 21, 1, 13, 7, 19, 4, 16, 10, 22, 2, 14, 8, 20, 5, 17, 11, 23 };
        float p[kEarlyTapCount], w[kEarlyTapCount], s[kEarlyTapCount], pn[kEarlyTapCount];
        for (int i = 0; i < kEarlyTapCount; ++i) {
            p[i] = position[kOrder[i]]; w[i] = weight[kOrder[i]]; s[i] = sign[kOrder[i]]; pn[i] = pan[kOrder[i]];
        }
        std::memcpy(position, p, sizeof(p)); std::memcpy(weight, w, sizeof(w));
        std::memcpy(sign, s, sizeof(s)); std::memcpy(pan, pn, sizeof(pn));
    }
};

const EarlyTapTable& GetEarlyTapTable() {
    static const EarlyTapTable table;
    return table;
}

struct DelayLine {
    std::vector<float> data;
    uint32_t mask = 0;
    void allocate(uint32_t minLength) {
        const uint32_t size = NextPow2(std::max<uint32_t>(minLength, 16));
        data.assign(size, 0.0f);
        mask = size - 1;
    }
    void clear() { std::fill(data.begin(), data.end(), 0.0f); }
    // Linear-interpolated read `delay` samples behind write index `writePos`.
    inline float read(uint32_t writePos, float delay) const {
        const float clamped = std::min(std::max(delay, 1.0f), static_cast<float>(mask - 2));
        const uint32_t whole = static_cast<uint32_t>(clamped);
        const float frac = clamped - static_cast<float>(whole);
        const float a = data[(writePos - whole) & mask];
        const float b = data[(writePos - whole - 1) & mask];
        return a + (b - a) * frac;
    }
    // First-order allpass-interpolated read (unity magnitude at every frequency), used inside
    // the feedback loop where linear interpolation would act as a per-pass low-pass and
    // shorten / darken the decay. The fractional part is kept in [0.5, 1.5) so the allpass
    // coefficient stays in (-0.2, 0.34] and never rings near Nyquist.
    inline float readAllpass(uint32_t writePos, float delay, float& state) const {
        const float clamped = std::min(std::max(delay, 2.0f), static_cast<float>(mask - 3));
        const uint32_t whole = static_cast<uint32_t>(clamped - 0.5f);
        const float frac = clamped - static_cast<float>(whole);          // 0.5 .. 1.5
        const float coeff = (1.0f - frac) / (1.0f + frac);
        const float a = data[(writePos - whole) & mask];
        const float b = data[(writePos - whole - 1) & mask];
        const float y = coeff * a + b - coeff * state;
        state = y;
        return y;
    }
};

} // namespace

// ---------------------------------------------------------------------------------------------

struct EnvironmentReverbBank::Slot {
    // Cross-thread state.
    EnvReverbTripleBuffer<EnvironmentReverbTargets> targetsBuffer;
    std::atomic<bool> active{false};
    std::atomic<bool> snapRequested{false};
    std::atomic<bool> resetRequested{false};
    std::atomic<float> outputGainTarget{0.0f};
    std::atomic<float> level{0.0f};

    int index = 0;

    // Audio-thread state.
    EnvironmentReverbTargets target;
    EnvironmentReverbTargets current;
    bool wasActive = false;
    float outputGain = 0.0f;
    float lateNorm = 0.0f;
    float lineGain[kLineCount] = {};
    float lowShelf[kLineCount] = {};   // DC gain of the low shelf (<= 1)
    float highShelf[kLineCount] = {};  // Nyquist gain of the high shelf (<= 1)
    float lowState[kLineCount] = {};
    float highState[kLineCount] = {};
    float lfoPhase[kLineCount] = {};
    float interpState[kLineCount] = {};
    float lineDelayNow[kLineCount] = {};   // includes modulation
    float preDelayNow = 0.0f;
    float lateOffsetNow = 0.0f;
    float earlyTimeNow[kEarlyTapCount] = {};
    float dcX = 0.0f, dcY = 0.0f;
    float peakHold = 0.0f;
    uint32_t silentFrames = 0;
    bool sleeping = false;

    DelayLine pre;
    DelayLine lines[kLineCount];
    std::vector<float> diffuser[kDiffuserCount];
    uint32_t diffuserPos[kDiffuserCount] = {};
    uint32_t prePos = 0;
    uint32_t linePos = 0;

    void clearAudio() {
        pre.clear();
        for (auto& line : lines) line.clear();
        for (auto& d : diffuser) std::fill(d.begin(), d.end(), 0.0f);
        std::fill(std::begin(lowState), std::end(lowState), 0.0f);
        std::fill(std::begin(highState), std::end(highState), 0.0f);
        std::fill(std::begin(interpState), std::end(interpState), 0.0f);
        dcX = dcY = 0.0f;
        peakHold = 0.0f;
        silentFrames = 0;
    }
};

EnvironmentReverbBank::EnvironmentReverbBank() = default;
EnvironmentReverbBank::~EnvironmentReverbBank() = default;

bool EnvironmentReverbBank::configure(int sampleRate, int outputChannels) {
    if (sampleRate <= 0 || outputChannels <= 0) return false;
    sampleRate_ = sampleRate;
    outputChannels_ = outputChannels;
    const float fs = static_cast<float>(sampleRate);
    const uint32_t preLength = static_cast<uint32_t>((kMaxPreDelayMs + kMaxEarlySpanMs + kMaxModulationMs) * 0.001f * fs) + 16;
    const uint32_t lineLength = static_cast<uint32_t>((kMaxLineBaseMs * kLineRatioMax + kMaxModulationMs * 2.0f) * 0.001f * fs) + 64;

    slots_.clear();
    for (int s = 0; s < kSlotCount; ++s) {
        auto slot = std::make_unique<Slot>();
        slot->index = s;
        slot->pre.allocate(preLength);
        for (auto& line : slot->lines) line.allocate(lineLength);
        for (int d = 0; d < kDiffuserCount; ++d) {
            const uint32_t len = std::max<uint32_t>(2, static_cast<uint32_t>(kDiffuserMs[d] * 0.001f * fs));
            slot->diffuser[d].assign(len, 0.0f);
        }
        for (int i = 0; i < kLineCount; ++i) {
            slot->lfoPhase[i] = kTwoPi * static_cast<float>(i) / static_cast<float>(kLineCount);
        }
        const EnvironmentReverbTargets defaults = BuildTargets(ReverbEnvironmentSettings{}, fs);
        slot->target = defaults;
        slot->current = defaults;
        slots_.push_back(std::move(slot));
    }
    // miniaudio hands nodes at most its node cache (480 frames by default) per call, but the
    // scratch is sized generously and process() also chunks, so no size can overflow it.
    maxFrames_ = 4096;
    scratchL_.assign(maxFrames_, 0.0f);
    scratchR_.assign(maxFrames_, 0.0f);
    return true;
}

EnvironmentReverbTargets EnvironmentReverbBank::BuildTargets(const ReverbEnvironmentSettings& raw, float fs) {
    const ReverbEnvironmentSettings s = SanitizeReverbEnvironmentSettings(raw);
    EnvironmentReverbTargets t;
    const float msToSamples = fs * 0.001f;
    const float nyquistSafe = fs * 0.45f;

    // Space: reflections and the delay network scale with room size; decay time does not.
    const float earlySpanMs = std::min(std::max(3.0f * s.roomSize, 4.0f), kMaxEarlySpanMs);
    // Tap targets are whole samples: at rest they read without interpolation (no HF loss);
    // only while gliding between settings do they pass through fractional positions.
    t.preDelay = std::round(s.preDelayMs * msToSamples);
    t.lateOffset = std::round(0.55f * earlySpanMs * msToSamples);
    const float baseMs = std::min(std::max(6.0f + 1.5f * s.roomSize, 8.0f), kMaxLineBaseMs);
    for (int i = 0; i < kLineCount; ++i) {
        const int samples = static_cast<int>(std::lround(baseMs * kLineRatio[i] * msToSamples));
        t.lineDelay[i] = static_cast<float>(NearestPrime(std::max(samples, 3)));
    }

    // Decay: damping shortens only the low / high bands relative to mid (never lengthens them),
    // which keeps every line's loop gain <= the mid gain < 1, i.e. unconditionally stable.
    t.t60Mid = s.decayTime;
    t.t60High = std::max(0.05f, s.decayTime * (1.0f - 0.85f * s.hfDamping * 0.01f));
    t.t60Low = std::max(0.05f, s.decayTime * (1.0f - 0.85f * s.lfDamping * 0.01f));
    t.highPole = std::exp(-kTwoPi * std::min(s.hfCrossoverHz, nyquistSafe) / fs);
    t.lowPole = std::exp(-kTwoPi * std::min(s.lfCrossoverHz, nyquistSafe) / fs);
    t.diffuserGain = 0.10f + 0.60f * (s.diffusion * 0.01f);

    // Early reflections: density switches taps on, gains decay over the span, random sign and
    // constant-power pan per tap; normalised to unit energy so density never changes loudness.
    const float wet = DbToGain(s.wetLevelDb);
    const float reflections = DbToGain(s.reflectionsLevelDb);
    const EarlyTapTable& table = GetEarlyTapTable();
    const int activeTaps = std::min(kEarlyTapCount, std::max(4, static_cast<int>(std::lround(4.0f + 20.0f * s.reflectionDensity * 0.01f))));
    float energy = 0.0f;
    float gl[kEarlyTapCount] = {}, gr[kEarlyTapCount] = {};
    for (int i = 0; i < kEarlyTapCount; ++i) {
        t.earlyTime[i] = std::max(1.0f, std::round(table.position[i] * earlySpanMs * msToSamples));
        if (i >= activeTaps) continue;
        const float amplitude = table.weight[i] * (1.0f - 0.7f * table.position[i]) * table.sign[i];
        const float theta = 0.78539816f * (1.0f + table.pan[i]);   // 0..pi/2
        gl[i] = amplitude * std::cos(theta);
        gr[i] = amplitude * std::sin(theta);
        energy += gl[i] * gl[i] + gr[i] * gr[i];
    }
    const float earlyNorm = energy > 0.0f ? std::sqrt(2.0f / energy) : 0.0f;   // ~unit energy per channel
    for (int i = 0; i < kEarlyTapCount; ++i) {
        t.earlyGainL[i] = gl[i] * earlyNorm * wet * reflections;
        t.earlyGainR[i] = gr[i] * earlyNorm * wet * reflections;
    }

    t.lateGain = wet * DbToGain(s.lateLevelDb);
    t.width = s.stereoWidth * 0.01f;
    t.modDepth = fs * 0.001f * (0.12f + 0.13f * std::min(s.roomSize / 30.0f, 1.0f));
    return t;
}

void EnvironmentReverbBank::activateSlot(int slot, const ReverbEnvironmentSettings& settings) {
    if (slot < 0 || slot >= static_cast<int>(slots_.size())) return;
    Slot& s = *slots_[slot];
    s.targetsBuffer.writeBuffer() = BuildTargets(settings, static_cast<float>(sampleRate_));
    s.targetsBuffer.publish();
    s.outputGainTarget.store(0.0f, std::memory_order_relaxed);
    s.resetRequested.store(true, std::memory_order_relaxed);
    s.snapRequested.store(true, std::memory_order_relaxed);
    s.active.store(true, std::memory_order_release);
}

void EnvironmentReverbBank::setSlotSettings(int slot, const ReverbEnvironmentSettings& settings) {
    if (slot < 0 || slot >= static_cast<int>(slots_.size())) return;
    Slot& s = *slots_[slot];
    s.targetsBuffer.writeBuffer() = BuildTargets(settings, static_cast<float>(sampleRate_));
    s.targetsBuffer.publish();
}

void EnvironmentReverbBank::setSlotOutputGain(int slot, float gain) {
    if (slot < 0 || slot >= static_cast<int>(slots_.size())) return;
    if (!std::isfinite(gain)) gain = 0.0f;
    slots_[slot]->outputGainTarget.store(std::min(std::max(gain, 0.0f), 1.0f), std::memory_order_relaxed);
}

void EnvironmentReverbBank::deactivateSlot(int slot) {
    if (slot < 0 || slot >= static_cast<int>(slots_.size())) return;
    slots_[slot]->outputGainTarget.store(0.0f, std::memory_order_relaxed);
    slots_[slot]->active.store(false, std::memory_order_release);
}

float EnvironmentReverbBank::slotLevel(int slot) const {
    if (slot < 0 || slot >= static_cast<int>(slots_.size())) return 0.0f;
    return slots_[slot]->level.load(std::memory_order_relaxed);
}

bool EnvironmentReverbBank::slotActive(int slot) const {
    if (slot < 0 || slot >= static_cast<int>(slots_.size())) return false;
    return slots_[slot]->active.load(std::memory_order_acquire);
}

void EnvironmentReverbBank::process(const float* input, float* output, uint32_t frameCount) {
    const uint32_t channels = static_cast<uint32_t>(std::max(outputChannels_, 1));
    if (!output) return;
    std::memset(output, 0, sizeof(float) * frameCount * channels);
    if (slots_.empty() || sampleRate_ <= 0) return;

#if MODU_ENVREVERB_HAS_MXCSR
    // Flush denormals to zero while the recursive filters ring down (restored on exit).
    const unsigned int savedCsr = _mm_getcsr();
    _mm_setcsr(savedCsr | 0x8040u);
#endif

    uint32_t offset = 0;
    while (offset < frameCount) {
        const uint32_t chunk = std::min(frameCount - offset, maxFrames_);
        std::fill(scratchL_.begin(), scratchL_.begin() + chunk, 0.0f);
        std::fill(scratchR_.begin(), scratchR_.begin() + chunk, 0.0f);
        const float* chunkInput = input ? input + static_cast<size_t>(offset) * kSlotCount : nullptr;
        for (auto& slot : slots_) {
            renderSlot(*slot, chunkInput, chunk);
        }
        // Safety soft-knee limiter: transparent below 0.9, never exceeds 1.0.
        auto safe = [](float v) {
            const float a = std::fabs(v);
            if (a <= 0.9f) return v;
            const float limited = 0.9f + 0.1f * std::tanh((a - 0.9f) * 10.0f);
            return v < 0.0f ? -limited : limited;
        };
        float* out = output + static_cast<size_t>(offset) * channels;
        if (channels == 1) {
            for (uint32_t f = 0; f < chunk; ++f) out[f] = safe(0.5f * (scratchL_[f] + scratchR_[f]));
        } else {
            for (uint32_t f = 0; f < chunk; ++f) {
                out[f * channels + 0] = safe(scratchL_[f]);
                out[f * channels + 1] = safe(scratchR_[f]);
            }
        }
        offset += chunk;
    }

#if MODU_ENVREVERB_HAS_MXCSR
    _mm_setcsr(savedCsr);
#endif
}

void EnvironmentReverbBank::renderSlot(Slot& s, const float* input, uint32_t frameCount) {
    const bool active = s.active.load(std::memory_order_acquire);
    if (!active) {
        if (s.wasActive) {
            s.wasActive = false;
            s.outputGain = 0.0f;
            s.level.store(0.0f, std::memory_order_relaxed);
        }
        return;
    }
    s.wasActive = true;

    if (s.resetRequested.exchange(false, std::memory_order_acq_rel)) {
        s.clearAudio();
        s.outputGain = 0.0f;
        s.sleeping = false;
    }
    const bool snap = s.snapRequested.exchange(false, std::memory_order_acq_rel);
    if (s.targetsBuffer.update() || snap) {
        s.target = s.targetsBuffer.read();
    }
    if (snap) {
        s.current = s.target;
        for (int i = 0; i < kLineCount; ++i) s.lineDelayNow[i] = s.target.lineDelay[i];
        s.preDelayNow = s.target.preDelay;
        s.lateOffsetNow = s.target.lateOffset;
        std::copy(std::begin(s.target.earlyTime), std::end(s.target.earlyTime), std::begin(s.earlyTimeNow));
    }

    const float outTarget = s.outputGainTarget.load(std::memory_order_relaxed);
    float inputPeak = 0.0f;
    const int channelIndex = s.index;   // this slot's channel in the interleaved send bus
    if (input) {
        for (uint32_t f = 0; f < frameCount; ++f) {
            inputPeak = std::max(inputPeak, std::fabs(input[f * kSlotCount + channelIndex]));
        }
    }

    // Asleep: the tail has died and nothing is being sent. Skip all DSP until input returns.
    if (s.sleeping) {
        if (inputPeak < 1e-9f) {
            s.outputGain = outTarget;
            return;
        }
        s.sleeping = false;
        s.silentFrames = 0;
    }

    const float fs = static_cast<float>(sampleRate_);
    float blockPeak = 0.0f;
    float nanGuard = 0.0f;
    bool invalid = false;

    for (uint32_t base = 0; base < frameCount; base += kSubBlock) {
        const uint32_t n = std::min(kSubBlock, frameCount - base);
        const float dt = static_cast<float>(n) / fs;
        const float aGain = 1.0f - std::exp(-dt / kTauGain);
        const float aTone = 1.0f - std::exp(-dt / kTauTone);
        const float aDecay = 1.0f - std::exp(-dt / kTauDecay);
        const float aDelay = 1.0f - std::exp(-dt / kTauDelay);
        const float maxStep = kMaxDelaySlew * static_cast<float>(n);

        EnvironmentReverbTargets& c = s.current;
        const EnvironmentReverbTargets& t = s.target;
        c.t60Mid = Smooth(c.t60Mid, t.t60Mid, aDecay);
        c.t60Low = Smooth(c.t60Low, t.t60Low, aDecay);
        c.t60High = Smooth(c.t60High, t.t60High, aDecay);
        c.lowPole = Smooth(c.lowPole, t.lowPole, aTone);
        c.highPole = Smooth(c.highPole, t.highPole, aTone);
        c.diffuserGain = Smooth(c.diffuserGain, t.diffuserGain, aTone);
        c.lateGain = Smooth(c.lateGain, t.lateGain, aGain);
        c.width = Smooth(c.width, t.width, aGain);
        c.modDepth = Smooth(c.modDepth, t.modDepth, aDelay);
        for (int i = 0; i < kEarlyTapCount; ++i) {
            c.earlyGainL[i] = Smooth(c.earlyGainL[i], t.earlyGainL[i], aGain);
            c.earlyGainR[i] = Smooth(c.earlyGainR[i], t.earlyGainR[i], aGain);
        }
        auto glide = [aDelay, maxStep](float cur, float tgt) {
            const float step = (tgt - cur) * aDelay;
            return cur + std::min(std::max(step, -maxStep), maxStep);
        };

        // Delay targets at the end of this sub-block; positions ramp per sample to avoid steps.
        const float preStart = s.preDelayNow;
        const float lateStart = s.lateOffsetNow;
        c.preDelay = glide(c.preDelay, t.preDelay);
        c.lateOffset = glide(c.lateOffset, t.lateOffset);
        const float preEnd = c.preDelay;
        const float lateEnd = c.lateOffset;
        float earlyStart[kEarlyTapCount], earlyEnd[kEarlyTapCount];
        for (int i = 0; i < kEarlyTapCount; ++i) {
            earlyStart[i] = s.earlyTimeNow[i];
            c.earlyTime[i] = glide(c.earlyTime[i], t.earlyTime[i]);
            earlyEnd[i] = c.earlyTime[i];
        }
        float lineStart[kLineCount], lineEnd[kLineCount];
        float meanG2 = 0.0f;
        for (int i = 0; i < kLineCount; ++i) {
            c.lineDelay[i] = glide(c.lineDelay[i], t.lineDelay[i]);
            s.lfoPhase[i] += kTwoPi * kLfoRate[i] * dt;
            if (s.lfoPhase[i] > kTwoPi) s.lfoPhase[i] -= kTwoPi;
            lineStart[i] = s.lineDelayNow[i];
            lineEnd[i] = c.lineDelay[i] + c.modDepth * std::sin(s.lfoPhase[i]);

            // Per-line loop gains for this sub-block, from its (unmodulated) length.
            const float seconds = c.lineDelay[i] / fs;
            const float gMid = std::exp(-kLn1000 * seconds / std::max(c.t60Mid, 0.05f));
            const float lowExtra = std::max(0.0f, 1.0f / std::max(c.t60Low, 0.05f) - 1.0f / std::max(c.t60Mid, 0.05f));
            const float highExtra = std::max(0.0f, 1.0f / std::max(c.t60High, 0.05f) - 1.0f / std::max(c.t60Mid, 0.05f));
            s.lineGain[i] = gMid;
            s.lowShelf[i] = std::exp(-kLn1000 * seconds * lowExtra);
            s.highShelf[i] = std::exp(-kLn1000 * seconds * highExtra);
            meanG2 += gMid * gMid;
        }
        meanG2 /= static_cast<float>(kLineCount);
        // Energy normalisation: IR energy ~ 1 / (1 - g^2) -> scale amplitude by sqrt(1 - g^2).
        const float targetNorm = kLateCal * std::sqrt(std::max(1.0f - meanG2, 1e-6f));
        s.lateNorm = s.lateNorm <= 0.0f ? targetNorm : Smooth(s.lateNorm, targetNorm, aDecay);

        const float outStart = s.outputGain;
        s.outputGain = Smooth(s.outputGain, outTarget, aGain);
        if (std::fabs(s.outputGain - outTarget) < 1e-5f) s.outputGain = outTarget;
        const float outEnd = s.outputGain;

        const float lowPole = c.lowPole, highPole = c.highPole;
        const float apGain = c.diffuserGain;
        const float lateGain = c.lateGain * s.lateNorm;
        const float width = c.width;
        const float invN = 1.0f / static_cast<float>(n);

        for (uint32_t k = 0; k < n; ++k) {
            const uint32_t f = base + k;
            const float u = static_cast<float>(k + 1) * invN;
            float x = input ? input[f * kSlotCount + channelIndex] : 0.0f;
            if (!std::isfinite(x)) x = 0.0f;   // one bad sample upstream must not poison the tail
            // DC blocker (~5 Hz) so offsets never accumulate in the feedback network.
            const float dc = x - s.dcX + 0.9993f * s.dcY;
            s.dcX = x;
            s.dcY = dc;
            x = dc;

            s.prePos = (s.prePos + 1) & s.pre.mask;
            s.pre.data[s.prePos] = x;
            const float preDelay = preStart + (preEnd - preStart) * u;

            // Early reflections.
            float earlyL = 0.0f, earlyR = 0.0f;
            for (int i = 0; i < kEarlyTapCount; ++i) {
                const float gL = c.earlyGainL[i], gR = c.earlyGainR[i];
                if (gL == 0.0f && gR == 0.0f) continue;
                const float when = preDelay + earlyStart[i] + (earlyEnd[i] - earlyStart[i]) * u;
                const float tap = s.pre.read(s.prePos, when);
                earlyL += gL * tap;
                earlyR += gR * tap;
            }

            // Late reverb input: taken after the bulk of the early field, then diffused.
            float late = s.pre.read(s.prePos, preDelay + lateStart + (lateEnd - lateStart) * u);
            for (int d = 0; d < kDiffuserCount; ++d) {
                std::vector<float>& buf = s.diffuser[d];
                uint32_t& pos = s.diffuserPos[d];
                const float delayed = buf[pos];
                const float w = late - apGain * delayed;
                buf[pos] = w;
                late = delayed + apGain * w;
                if (++pos >= buf.size()) pos = 0;
            }

            // FDN: read, damp, mix (Hadamard), write back with the new input.
            s.linePos = (s.linePos + 1) & s.lines[0].mask;
            float v[kLineCount];
            float lateL = 0.0f, lateR = 0.0f;
            for (int i = 0; i < kLineCount; ++i) {
                const float delay = lineStart[i] + (lineEnd[i] - lineStart[i]) * u;
                const float o = s.lines[i].readAllpass(s.linePos, delay, s.interpState[i]);
                lateL += kOutLSign[i] * o;
                lateR += kOutRSign[i] * o;
                // Low shelf (DC gain lowShelf, HF gain 1) then high shelf (DC gain 1,
                // Nyquist gain highShelf): both one-pole, magnitude <= 1 everywhere.
                s.lowState[i] = (1.0f - lowPole) * o + lowPole * s.lowState[i];
                float y = o + (s.lowShelf[i] - 1.0f) * s.lowState[i];
                s.highState[i] = (1.0f - highPole) * y + highPole * s.highState[i];
                y = s.highShelf[i] * y + (1.0f - s.highShelf[i]) * s.highState[i];
                v[i] = y * s.lineGain[i];
            }
            // Fast Walsh-Hadamard transform (orthogonal after the 1/sqrt(8) scale).
            for (int h = 1; h < kLineCount; h <<= 1) {
                for (int i = 0; i < kLineCount; i += h << 1) {
                    for (int j = i; j < i + h; ++j) {
                        const float a = v[j], b = v[j + h];
                        v[j] = a + b;
                        v[j + h] = a - b;
                    }
                }
            }
            const float inject = late * kInvSqrt8;
            for (int i = 0; i < kLineCount; ++i) {
                s.lines[i].data[s.linePos] = v[i] * kInvSqrt8 + kInjectSign[i] * inject;
            }

            float left = earlyL + lateL * kInvSqrt8 * lateGain;
            float right = earlyR + lateR * kInvSqrt8 * lateGain;
            const float mid = 0.5f * (left + right);
            const float side = 0.5f * (left - right) * width;
            left = mid + side;
            right = mid - side;

            blockPeak = std::max(blockPeak, std::max(std::fabs(left), std::fabs(right)));
            nanGuard += left * left + right * right;   // NaN/Inf propagate through the sum
            const float og = outStart + (outEnd - outStart) * u;
            scratchL_[f] += left * og;
            scratchR_[f] += right * og;
        }

        for (int i = 0; i < kLineCount; ++i) s.lineDelayNow[i] = lineEnd[i];
        s.preDelayNow = preEnd;
        s.lateOffsetNow = lateEnd;
        for (int i = 0; i < kEarlyTapCount; ++i) s.earlyTimeNow[i] = earlyEnd[i];
    }

    if (!std::isfinite(blockPeak) || !std::isfinite(nanGuard)) invalid = true;
    if (invalid) {
        // Never let a bad value ring forever: wipe the slot and drop this block's output.
        s.clearAudio();
        std::fill(scratchL_.begin(), scratchL_.begin() + frameCount, 0.0f);
        std::fill(scratchR_.begin(), scratchR_.begin() + frameCount, 0.0f);
        blockPeak = 0.0f;
    }

    s.peakHold = std::max(blockPeak, s.peakHold * 0.9f);
    s.level.store(s.peakHold, std::memory_order_relaxed);

    if (inputPeak < 1e-9f && blockPeak < 1e-7f) {
        s.silentFrames += frameCount;
        if (s.silentFrames > static_cast<uint32_t>(sampleRate_ / 4)) {
            s.sleeping = true;
        }
    } else {
        s.silentFrames = 0;
    }
}

// ---- miniaudio nodes ------------------------------------------------------------------------

namespace {

void ReverbSendProcess(ma_node* pNode, const float** ppFramesIn, ma_uint32* pFrameCountIn,
                       float** ppFramesOut, ma_uint32* pFrameCountOut) {
    (void)pFrameCountIn;
    auto* node = reinterpret_cast<ReverbSendNode*>(pNode);
    if (!node || !ppFramesIn || !ppFramesOut) return;
    const float* in = ppFramesIn[0];
    float* dry = ppFramesOut[0];
    float* send = ppFramesOut[1];
    const ma_uint32 frames = *pFrameCountOut;
    const ma_uint32 channels = node->inputChannels;
    if (!in || !dry) return;
    std::memcpy(dry, in, sizeof(float) * frames * channels);
    if (!send) return;

    float start[kSlotCount], end[kSlotCount];
    bool any = false;
    for (int s = 0; s < kSlotCount; ++s) {
        start[s] = node->currentGain[s];
        end[s] = node->targetGain[s].load(std::memory_order_relaxed);
        node->currentGain[s] = end[s];
        any = any || start[s] != 0.0f || end[s] != 0.0f;
    }
    if (!any || frames == 0) {
        std::memset(send, 0, sizeof(float) * frames * kSlotCount);
        return;
    }
    const float fold = channels > 0 ? 1.0f / static_cast<float>(channels) : 0.0f;
    const float invFrames = 1.0f / static_cast<float>(frames);
    for (ma_uint32 f = 0; f < frames; ++f) {
        float mono = 0.0f;
        for (ma_uint32 c = 0; c < channels; ++c) mono += in[f * channels + c];
        mono *= fold;
        const float u = static_cast<float>(f + 1) * invFrames;
        for (int s = 0; s < kSlotCount; ++s) {
            send[f * kSlotCount + s] = mono * (start[s] + (end[s] - start[s]) * u);
        }
    }
}

ma_node_vtable g_reverbSendVTable = {
    ReverbSendProcess,
    nullptr,
    1,
    2,
    0
};

void EnvironmentBankProcess(ma_node* pNode, const float** ppFramesIn, ma_uint32* pFrameCountIn,
                            float** ppFramesOut, ma_uint32* pFrameCountOut) {
    (void)pFrameCountIn;
    auto* node = reinterpret_cast<EnvironmentReverbBankNode*>(pNode);
    if (!node || !ppFramesOut || !ppFramesOut[0]) return;
    const float* in = (ppFramesIn && ppFramesIn[0]) ? ppFramesIn[0] : nullptr;
    if (!node->bank) {
        std::memset(ppFramesOut[0], 0, sizeof(float) * (*pFrameCountOut) * ma_node_get_output_channels(pNode, 0));
        return;
    }
    node->bank->process(in, ppFramesOut[0], *pFrameCountOut);
}

ma_node_vtable g_environmentBankVTable = {
    EnvironmentBankProcess,
    nullptr,
    1,
    1,
    MA_NODE_FLAG_CONTINUOUS_PROCESSING | MA_NODE_FLAG_ALLOW_NULL_INPUT
};

} // namespace

ma_result ReverbSendNodeInit(ma_node_graph* graph, uint32_t channels, ReverbSendNode* node) {
    if (!graph || !node || channels == 0) return MA_INVALID_ARGS;
    node->inputChannels = channels;
    for (int s = 0; s < kSlotCount; ++s) {
        node->targetGain[s].store(0.0f, std::memory_order_relaxed);
        node->currentGain[s] = 0.0f;
    }
    const ma_uint32 inChannels[1] = { channels };
    const ma_uint32 outChannels[2] = { channels, static_cast<ma_uint32>(kSlotCount) };
    ma_node_config config = ma_node_config_init();
    config.vtable = &g_reverbSendVTable;
    config.pInputChannels = inChannels;
    config.pOutputChannels = outChannels;
    return ma_node_init(graph, &config, nullptr, reinterpret_cast<ma_node*>(node));
}

void ReverbSendNodeUninit(ReverbSendNode* node) {
    if (!node) return;
    ma_node_uninit(reinterpret_cast<ma_node*>(node), nullptr);
}

void ReverbSendNodeSetGains(ReverbSendNode* node, const float* gains) {
    if (!node || !gains) return;
    for (int s = 0; s < kSlotCount; ++s) {
        float g = gains[s];
        if (!std::isfinite(g)) g = 0.0f;
        node->targetGain[s].store(std::min(std::max(g, 0.0f), 4.0f), std::memory_order_relaxed);
    }
}

void ReverbSendNodeSnapGains(ReverbSendNode* node, const float* gains) {
    if (!node || !gains) return;
    ReverbSendNodeSetGains(node, gains);
    // Only valid before the node is attached to the graph (no audio-thread reader yet).
    for (int s = 0; s < kSlotCount; ++s) node->currentGain[s] = node->targetGain[s].load(std::memory_order_relaxed);
}

ma_result EnvironmentReverbBankNodeInit(ma_node_graph* graph, uint32_t outputChannels,
                                        EnvironmentReverbBank* bank, EnvironmentReverbBankNode* node) {
    if (!graph || !node || !bank || outputChannels == 0) return MA_INVALID_ARGS;
    node->bank = bank;
    const ma_uint32 inChannels[1] = { static_cast<ma_uint32>(kSlotCount) };
    const ma_uint32 outChannels[1] = { outputChannels };
    ma_node_config config = ma_node_config_init();
    config.vtable = &g_environmentBankVTable;
    config.pInputChannels = inChannels;
    config.pOutputChannels = outChannels;
    return ma_node_init(graph, &config, nullptr, reinterpret_cast<ma_node*>(node));
}

void EnvironmentReverbBankNodeUninit(EnvironmentReverbBankNode* node) {
    if (!node) return;
    ma_node_uninit(reinterpret_cast<ma_node*>(node), nullptr);
    node->bank = nullptr;
}
