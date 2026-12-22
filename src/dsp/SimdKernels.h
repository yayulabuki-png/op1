#pragma once

#include "Simd.h"
#include <cstdint>

namespace fmvst::dsp {

struct NoiseBandState {
    float b0 = 0.f, a1 = 0.f, a2 = 0.f;
    float x1 = 0.f, x2 = 0.f, y1 = 0.f, y2 = 0.f;
    uint32_t rng = 1;
};

// The audio kernels use a fixed 8-lane layout so the same caller-side buffers
// work with AVX2/FMA3 and the portable fallback.
constexpr int kKernelWidth = 8;
constexpr int kResonatorAccumWidth = 4;

const char* backendName() noexcept;
bool avx2FmaActive() noexcept;

void renderOscillatorBank(
    float* re, float* im,
    const float* cr, const float* ci,
    const float* gl, const float* gr,
    const float* baseGain, const int* partialIndex,
    const float* partialEnvelope, int partialStride,
    int oscillatorCount, int frames,
    float* accumLeft, float* accumRight, int outputStride) noexcept;

void processSympatheticBank(
    const float* input, int frames, int stringCount,
    float* re, float* im,
    const float* cr, const float* ci, const float* drive,
    const float* stepCr, const float* stepCi, const float* stepDrive,
    float* accumEven, float* accumOdd, int outputStride) noexcept;

void renderBodyModes(
    int modeCount, int frames,
    float* re, float* im, const float* cr, const float* ci,
    const float* panLeft, const float* panRight, const float* envelope,
    float* accumLeft, float* accumRight, int outputStride) noexcept;

void renderPartialEnvelopeBank(
    int partialCount, int frames,
    const float* amplitudeBase, const float* amplitudeDelta,
    const float* fraction, const float* commonEnvelope, const float* killGain,
    float masterGain, bool damping,
    float* damperState, const float* damperStep,
    float* output, int outputStride) noexcept;

void renderPartialEnvelopeBankScalar(
    int partialCount, int frames,
    const float* amplitudeBase, const float* amplitudeDelta,
    const float* fraction, const float* commonEnvelope, const float* killGain,
    float masterGain, bool damping,
    float* damperState, const float* damperStep,
    float* output, int outputStride) noexcept;

void processNoiseBands(
    NoiseBandState* bands, int bandCount, int frames,
    const float* envelope, const float* pan, int bandStride,
    float* outputLeft, float* outputRight) noexcept;

void processNoiseBandsScalar(
    NoiseBandState* bands, int bandCount, int frames,
    const float* envelope, const float* pan, int bandStride,
    float* outputLeft, float* outputRight) noexcept;

} // namespace fmvst::dsp
