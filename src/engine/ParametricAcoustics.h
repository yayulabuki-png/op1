// Mathematical synthesis of measured acoustic events and microphone transfer paths.
// This module consumes only scalar measurements. It never stores or plays source PCM.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstddef>
#include <string>
#include <vector>

namespace fmvst {

constexpr int kAcousticEnvelopePoints = 24;
constexpr int kAcousticBands = 24;
constexpr int kAcousticModes = 12;

struct AcousticEventBand {
    float centerHz = 1000.0f;
    float gain = 0.0f;
    float decayT20Seconds = 0.12f;
    float pan = 0.0f;
};

struct AcousticEventMode {
    float frequencyHz = 1000.0f;
    float relativeAmplitude = 0.0f;
    float q = 8.0f;
    float pan = 0.0f;
};

struct AcousticEventModel {
    float masterGain = 0.1f;
    float onsetDelaySeconds = 0.0f;
    float durationSeconds = 0.25f;
    float decayT20Seconds = 0.12f;
    float envelopeTimes[kAcousticEnvelopePoints] {};
    float envelope[kAcousticEnvelopePoints] {};
    int envelopeCount = 0;
    AcousticEventBand bands[kAcousticBands] {};
    int bandCount = 0;
    AcousticEventMode modes[kAcousticModes] {};
    int modeCount = 0;
};

class ParametricTransientVoice {
    struct BandState {
        float b0 = 0.0f;
        float a1 = 0.0f;
        float a2 = 0.0f;
        float x2 = 0.0f;
        float y1 = 0.0f;
        float y2 = 0.0f;
        float gain = 0.0f;
        float panLeft = 0.70710678f;
        float panRight = 0.70710678f;
        float decayStep = 0.99f;
        std::uint32_t rng = 1u;
    };

    struct ModeState {
        float re = 0.0f;
        float im = 0.0f;
        float cr = 1.0f;
        float ci = 0.0f;
        float panLeft = 0.70710678f;
        float panRight = 0.70710678f;
    };

public:
    void prepare(double sampleRate) noexcept {
        sampleRate_ = std::isfinite(sampleRate) && sampleRate >= 8000.0 &&
                      sampleRate <= 384000.0 ? sampleRate : 48000.0;
        active_ = false;
        ageSamples_ = 0;
        startDelaySamples_ = 0;
        envelopeSegment_ = 0;
    }

    void trigger(const AcousticEventModel& model, float strength,
                 std::uint32_t seed) noexcept {
        model_ = model;
        bandCount_ = std::clamp(model.bandCount, 0, kAcousticBands);
        modeCount_ = std::clamp(model.modeCount, 0, kAcousticModes);
        model_.envelopeCount = std::clamp(
            model.envelopeCount, 0, kAcousticEnvelopePoints);
        float previousEnvelopeTime = -1.0f;
        for (int i = 0; i < model_.envelopeCount; ++i) {
            float& time = model_.envelopeTimes[i];
            float& value = model_.envelope[i];
            if (!std::isfinite(time) || time < 0.0f ||
                time <= previousEnvelopeTime || !std::isfinite(value)) {
                model_.envelopeCount = 0;
                break;
            }
            previousEnvelopeTime = time;
            value = std::clamp(value, 0.0f, 8.0f);
        }
        strength_ = std::isfinite(strength)
            ? std::clamp(strength, 0.0f, 2.0f) : 0.0f;
        ageSamples_ = 0;
        startDelaySamples_ = static_cast<int>(std::clamp(
            std::llround(std::clamp(
                std::isfinite(model.onsetDelaySeconds)
                    ? double(model.onsetDelaySeconds) : 0.0,
                0.0, 3.0) * sampleRate_),
            0ll, static_cast<long long>(sampleRate_ * 3.0)));
        envelopeSegment_ = 0;
        const float fallbackT20 = std::clamp(
            std::isfinite(model.decayT20Seconds) ? model.decayT20Seconds : 0.12f,
            0.01f, 8.0f);
        const float duration = std::clamp(
            std::isfinite(model.durationSeconds) ? model.durationSeconds : 0.25f,
            0.01f, 12.0f);
        const int maximumSeconds = static_cast<int>(std::ceil(
            std::max(double(duration), double(fallbackT20) * 3.0) *
            sampleRate_));
        remainingSamples_ = std::clamp(maximumSeconds, 1,
            static_cast<int>(sampleRate_ * 12.0));

        for (int i = 0; i < bandCount_; ++i) {
            auto& state = bands_[static_cast<size_t>(i)];
            const auto& band = model_.bands[i];
            const double frequency = std::clamp(
                std::isfinite(band.centerHz) ? double(band.centerHz) : 1000.0,
                25.0, sampleRate_ * 0.44);
            const double omega = 6.283185307179586 * frequency / sampleRate_;
            const double cosine = std::cos(omega);
            const double alpha = std::sin(omega) / 2.0; // Q = 1
            const double a0 = 1.0 + alpha;
            state.b0 = float(alpha / a0);
            state.a1 = float(-2.0 * cosine / a0);
            state.a2 = float((1.0 - alpha) / a0);
            state.x2 = state.y1 = state.y2 = 0.0f;
            state.gain = std::clamp(
                std::isfinite(band.gain) ? band.gain : 0.0f, 0.0f, 4.0f);
            const float pan = std::clamp(
                std::isfinite(band.pan) ? band.pan : 0.0f, -0.95f, 0.95f);
            const float panNorm = 1.0f / std::sqrt(1.0f + pan * pan);
            state.panLeft = (1.0f - pan) * panNorm;
            state.panRight = (1.0f + pan) * panNorm;
            const double bandT20 = std::clamp(
                std::isfinite(band.decayT20Seconds)
                    ? double(band.decayT20Seconds) : double(fallbackT20),
                0.01, 8.0);
            // The shared envelope represents broadband T20. This relative
            // slope gives each band its own measured decay without double-counting.
            const double relativeDecay = 2.302585092994046 *
                (1.0 / double(fallbackT20) - 1.0 / bandT20);
            state.decayStep = float(std::exp(
                std::clamp(relativeDecay / sampleRate_, -0.01, 0.01)));
            state.rng = (seed ^ (0x9e3779b9u * std::uint32_t(i + 1))) | 1u;
        }

        for (int i = 0; i < modeCount_; ++i) {
            auto& state = modes_[static_cast<size_t>(i)];
            const auto& mode = model_.modes[i];
            const double frequency = std::clamp(
                std::isfinite(mode.frequencyHz) ? double(mode.frequencyHz) : 1000.0,
                25.0, sampleRate_ * 0.44);
            const double q = std::clamp(
                std::isfinite(mode.q) ? double(mode.q) : 8.0, 0.5, 120.0);
            const double t20 = std::clamp(
                2.302585092994046 * q / (3.141592653589793 * frequency),
                0.01, 8.0);
            remainingSamples_ = std::min(
                static_cast<int>(sampleRate_ * 12.0),
                std::max(remainingSamples_, static_cast<int>(
                    std::ceil(3.0 * t20 * sampleRate_))));
            const double omega = 6.283185307179586 * frequency / sampleRate_;
            const double radius = std::exp(-2.302585092994046 / (t20 * sampleRate_));
            const double phase = double(nextRandom(seed)) *
                                 (6.283185307179586 / 4294967296.0);
            const float modeAmplitude = std::clamp(
                std::isfinite(mode.relativeAmplitude)
                    ? mode.relativeAmplitude : 0.0f, 0.0f, 1.0f);
            state.re = float(std::cos(phase) * modeAmplitude);
            state.im = float(std::sin(phase) * modeAmplitude);
            state.cr = float(radius * std::cos(omega));
            state.ci = float(radius * std::sin(omega));
            const float pan = std::clamp(
                std::isfinite(mode.pan) ? mode.pan : 0.0f, -0.95f, 0.95f);
            const float panNorm = 1.0f / std::sqrt(1.0f + pan * pan);
            state.panLeft = (1.0f - pan) * panNorm;
            state.panRight = (1.0f + pan) * panNorm;
        }
        active_ = strength_ > 0.0f && (bandCount_ > 0 || modeCount_ > 0);
    }

    void render(float* left, float* right, int frames) noexcept {
        if (!active_ || left == nullptr || right == nullptr ||
            frames <= 0 || frames > 32)
            return;
        const float master = std::clamp(
            std::isfinite(model_.masterGain) ? model_.masterGain : 0.0f,
            0.0f, 4.0f) * strength_;
        for (int frame = 0; frame < frames && remainingSamples_ > 0; ++frame) {
            if (startDelaySamples_ > 0) {
                --startDelaySamples_;
                continue;
            }
            const float seconds = float(double(ageSamples_) / sampleRate_);
            const float envelope = envelopeAt(seconds);
            float outL = 0.0f;
            float outR = 0.0f;
            for (int i = 0; i < bandCount_; ++i) {
                auto& state = bands_[static_cast<size_t>(i)];
                state.rng ^= state.rng << 13;
                state.rng ^= state.rng >> 17;
                state.rng ^= state.rng << 5;
                const float input = float(
                    double(state.rng) / 2147483648.0 - 1.0);
                const float filtered = state.b0 * (input - state.x2)
                    - state.a1 * state.y1 - state.a2 * state.y2;
                state.x2 = input;
                state.y2 = state.y1;
                state.y1 = filtered;
                const float value = filtered * state.gain * envelope * master;
                outL += value * state.panLeft;
                outR += value * state.panRight;
                state.gain *= state.decayStep;
            }
            for (int i = 0; i < modeCount_; ++i) {
                auto& state = modes_[static_cast<size_t>(i)];
                const float nextRe = state.re * state.cr - state.im * state.ci;
                state.im = state.re * state.ci + state.im * state.cr;
                state.re = nextRe;
                const float attackRamp = std::clamp(seconds / 0.004f, 0.0f, 1.0f);
                const float value = state.im * attackRamp * master;
                outL += value * state.panLeft;
                outR += value * state.panRight;
            }
            left[frame] += outL;
            right[frame] += outR;
            ++ageSamples_;
            --remainingSamples_;
        }
        if (remainingSamples_ <= 0)
            active_ = false;
    }

    bool active() const noexcept { return active_; }
    std::uint64_t ageSamples() const noexcept { return ageSamples_; }

private:
    static std::uint32_t nextRandom(std::uint32_t& value) noexcept {
        value ^= value << 13;
        value ^= value >> 17;
        value ^= value << 5;
        return value;
    }

    float envelopeAt(float seconds) noexcept {
        const int count = std::clamp(model_.envelopeCount, 0,
                                     kAcousticEnvelopePoints);
        if (count <= 0)
            return std::exp(-2.3025851f * seconds /
                std::max(0.01f, model_.decayT20Seconds));
        if (seconds <= model_.envelopeTimes[0])
            return std::clamp(model_.envelope[0], 0.0f, 8.0f);
        while (envelopeSegment_ < count - 2 &&
               seconds > model_.envelopeTimes[envelopeSegment_ + 1])
            ++envelopeSegment_;
        if (seconds >= model_.envelopeTimes[count - 1])
            return std::clamp(model_.envelope[count - 1], 0.0f, 8.0f);
        const int lo = envelopeSegment_;
        const int hi = lo + 1;
        const float span = std::max(
            1e-6f, model_.envelopeTimes[hi] - model_.envelopeTimes[lo]);
        const float fraction = std::clamp(
            (seconds - model_.envelopeTimes[lo]) / span, 0.0f, 1.0f);
        return std::clamp(
            model_.envelope[lo] +
            (model_.envelope[hi] - model_.envelope[lo]) * fraction,
            0.0f, 8.0f);
    }

    AcousticEventModel model_ {};
    std::array<BandState, kAcousticBands> bands_ {};
    std::array<ModeState, kAcousticModes> modes_ {};
    double sampleRate_ = 48000.0;
    std::uint64_t ageSamples_ = 0;
    int remainingSamples_ = 0;
    int startDelaySamples_ = 0;
    int bandCount_ = 0;
    int modeCount_ = 0;
    int envelopeSegment_ = 0;
    float strength_ = 0.0f;
    bool active_ = false;
};

struct MicrophoneTransferModel {
    float relativeGainDb = 0.0f;
    float relativeDelayMs = 0.0f;
    int bandCount = 0;
    float bandCenterHz[kAcousticBands] {};
    float bandGainDb[kAcousticBands] {};
};


enum AcousticEventId : std::uint32_t {
    kAcousticKeyDown = 0, kAcousticKeyUp = 1,
    kAcousticHammer = 2, kAcousticHammerReturn = 3,
    kAcousticPedalSustainDown = 4, kAcousticPedalSustainUp = 5,
    kAcousticPedalSostenutoDown = 6, kAcousticPedalSostenutoUp = 7,
    kAcousticPedalSoftDown = 8, kAcousticPedalSoftUp = 9,
    kAcousticDamperLift = 10, kAcousticDamperContact = 11,
    kAcousticDamperReturn = 12, kAcousticStringContact = 13,
    kAcousticMechanical = 14, kAcousticRelease = 15
};

struct AcousticEventRecord {
    std::uint32_t eventId = 0;
    std::uint32_t midi = 0;
    std::uint32_t velocity = 0;
    std::uint32_t variant = 0;
    AcousticEventModel model {};
};

struct AcousticMicrophoneProfile {
    std::string id;
    std::string type;
    std::string model;
    std::string directivity;
    std::string position;
    float distanceM = 0.0f;
    float azimuthDeg = 0.0f;
    float elevationDeg = 0.0f;
    bool reference = false;
    MicrophoneTransferModel transfer {};
};

class ParametricMicrophoneProcessor {
    struct Biquad {
        struct State {
            float x1 = 0.0f, x2 = 0.0f, y1 = 0.0f, y2 = 0.0f;
        };
        float b0 = 1.0f, b1 = 0.0f, b2 = 0.0f;
        float a1 = 0.0f, a2 = 0.0f;
        State left {}, right {};
    };

public:
    void prepare(double sampleRate, double maxDelaySeconds = 0.25) {
        sampleRate_ = std::isfinite(sampleRate) && sampleRate >= 8000.0 &&
                      sampleRate <= 384000.0 ? sampleRate : 48000.0;
        const double maxDelay = std::clamp(
            std::isfinite(maxDelaySeconds) ? maxDelaySeconds : 0.25,
            0.0, 1.0);
        const size_t capacity = static_cast<size_t>(
            std::ceil(sampleRate_ * maxDelay)) + 8;
        delayLeft_.assign(std::max<size_t>(capacity, 8), 0.0f);
        delayRight_.assign(std::max<size_t>(capacity, 8), 0.0f);
        writeIndex_ = 0;
        configure({});
    }

    void configure(const MicrophoneTransferModel& model) noexcept {
        const float gainDb = std::clamp(
            std::isfinite(model.relativeGainDb) ? model.relativeGainDb : 0.0f,
            -48.0f, 24.0f);
        gain_ = std::pow(10.0f, gainDb / 20.0f);
        const float delayMs = std::clamp(
            std::isfinite(model.relativeDelayMs) ? model.relativeDelayMs : 0.0f,
            0.0f, 1000.0f);
        delaySamples_ = std::clamp(
            double(delayMs) * 0.001 * sampleRate_,
            0.0, delayLeft_.empty() ? 0.0 : double(delayLeft_.size() - 4));
        filterCount_ = std::clamp(model.bandCount, 0, kAcousticBands);
        for (auto& filter : filters_)
            filter = {};
        activeFilterCount_ = 0;
        for (int i = 0; i < filterCount_; ++i) {
            const float db = std::clamp(
                std::isfinite(model.bandGainDb[i]) ? model.bandGainDb[i] : 0.0f,
                -24.0f, 24.0f);
            if (std::fabs(db) < 0.05f)
                continue;
            const double frequency = std::clamp(
                std::isfinite(model.bandCenterHz[i])
                    ? double(model.bandCenterHz[i]) : 1000.0,
                25.0, sampleRate_ * 0.44);
            constexpr double q = 1.0;
            const double a = std::pow(10.0, double(db) / 40.0);
            const double omega = 6.283185307179586 * frequency / sampleRate_;
            const double cosine = std::cos(omega);
            const double alpha = std::sin(omega) / (2.0 * q);
            const double a0 = 1.0 + alpha / a;
            Biquad& f = filters_[static_cast<size_t>(activeFilterCount_++)];
            f.b0 = float((1.0 + alpha * a) / a0);
            f.b1 = float((-2.0 * cosine) / a0);
            f.b2 = float((1.0 - alpha * a) / a0);
            f.a1 = float((-2.0 * cosine) / a0);
            f.a2 = float((1.0 - alpha / a) / a0);
        }
    }

    void process(float* left, float* right, int frames) noexcept {
        if (left == nullptr || right == nullptr || frames <= 0 ||
            delayLeft_.empty() || delayRight_.empty())
            return;
        for (int frame = 0; frame < frames; ++frame) {
            float l = left[frame];
            float r = right[frame];
            for (int i = 0; i < activeFilterCount_; ++i) {
                l = processBiquad(filters_[static_cast<size_t>(i)], l, 0);
                r = processBiquad(filters_[static_cast<size_t>(i)], r, 1);
            }
            delayLeft_[writeIndex_] = l * gain_;
            delayRight_[writeIndex_] = r * gain_;
            const float delayedL = readDelay(delayLeft_);
            const float delayedR = readDelay(delayRight_);
            left[frame] = delayedL;
            right[frame] = delayedR;
            writeIndex_ = (writeIndex_ + 1) % delayLeft_.size();
        }
    }

private:
    float processBiquad(Biquad& f, float input, int channel) noexcept {
        auto& state = channel == 0 ? f.left : f.right;
        const float output = f.b0 * input + f.b1 * state.x1 +
            f.b2 * state.x2 - f.a1 * state.y1 - f.a2 * state.y2;
        state.x2 = state.x1;
        state.x1 = input;
        state.y2 = state.y1;
        state.y1 = output;
        return output;
    }

    float readDelay(const std::vector<float>& buffer) const noexcept {
        const double position = double(writeIndex_) - delaySamples_;
        double wrapped = position;
        while (wrapped < 0.0) wrapped += double(buffer.size());
        while (wrapped >= double(buffer.size())) wrapped -= double(buffer.size());
        const size_t i = static_cast<size_t>(wrapped);
        const float fraction = float(wrapped - double(i));
        const auto at = [&buffer](std::ptrdiff_t index) noexcept {
            const auto n = static_cast<std::ptrdiff_t>(buffer.size());
            index %= n;
            if (index < 0) index += n;
            return buffer[static_cast<size_t>(index)];
        };
        const float y0 = at(static_cast<std::ptrdiff_t>(i) - 1);
        const float y1 = at(static_cast<std::ptrdiff_t>(i));
        const float y2 = at(static_cast<std::ptrdiff_t>(i) + 1);
        const float y3 = at(static_cast<std::ptrdiff_t>(i) + 2);
        const float c1 = 0.5f * (y2 - y0);
        const float c2 = y0 - 2.5f * y1 + 2.0f * y2 - 0.5f * y3;
        const float c3 = 0.5f * (y3 - y0) + 1.5f * (y1 - y2);
        return ((c3 * fraction + c2) * fraction + c1) * fraction + y1;
    }

    double sampleRate_ = 48000.0;
    double delaySamples_ = 0.0;
    float gain_ = 1.0f;
    std::array<Biquad, kAcousticBands> filters_ {};
    int filterCount_ = 0;
    int activeFilterCount_ = 0;
    std::vector<float> delayLeft_, delayRight_;
    size_t writeIndex_ = 0;
};


// Blends two independently measured transfer paths from the same synthesized
// signal. The work buffers are fixed-size and no allocation occurs in process().
class ParametricMicrophoneMixer {
public:
    void prepare(double sampleRate, double maxDelaySeconds = 0.25) {
        reference_.prepare(sampleRate, maxDelaySeconds);
        target_.prepare(sampleRate, maxDelaySeconds);
        blend_ = 0.0f;
    }

    void configure(const MicrophoneTransferModel& reference,
                   const MicrophoneTransferModel& target,
                   float blend) noexcept {
        reference_.configure(reference);
        target_.configure(target);
        blend_ = std::clamp(std::isfinite(blend) ? blend : 0.0f, 0.0f, 1.0f);
    }

    void setBlend(float blend) noexcept {
        blend_ = std::clamp(std::isfinite(blend) ? blend : 0.0f, 0.0f, 1.0f);
    }

    void process(float* left, float* right, int frames) noexcept {
        if (left == nullptr || right == nullptr || frames <= 0)
            return;
        std::array<float, 32> refL {}, refR {}, targetL {}, targetR {};
        int offset = 0;
        while (offset < frames) {
            const int count = std::min(32, frames - offset);
            if (blend_ <= 1.0e-5f) {
                reference_.process(left + offset, right + offset, count);
            } else if (blend_ >= 0.99999f) {
                target_.process(left + offset, right + offset, count);
            } else {
                for (int i = 0; i < count; ++i) {
                    const size_t index = static_cast<size_t>(i);
                    refL[index] = targetL[index] = left[offset + i];
                    refR[index] = targetR[index] = right[offset + i];
                }
                reference_.process(refL.data(), refR.data(), count);
                target_.process(targetL.data(), targetR.data(), count);
                const float referenceMix = 1.0f - blend_;
                const float targetMix = blend_;
                for (int i = 0; i < count; ++i) {
                    const size_t index = static_cast<size_t>(i);
                    left[offset + i] = refL[index] * referenceMix +
                                       targetL[index] * targetMix;
                    right[offset + i] = refR[index] * referenceMix +
                                        targetR[index] * targetMix;
                }
            }
            offset += count;
        }
    }

    float blend() const noexcept { return blend_; }

private:
    ParametricMicrophoneProcessor reference_;
    ParametricMicrophoneProcessor target_;
    float blend_ = 0.0f;
};

} // namespace fmvst
