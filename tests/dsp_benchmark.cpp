#include "src/dsp/SimdKernels.h"
#include "src/engine/DataInterface.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>

namespace {
constexpr int kBands = 10;
constexpr int kFrames = fmvst::kChunk;
constexpr int kIterations = 30000;
volatile double checksumSink = 0.0;

void initialize(fmvst::dsp::NoiseBandState* bands) {
    for (int i = 0; i < kBands; ++i) {
        auto& z = bands[i];
        z.b0 = 0.014f + 0.0004f * float(i);
        z.a1 = -1.72f + 0.009f * float(i);
        z.a2 = 0.76f - 0.005f * float(i);
        z.x1 = 0.001f * float(i);
        z.x2 = -0.002f * float(i);
        z.y1 = 0.0005f * float(i);
        z.y2 = -0.0003f * float(i);
        z.rng = (0x9e3779b9u * uint32_t(i + 1)) | 1u;
    }
}

double runKernel(
    void (*kernel)(fmvst::dsp::NoiseBandState*, int, int,
                   const float*, const float*, int, float*, float*) noexcept,
    fmvst::dsp::NoiseBandState* state,
    const float* envelope, const float* pan,
    float* left, float* right) {
    const auto start = std::chrono::steady_clock::now();
    double checksum = 0.0;
    for (int iteration = 0; iteration < kIterations; ++iteration) {
        kernel(state, kBands, kFrames, envelope, pan, kBands, left, right);
        checksum += double(left[iteration % kFrames]) +
                    0.5 * double(right[(iteration * 7) % kFrames]);
    }
    const auto stop = std::chrono::steady_clock::now();
    checksumSink += checksum;
    return std::chrono::duration<double, std::milli>(stop - start).count();
}

void initializeEnvelope(
    float* amplitudeBase, float* amplitudeDelta,
    float* damperState, float* damperStep) {
    for (int i = 0; i < 128; ++i) {
        amplitudeBase[i] = 0.06f + 0.0013f * float(i);
        amplitudeDelta[i] = -0.012f + 0.00011f * float(i);
        damperState[i] = 0.98f - 0.0002f * float(i);
        damperStep[i] = 0.999f - 0.000001f * float(i);
    }
}

double runEnvelopeKernel(
    void (*kernel)(int, int, const float*, const float*, const float*,
                   const float*, const float*, float, bool, float*,
                   const float*, float*, int) noexcept,
    float* damperState,
    const float* amplitudeBase, const float* amplitudeDelta,
    const float* fraction, const float* commonEnvelope, const float* killGain,
    const float* damperStep, float* output) {
    constexpr int iterations = 20000;
    constexpr int partials = 128;
    double checksum = 0.0;
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < iterations; ++i) {
        kernel(partials, kFrames, amplitudeBase, amplitudeDelta,
               fraction, commonEnvelope, killGain, 0.82f, true,
               damperState, damperStep, output, partials);
        checksum += double(output[(i % kFrames) * partials + (i * 13) % partials]);
    }
    const auto stop = std::chrono::steady_clock::now();
    checksumSink += checksum;
    return std::chrono::duration<double, std::milli>(stop - start).count();
}


double runFrequencyUpdateBenchmark(bool cached) {
    constexpr int oscillators = 256;
    constexpr int partials = 128;
    constexpr int blocks = 12000;
    constexpr double sampleRate = 48000.0;
    constexpr double f0 = 440.0;
    constexpr double radiansPerHz = 6.283185307179586 / sampleRate;
    double frequencyBase[oscillators] {};
    double splitCents[oscillators] {};
    float measuredRatio[partials] {};
    int harmonic[oscillators] {};
    double sum = 0.0;
    for (int i = 0; i < oscillators; ++i) {
        harmonic[i] = i % partials;
        splitCents[i] = (i & 1) ? 4.3 : -3.7;
        frequencyBase[i] = double(harmonic[i] + 1) * f0 *
                           std::exp2(splitCents[i] / 1200.0);
    }
    const auto start = std::chrono::steady_clock::now();
    for (int block = 0; block < blocks; ++block) {
        const double glide = 0.997 + 0.0000004 * double(block);
        for (int h = 0; h < partials; ++h)
            measuredRatio[h] = 1.f + 0.00001f * float((block + h) % 37);
        for (int i = 0; i < oscillators; ++i) {
            const int h = harmonic[i];
            const double hz = cached
                ? frequencyBase[i] * measuredRatio[h] * glide
                : double(h + 1) * f0 * measuredRatio[h] *
                  std::exp2(splitCents[i] / 1200.0) * glide;
            const double om = cached
                ? hz * radiansPerHz
                : 6.283185307179586 * hz / sampleRate;
            sum += std::cos(om) * 0.25 + std::sin(om) * 0.125;
        }
    }
    const auto stop = std::chrono::steady_clock::now();
    checksumSink += sum;
    return std::chrono::duration<double, std::milli>(stop - start).count();
}


double runPartialCurveLookupBenchmark(bool sharedSegment) {
    constexpr int partials = fmvst::PianoModel::partials();
    constexpr int points = fmvst::PianoModel::partialPoints();
    constexpr int blocks = 12000;
    const auto data = fmvst::PianoModel::lookup(60, 96);
    float ratios[partials] {};
    float stereo[partials] {};
    double checksum = 0.0;
    const float first = fmvst::pianodata::kPartialTimes[0];
    const float last = fmvst::pianodata::kPartialTimes[points - 1];
    const auto start = std::chrono::steady_clock::now();
    for (int block = 0; block < blocks; ++block) {
        const float phase = float(block % 4096) / 4095.f;
        const float seconds = first + (last - first) * phase;
        if (sharedSegment) {
            fmvst::PianoModel::partialRatioAndStereo(
                data, seconds, ratios, stereo);
        } else {
            for (int h = 0; h < partials; ++h) {
                ratios[h] = fmvst::PianoModel::partialRatio(data, h, seconds);
                stereo[h] = fmvst::PianoModel::partialStereo(data, h, seconds);
            }
        }
        for (int h = 0; h < partials; ++h)
            checksum += double(ratios[h]) * 0.75 + double(stereo[h]) * 0.25;
    }
    const auto stop = std::chrono::steady_clock::now();
    checksumSink += checksum;
    return std::chrono::duration<double, std::milli>(stop - start).count();
}

}

int main() {
    alignas(32) float envelope[kFrames][kBands] {};
    alignas(32) float pan[kFrames][kBands] {};
    for (int frame = 0; frame < kFrames; ++frame) {
        for (int band = 0; band < kBands; ++band) {
            envelope[frame][band] =
                0.12f + 0.003f * float(band) + 0.0008f * float(frame);
            pan[frame][band] =
                -0.68f + 0.135f * float(band) + 0.002f * float(frame);
        }
    }

    fmvst::dsp::NoiseBandState scalarState[kBands] {};
    fmvst::dsp::NoiseBandState selectedState[kBands] {};
    initialize(scalarState);
    initialize(selectedState);
    float scalarLeft[kFrames] {}, scalarRight[kFrames] {};
    float selectedLeft[kFrames] {}, selectedRight[kFrames] {};

    // Warm both code paths before measuring. Reinitialize filter histories so
    // the timed runs start from equivalent conditions.
    fmvst::dsp::processNoiseBandsScalar(
        scalarState, kBands, kFrames, &envelope[0][0], &pan[0][0],
        kBands, scalarLeft, scalarRight);
    fmvst::dsp::processNoiseBands(
        selectedState, kBands, kFrames, &envelope[0][0], &pan[0][0],
        kBands, selectedLeft, selectedRight);
    initialize(scalarState);
    initialize(selectedState);

    const double scalarMs = runKernel(
        fmvst::dsp::processNoiseBandsScalar, scalarState,
        &envelope[0][0], &pan[0][0], scalarLeft, scalarRight);
    const double selectedMs = runKernel(
        fmvst::dsp::processNoiseBands, selectedState,
        &envelope[0][0], &pan[0][0], selectedLeft, selectedRight);
    const double speedup = selectedMs > 0.0 ? scalarMs / selectedMs : 0.0;

    std::printf(
        "Noise-band microbenchmark (%d bands, %d frames/call, %d iterations)\n"
        "  backend: %s\n"
        "  scalar:  %.3f ms\n"
        "  selected: %.3f ms\n"
        "  speedup: %.3fx\n"
        "  checksum: %.9f\n",
        kBands, kFrames, kIterations, fmvst::dsp::backendName(),
        scalarMs, selectedMs, speedup, double(checksumSink));
    constexpr int kPartials = 128;
    float amplitudeBase[kPartials] {}, amplitudeDelta[kPartials] {};
    float scalarDamper[kPartials] {}, selectedDamper[kPartials] {};
    float damperStep[kPartials] {};
    float fraction[kFrames] {}, common[kFrames] {}, kill[kFrames] {};
    float scalarEnvelope[kFrames][kPartials] {};
    float selectedEnvelope[kFrames][kPartials] {};
    initializeEnvelope(amplitudeBase, amplitudeDelta, scalarDamper, damperStep);
    for (int p = 0; p < kPartials; ++p)
        selectedDamper[p] = scalarDamper[p];
    for (int frame = 0; frame < kFrames; ++frame) {
        fraction[frame] = 0.015f * float(frame);
        common[frame] = 0.92f - 0.006f * float(frame);
        kill[frame] = 1.f - 0.003f * float(frame);
    }
    const double scalarEnvelopeMs = runEnvelopeKernel(
        fmvst::dsp::renderPartialEnvelopeBankScalar, scalarDamper,
        amplitudeBase, amplitudeDelta, fraction, common, kill,
        damperStep, &scalarEnvelope[0][0]);
    const double selectedEnvelopeMs = runEnvelopeKernel(
        fmvst::dsp::renderPartialEnvelopeBank, selectedDamper,
        amplitudeBase, amplitudeDelta, fraction, common, kill,
        damperStep, &selectedEnvelope[0][0]);
    const double envelopeSpeedup = selectedEnvelopeMs > 0.0
        ? scalarEnvelopeMs / selectedEnvelopeMs : 0.0;

    std::printf(
        "Partial-envelope microbenchmark (128 partials, 32 frames/call, 20000 iterations)\n"
        "  scalar:  %.3f ms\n"
        "  selected: %.3f ms\n"
        "  speedup: %.3fx\n",
        scalarEnvelopeMs, selectedEnvelopeMs, envelopeSpeedup);

    const double uncachedFrequencyMs = runFrequencyUpdateBenchmark(false);
    const double cachedFrequencyMs = runFrequencyUpdateBenchmark(true);
    const double frequencySpeedup = cachedFrequencyMs > 0.0
        ? uncachedFrequencyMs / cachedFrequencyMs : 0.0;
    std::printf(
        "Oscillator frequency-update microbenchmark (256 oscillators, 128 partials, 12000 blocks)\n"
        "  recomputed split: %.3f ms\n"
        "  cached split:     %.3f ms\n"
        "  speedup: %.3fx\n",
        uncachedFrequencyMs, cachedFrequencyMs, frequencySpeedup);

    const double independentCurveMs = runPartialCurveLookupBenchmark(false);
    const double sharedCurveMs = runPartialCurveLookupBenchmark(true);
    const double curveSpeedup = sharedCurveMs > 0.0
        ? independentCurveMs / sharedCurveMs : 0.0;
    std::printf(
        "Partial ratio/stereo curve lookup microbenchmark (128 partials, 12000 blocks)\n"
        "  independent search: %.3f ms\n"
        "  shared segment:     %.3f ms\n"
        "  speedup: %.3fx\n",
        independentCurveMs, sharedCurveMs, curveSpeedup);

    return std::isfinite(scalarMs) && std::isfinite(selectedMs) &&
           std::isfinite(scalarEnvelopeMs) && std::isfinite(selectedEnvelopeMs) &&
           std::isfinite(uncachedFrequencyMs) && std::isfinite(cachedFrequencyMs) &&
           std::isfinite(independentCurveMs) && std::isfinite(sharedCurveMs) ? 0 : 1;
}
