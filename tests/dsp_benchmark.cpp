#include "src/dsp/SimdKernels.h"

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

    return std::isfinite(scalarMs) && std::isfinite(selectedMs) &&
           std::isfinite(scalarEnvelopeMs) && std::isfinite(selectedEnvelopeMs) ? 0 : 1;
}
