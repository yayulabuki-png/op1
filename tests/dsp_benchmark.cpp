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
    return std::isfinite(scalarMs) && std::isfinite(selectedMs) ? 0 : 1;
}
