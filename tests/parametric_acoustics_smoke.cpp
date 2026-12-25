#include "src/engine/ParametricAcoustics.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <vector>

namespace {
bool finiteSignal(const std::vector<float>& values) {
    return std::all_of(values.begin(), values.end(),
                       [](float v) { return std::isfinite(v); });
}
}

int main() {
    fmvst::AcousticEventModel event;
    event.masterGain = 0.8f;
    event.durationSeconds = 0.35f;
    event.decayT20Seconds = 0.12f;
    event.envelopeCount = 3;
    event.envelopeTimes[0] = 0.0f;
    event.envelopeTimes[1] = 0.004f;
    event.envelopeTimes[2] = 0.020f;
    event.envelope[0] = 0.2f;
    event.envelope[1] = 1.0f;
    event.envelope[2] = 0.4f;
    event.bandCount = 2;
    event.bands[0] = {850.0f, 0.45f, 0.12f, -0.25f};
    event.bands[1] = {4200.0f, 0.20f, 0.08f, 0.30f};
    event.modeCount = 1;
    event.modes[0] = {1120.0f, 0.35f, 18.0f, 0.05f};

    fmvst::ParametricTransientVoice first, second;
    first.prepare(48000.0);
    second.prepare(48000.0);
    first.trigger(event, 0.85f, 0x12345678u);
    second.trigger(event, 0.85f, 0x12345678u);
    std::vector<float> firstL(48000, 0.0f), firstR(48000, 0.0f);
    std::vector<float> secondL(48000, 0.0f), secondR(48000, 0.0f);
    for (int offset = 0; offset < 48000; offset += 32) {
        first.render(firstL.data() + offset, firstR.data() + offset, 32);
        second.render(secondL.data() + offset, secondR.data() + offset, 32);
    }
    if (!finiteSignal(firstL) || !finiteSignal(firstR)) {
        std::fprintf(stderr, "Transient synthesis generated non-finite output.\n");
        return 1;
    }
    float peak = 0.0f;
    float maximumDifference = 0.0f;
    for (size_t i = 0; i < firstL.size(); ++i) {
        peak = std::max(peak, std::max(std::fabs(firstL[i]), std::fabs(firstR[i])));
        maximumDifference = std::max(maximumDifference,
            std::max(std::fabs(firstL[i] - secondL[i]),
                     std::fabs(firstR[i] - secondR[i])));
    }
    if (peak <= 1e-6f || maximumDifference > 1e-7f) {
        std::fprintf(stderr, "Transient synthesis was silent or not deterministic.\n");
        return 2;
    }


    // Captured mechanical events can occur several milliseconds after the
    // note edge. Their measured onset delay is preserved without reading or
    // playing a waveform at runtime.
    auto delayedEvent = event;
    delayedEvent.onsetDelaySeconds = 0.010f;
    fmvst::ParametricTransientVoice delayedVoice;
    delayedVoice.prepare(48000.0);
    delayedVoice.trigger(delayedEvent, 0.85f, 0x87654321u);
    std::array<float, 512> delayedL {}, delayedR {};
    for (int offset = 0; offset < 512; offset += 32)
        delayedVoice.render(delayedL.data() + offset,
                            delayedR.data() + offset, 32);
    float preOnsetPeak = 0.0f;
    float postOnsetPeak = 0.0f;
    for (int i = 0; i < 512; ++i) {
        const float value = std::max(std::fabs(delayedL[static_cast<size_t>(i)]),
                                     std::fabs(delayedR[static_cast<size_t>(i)]));
        if (i < 480)
            preOnsetPeak = std::max(preOnsetPeak, value);
        else
            postOnsetPeak = std::max(postOnsetPeak, value);
    }
    if (preOnsetPeak > 1e-9f || postOnsetPeak <= 1e-8f) {
        std::fprintf(stderr,
            "Measured event onset-delay scheduling failed: pre=%.9g post=%.9g active=%d\\n",
            preOnsetPeak, postOnsetPeak, delayedVoice.active() ? 1 : 0);
        return 7;
    }

    // A two-millisecond microphone propagation delay is represented as a
    // fractional delay on the generated signal, not by playing a source file.
    fmvst::ParametricMicrophoneProcessor delayPath;
    delayPath.prepare(48000.0);
    fmvst::MicrophoneTransferModel delayModel;
    delayModel.relativeDelayMs = 2.0f;
    delayPath.configure(delayModel);
    std::vector<float> impulseL(256, 0.0f), impulseR(256, 0.0f);
    impulseL[0] = impulseR[0] = 1.0f;
    delayPath.process(impulseL.data(), impulseR.data(), 256);
    size_t firstNonZero = impulseL.size();
    for (size_t i = 0; i < impulseL.size(); ++i) {
        if (std::fabs(impulseL[i]) > 1e-6f) {
            firstNonZero = i;
            break;
        }
    }
    if (firstNonZero != 96) {
        std::fprintf(stderr, "Microphone delay was %zu samples, expected 96.\n",
                     firstNonZero);
        return 3;
    }

    // A measured +6 dB one-band response plus -3 dB overall level should
    // produce an audible, finite and bounded relative microphone path.
    fmvst::ParametricMicrophoneProcessor eqPath;
    eqPath.prepare(48000.0);
    fmvst::MicrophoneTransferModel eqModel;
    eqModel.relativeGainDb = -3.0f;
    eqModel.bandCount = 1;
    eqModel.bandCenterHz[0] = 1000.0f;
    eqModel.bandGainDb[0] = 6.0f;
    eqPath.configure(eqModel);
    constexpr int samples = 48000;
    std::vector<float> eqL(samples), eqR(samples);
    double inputEnergy = 0.0;
    for (int i = 0; i < samples; ++i) {
        const float value = 0.1f * std::sin(
            float(6.283185307179586 * 1000.0 * i / 48000.0));
        eqL[static_cast<size_t>(i)] = eqR[static_cast<size_t>(i)] = value;
        inputEnergy += double(value) * value;
    }
    eqPath.process(eqL.data(), eqR.data(), samples);
    if (!finiteSignal(eqL) || !finiteSignal(eqR)) {
        std::fprintf(stderr, "Microphone EQ generated non-finite output.\n");
        return 4;
    }
    double outputEnergy = 0.0;
    for (int i = 12000; i < samples; ++i)
        outputEnergy += double(eqL[static_cast<size_t>(i)]) *
                        eqL[static_cast<size_t>(i)];
    const double ratio = std::sqrt(outputEnergy /
        std::max(1e-15, inputEnergy * double(samples - 12000) / samples));
    if (ratio < 1.15 || ratio > 2.0) {
        std::fprintf(stderr, "Microphone transfer gain ratio out of range: %.4f\n",
                     ratio);
        return 5;
    }


    // Mix a reference close-mic path and a delayed room-mic path from the
    // same synthesized signal. At 50% each independent path must contribute.
    fmvst::ParametricMicrophoneMixer mixer;
    mixer.prepare(48000.0);
    fmvst::MicrophoneTransferModel referenceModel {};
    fmvst::MicrophoneTransferModel roomModel {};
    roomModel.relativeDelayMs = 2.0f;
    mixer.configure(referenceModel, roomModel, 0.5f);
    std::array<float, 128> mixL {}, mixR {};
    mixL[0] = mixR[0] = 1.0f;
    mixer.process(mixL.data(), mixR.data(), static_cast<int>(mixL.size()));
    if (std::fabs(mixL[0] - 0.5f) > 1e-3f ||
        std::fabs(mixR[0] - 0.5f) > 1e-3f ||
        std::fabs(mixL[96] - 0.5f) > 1e-3f ||
        std::fabs(mixR[96] - 0.5f) > 1e-3f ||
        !mixer.blend()) {
        std::fprintf(stderr,
            "Reference/room microphone blend failed: l0=%.9g r0=%.9g l96=%.9g r96=%.9g blend=%.9g\\n",
            mixL[0], mixR[0], mixL[96], mixR[96], mixer.blend());
        return 6;
    }

    std::puts("Parametric transient and microphone DSP tests passed.");
    return 0;
}
