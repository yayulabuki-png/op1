#include "SimdKernels.h"

#include <algorithm>
#include <cmath>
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

extern "C" void fmvst_render_body_modes_avx2(
    int, int, float*, float*, const float*, const float*,
    const float*, const float*, const float*, float*, float*, int) noexcept;

extern "C" void fmvst_process_noise_bands_avx2(
    fmvst::dsp::NoiseBandState*, int, int, const float*, const float*, int,
    float*, float*) noexcept;
extern "C" void fmvst_render_partial_envelopes_avx2(
    int, int, const float*, const float*, const float*, const float*,
    const float*, float, bool, float*, const float*, float*, int) noexcept;
#endif

namespace fmvst::dsp {
namespace {

bool detectAvx2Fma() noexcept {
#if !defined(FMVST_HAS_AVX2_OBJECT)
    return false;
#elif defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
    int info[4] = {};
    __cpuid(info, 0);
    if (info[0] < 7)
        return false;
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

bool validOscillatorArgs(
    const float* re, const float* im, const float* cr, const float* ci,
    const float* gl, const float* gr, const float* baseGain,
    const int* partialIndex, const float* partialEnvelope,
    int partialStride, int oscillatorCount, int frames,
    const float* accumLeft, const float* accumRight, int outputStride) noexcept {
    return re && im && cr && ci && gl && gr && baseGain && partialIndex &&
        partialEnvelope && accumLeft && accumRight && partialStride > 0 &&
        outputStride >= kKernelWidth && oscillatorCount >= 0 &&
        (oscillatorCount % kKernelWidth) == 0 &&
        frames >= 0 && frames <= kChunk;
}

bool validResonatorArgs(
    const float* input, int frames, int stringCount,
    const float* re, const float* im, const float* cr, const float* ci,
    const float* drive, const float* stepCr, const float* stepCi,
    const float* stepDrive, const float* accumEven, const float* accumOdd,
    int outputStride) noexcept {
    return input && re && im && cr && ci && drive && stepCr && stepCi &&
        stepDrive && accumEven && accumOdd && outputStride >= kResonatorAccumWidth &&
        stringCount >= 0 && (stringCount % kKernelWidth) == 0 &&
        frames >= 0 && frames <= kChunk;
}

bool validBodyModeArgs(
    int modeCount, int frames,
    const float* re, const float* im, const float* cr, const float* ci,
    const float* panLeft, const float* panRight, const float* envelope,
    const float* accumLeft, const float* accumRight, int outputStride) noexcept {
    return modeCount >= 0 && (modeCount % kKernelWidth) == 0 &&
        frames >= 0 && frames <= kChunk && re && im && cr && ci &&
        panLeft && panRight && envelope && accumLeft && accumRight &&
        outputStride >= kKernelWidth;
}


bool validNoiseArgs(
    const NoiseBandState* bands, int bandCount, int frames,
    const float* envelope, const float* pan, int bandStride,
    const float* outputLeft, const float* outputRight) noexcept {
    return bands && envelope && pan && outputLeft && outputRight &&
        bandCount >= 0 && bandStride >= bandCount &&
        frames >= 0 && frames <= kChunk;
}

bool validPartialEnvelopeArgs(
    int partialCount, int frames,
    const float* amplitudeBase, const float* amplitudeDelta,
    const float* fraction, const float* commonEnvelope, const float* killGain,
    const float* damperState, const float* damperStep,
    const float* output, int outputStride) noexcept {
    return partialCount >= 0 && frames >= 0 && frames <= kChunk &&
        outputStride >= partialCount && amplitudeBase && amplitudeDelta &&
        fraction && commonEnvelope && killGain && damperState && damperStep &&
        output;
}

} // namespace

const char* backendName() noexcept {
    return useAvx2Fma() ? "AVX2 + FMA3" : "SSE2 / NEON 4-lane fallback";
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
    if (!validOscillatorArgs(re, im, cr, ci, gl, gr, baseGain, partialIndex,
                             partialEnvelope, partialStride, oscillatorCount,
                             frames, accumLeft, accumRight, outputStride))
        return;
#if defined(FMVST_HAS_AVX2_OBJECT)
    if (useAvx2Fma()) {
        fmvst_render_oscillator_bank_avx2(
            re, im, cr, ci, gl, gr, baseGain, partialIndex, partialEnvelope,
            partialStride, oscillatorCount, frames, accumLeft, accumRight,
            outputStride);
        return;
    }
#endif
    // Keep the pre-existing SSE2/NEON 4-lane path for older x86/ARM CPUs.
    for (int oscillator = 0; oscillator < oscillatorCount; oscillator += kKernelWidth) {
        for (int half = 0; half < 2; ++half) {
            const int start = oscillator + half * 4;
            F4 x = F4::load(re + start);
            F4 y = F4::load(im + start);
            const F4 c = F4::load(cr + start);
            const F4 s = F4::load(ci + start);
            const F4 panL = F4::load(gl + start);
            const F4 panR = F4::load(gr + start);
            for (int frame = 0; frame < frames; ++frame) {
                float laneGain[4] {};
                for (int lane = 0; lane < 4; ++lane) {
                    const int index = start + lane;
                    const int partial = partialIndex[index];
                    laneGain[lane] = partial >= 0
                        ? partialEnvelope[frame * partialStride + partial] * baseGain[index]
                        : 0.f;
                }
                const F4 gain = F4::load(laneGain);
                const F4 nextX = x * c - y * s;
                y = x * s + y * c;
                x = nextX;
                float* outL = accumLeft + frame * outputStride + half * 4;
                float* outR = accumRight + frame * outputStride + half * 4;
                (F4::load(outL) + y * panL * gain).store(outL);
                (F4::load(outR) + y * panR * gain).store(outR);
            }
            x.store(re + start);
            y.store(im + start);
        }
    }
}


void renderBodyModes(
    int modeCount, int frames,
    float* re, float* im, const float* cr, const float* ci,
    const float* panLeft, const float* panRight, const float* envelope,
    float* accumLeft, float* accumRight, int outputStride) noexcept {
    if (!validBodyModeArgs(modeCount, frames, re, im, cr, ci,
                           panLeft, panRight, envelope, accumLeft,
                           accumRight, outputStride))
        return;
#if defined(FMVST_HAS_AVX2_OBJECT)
    if (useAvx2Fma()) {
        fmvst_render_body_modes_avx2(
            modeCount, frames, re, im, cr, ci, panLeft, panRight,
            envelope, accumLeft, accumRight, outputStride);
        return;
    }
#endif
    for (int mode = 0; mode < modeCount; mode += kKernelWidth) {
        for (int half = 0; half < 2; ++half) {
            const int start = mode + half * 4;
            F4 x = F4::load(re + start);
            F4 y = F4::load(im + start);
            const F4 c = F4::load(cr + start);
            const F4 s = F4::load(ci + start);
            const F4 leftPan = F4::load(panLeft + start);
            const F4 rightPan = F4::load(panRight + start);
            for (int frame = 0; frame < frames; ++frame) {
                const F4 scaled = y * F4::set(envelope[frame]);
                float* outLeft = accumLeft + frame * outputStride + half * 4;
                float* outRight = accumRight + frame * outputStride + half * 4;
                (F4::load(outLeft) + scaled * leftPan).store(outLeft);
                (F4::load(outRight) + scaled * rightPan).store(outRight);
                const F4 nextX = x * c - y * s;
                y = x * s + y * c;
                x = nextX;
            }
            x.store(re + start);
            y.store(im + start);
        }
    }
}

void processSympatheticBank(
    const float* input, int frames, int stringCount,
    float* re, float* im,
    const float* cr, const float* ci, const float* drive,
    const float* stepCr, const float* stepCi, const float* stepDrive,
    float* accumEven, float* accumOdd, int outputStride) noexcept {
    if (!validResonatorArgs(input, frames, stringCount, re, im, cr, ci,
                            drive, stepCr, stepCi, stepDrive, accumEven,
                            accumOdd, outputStride))
        return;
#if defined(FMVST_HAS_AVX2_OBJECT)
    if (useAvx2Fma()) {
        fmvst_process_sympathetic_bank_avx2(
            input, frames, stringCount, re, im, cr, ci, drive,
            stepCr, stepCi, stepDrive, accumEven, accumOdd, outputStride);
        return;
    }
#endif
    for (int string = 0; string < stringCount; string += kKernelWidth) {
        for (int half = 0; half < 2; ++half) {
            const int start = string + half * 4;
            float* output = half == 0 ? accumEven : accumOdd;
            F4 x = F4::load(re + start);
            F4 y = F4::load(im + start);
            const F4 c0 = F4::load(cr + start);
            const F4 s0 = F4::load(ci + start);
            const F4 d0 = F4::load(drive + start);
            const F4 dc = F4::load(stepCr + start);
            const F4 ds = F4::load(stepCi + start);
            const F4 dd = F4::load(stepDrive + start);
            for (int frame = 0; frame < frames; ++frame) {
                const F4 position = F4::set(float(frame + 1));
                const F4 c = c0 + dc * position;
                const F4 s = s0 + ds * position;
                const F4 d = d0 + dd * position;
                const F4 excitation = F4::set(input[frame]);
                const F4 nextX = x * c - y * s + excitation * d;
                y = x * s + y * c;
                x = nextX;
                float* out = output + frame * outputStride;
                (F4::load(out) + y).store(out);
            }
            x.store(re + start);
            y.store(im + start);
        }
    }
}


void processNoiseBandsScalar(
    NoiseBandState* bands, int bandCount, int frames,
    const float* envelope, const float* pan, int bandStride,
    float* outputLeft, float* outputRight) noexcept {
    if (!validNoiseArgs(bands, bandCount, frames, envelope, pan,
                        bandStride, outputLeft, outputRight))
        return;
    for (int frame = 0; frame < frames; ++frame) {
        float left = 0.f;
        float right = 0.f;
        const float* frameEnvelope = envelope + frame * bandStride;
        const float* framePan = pan + frame * bandStride;
        for (int band = 0; band < bandCount; ++band) {
            NoiseBandState& z = bands[band];
            if (z.b0 == 0.f)
                continue;
            z.rng ^= z.rng << 13;
            z.rng ^= z.rng >> 17;
            z.rng ^= z.rng << 5;
            const float input = float(z.rng / 2147483648.0 - 1.0);
            const float y = z.b0 * (input - z.x2) - z.a1 * z.y1 - z.a2 * z.y2;
            z.x2 = z.x1;
            z.x1 = input;
            z.y2 = z.y1;
            z.y1 = y;
            const float noise = y * frameEnvelope[band];
            const float balance = framePan[band];
            const float norm = 1.f / std::sqrt(1.f + balance * balance);
            left += noise * (1.f - balance) * norm;
            right += noise * (1.f + balance) * norm;
        }
        outputLeft[frame] = left;
        outputRight[frame] = right;
    }
}

void processNoiseBands(
    NoiseBandState* bands, int bandCount, int frames,
    const float* envelope, const float* pan, int bandStride,
    float* outputLeft, float* outputRight) noexcept {
    if (!validNoiseArgs(bands, bandCount, frames, envelope, pan,
                        bandStride, outputLeft, outputRight))
        return;
#if defined(FMVST_HAS_AVX2_OBJECT)
    if (useAvx2Fma() && bandCount >= 8) {
        fmvst_process_noise_bands_avx2(
            bands, bandCount, frames, envelope, pan, bandStride,
            outputLeft, outputRight);
        return;
    }
#endif
    processNoiseBandsScalar(
        bands, bandCount, frames, envelope, pan, bandStride,
        outputLeft, outputRight);
}

void renderPartialEnvelopeBankScalar(
    int partialCount, int frames,
    const float* amplitudeBase, const float* amplitudeDelta,
    const float* fraction, const float* commonEnvelope, const float* killGain,
    float masterGain, bool damping,
    float* damperState, const float* damperStep,
    float* output, int outputStride) noexcept {
    if (!validPartialEnvelopeArgs(
            partialCount, frames, amplitudeBase, amplitudeDelta,
            fraction, commonEnvelope, killGain, damperState, damperStep,
            output, outputStride))
        return;
    for (int partial = 0; partial < partialCount; ++partial) {
        float release = damperState[partial];
        for (int frame = 0; frame < frames; ++frame) {
            const float amplitude = amplitudeBase[partial] +
                amplitudeDelta[partial] * fraction[frame];
            float value = commonEnvelope[frame] * amplitude * masterGain;
            value *= damping ? release : 1.f;
            value *= killGain[frame];
            output[frame * outputStride + partial] = value;
            if (damping)
                release *= damperStep[partial];
        }
        if (damping)
            damperState[partial] = release;
    }
}

void renderPartialEnvelopeBank(
    int partialCount, int frames,
    const float* amplitudeBase, const float* amplitudeDelta,
    const float* fraction, const float* commonEnvelope, const float* killGain,
    float masterGain, bool damping,
    float* damperState, const float* damperStep,
    float* output, int outputStride) noexcept {
    if (!validPartialEnvelopeArgs(
            partialCount, frames, amplitudeBase, amplitudeDelta,
            fraction, commonEnvelope, killGain, damperState, damperStep,
            output, outputStride))
        return;
#if defined(FMVST_HAS_AVX2_OBJECT)
    if (useAvx2Fma() && (partialCount % kKernelWidth) == 0) {
        fmvst_render_partial_envelopes_avx2(
            partialCount, frames, amplitudeBase, amplitudeDelta,
            fraction, commonEnvelope, killGain, masterGain, damping,
            damperState, damperStep, output, outputStride);
        return;
    }
#endif
    renderPartialEnvelopeBankScalar(
        partialCount, frames, amplitudeBase, amplitudeDelta,
        fraction, commonEnvelope, killGain, masterGain, damping,
        damperState, damperStep, output, outputStride);
}


} // namespace fmvst::dsp
