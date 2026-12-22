#include "SimdKernels.h"

#include <algorithm>
#include <cstdint>

#if defined(_MSC_VER)
 #include <intrin.h>
#endif

#if defined(FMVST_HAS_AVX2_OBJECT)
extern "C" void fmvst_render_oscillator_bank_avx2(
    float*, float*, const float*, const float*, const float*, const float*,
    const float*, const int*, const float*, int, int, int,
    float*, float*, int) noexcept;

extern "C" void fmvst_process_sympathetic_bank_avx2(
    const float*, int, int, float*, float*, const float*, const float*,
    const float*, const float*, const float*, const float*,
    float*, float*, int) noexcept;
#endif

namespace fmvst::dsp {
namespace {

bool detectAvx2Fma() noexcept {
#if !defined(FMVST_HAS_AVX2_OBJECT)
    return false;
#elif defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
    int info[4] = {};
    __cpuid(info, 1);
    constexpr int kFma = 1 << 12;
    constexpr int kOsxsave = 1 << 27;
    constexpr int kAvx = 1 << 28;
    if ((info[2] & (kFma | kOsxsave | kAvx)) != (kFma | kOsxsave | kAvx))
        return false;
    // The OS must preserve both XMM and YMM state before AVX code is safe.
    if ((_xgetbv(0) & 0x6) != 0x6)
        return false;
    __cpuidex(info, 7, 0);
    return (info[1] & (1 << 5)) != 0; // AVX2
#elif (defined(__GNUC__) || defined(__clang__)) && (defined(__x86_64__) || defined(__i386__))
    __builtin_cpu_init();
    return __builtin_cpu_supports("avx2") && __builtin_cpu_supports("fma");
#else
    return false;
#endif
}

bool useAvx2Fma() noexcept {
    static const bool enabled = detectAvx2Fma();
    return enabled;
}

} // namespace

const char* backendName() noexcept {
    return useAvx2Fma() ? "AVX2 + FMA3" : "portable 8-lane fallback";
}

bool avx2FmaActive() noexcept {
    return useAvx2Fma();
}

void renderOscillatorBank(
    float* re, float* im,
    const float* cr, const float* ci,
    const float* gl, const float* gr,
    const float* baseGain, const int* partialIndex,
    const float* partialEnvelope, int partialStride,
    int oscillatorCount, int frames,
    float* accumLeft, float* accumRight, int outputStride) noexcept {
#if defined(FMVST_HAS_AVX2_OBJECT)
    if (useAvx2Fma()) {
        fmvst_render_oscillator_bank_avx2(
            re, im, cr, ci, gl, gr, baseGain, partialIndex, partialEnvelope,
            partialStride, oscillatorCount, frames, accumLeft, accumRight,
            outputStride);
        return;
    }
#endif
    if (!re || !im || !cr || !ci || !gl || !gr || !baseGain || !partialIndex ||
        !partialEnvelope || !accumLeft || !accumRight ||
        partialStride <= 0 || outputStride < kKernelWidth ||
        oscillatorCount < 0 || (oscillatorCount % kKernelWidth) != 0 ||
        frames < 0 || frames > kChunk)
        return;

    for (int oscillator = 0; oscillator < oscillatorCount; oscillator += kKernelWidth) {
        for (int frame = 0; frame < frames; ++frame) {
            float* outL = accumLeft + frame * outputStride;
            float* outR = accumRight + frame * outputStride;
            for (int lane = 0; lane < kKernelWidth; ++lane) {
                const int index = oscillator + lane;
                const int partial = partialIndex[index];
                const float gain = partial >= 0
                    ? partialEnvelope[partial * partialStride + frame] * baseGain[index]
                    : 0.f;
                const float x = re[index];
                const float y = im[index];
                const float nextX = x * cr[index] - y * ci[index];
                const float nextY = x * ci[index] + y * cr[index];
                re[index] = nextX;
                im[index] = nextY;
                outL[lane] += nextY * gl[index] * gain;
                outR[lane] += nextY * gr[index] * gain;
            }
        }
    }
}

void processSympatheticBank(
    const float* input, int frames, int stringCount,
    float* re, float* im,
    const float* cr, const float* ci, const float* drive,
    const float* stepCr, const float* stepCi, const float* stepDrive,
    float* accumEven, float* accumOdd, int outputStride) noexcept {
#if defined(FMVST_HAS_AVX2_OBJECT)
    if (useAvx2Fma()) {
        fmvst_process_sympathetic_bank_avx2(
            input, frames, stringCount, re, im, cr, ci, drive,
            stepCr, stepCi, stepDrive, accumEven, accumOdd, outputStride);
        return;
    }
#endif
    if (!input || !re || !im || !cr || !ci || !drive || !stepCr ||
        !stepCi || !stepDrive || !accumEven || !accumOdd ||
        outputStride < kKernelWidth || stringCount < 0 ||
        (stringCount % kKernelWidth) != 0 || frames < 0 || frames > kChunk)
        return;

    for (int string = 0; string < stringCount; string += kKernelWidth) {
        float* output = (((string / kKernelWidth) & 1) == 0)
            ? accumEven : accumOdd;
        for (int frame = 0; frame < frames; ++frame) {
            float* out = output + frame * outputStride;
            const float position = float(frame + 1);
            for (int lane = 0; lane < kKernelWidth; ++lane) {
                const int index = string + lane;
                const float c = cr[index] + stepCr[index] * position;
                const float s = ci[index] + stepCi[index] * position;
                const float d = drive[index] + stepDrive[index] * position;
                const float x = re[index];
                const float y = im[index];
                const float nextX = x * c - y * s + input[frame] * d;
                const float nextY = x * s + y * c;
                re[index] = nextX;
                im[index] = nextY;
                out[lane] += nextY;
            }
        }
    }
}

} // namespace fmvst::dsp
