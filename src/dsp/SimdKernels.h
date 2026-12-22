#pragma once

#include "Simd.h"

namespace fmvst::dsp {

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

} // namespace fmvst::dsp
