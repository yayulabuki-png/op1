#include <immintrin.h>
#include <cmath>
#include "SimdKernels.h"

extern "C" void fmvst_render_oscillator_bank_avx2(
    float* re, float* im,
    const float* cr, const float* ci,
    const float* gl, const float* gr,
    const float* baseGain, const int* partialIndex,
    const float* partialEnvelope, int partialStride,
    int oscillatorCount, int frames,
    float* accumLeft, float* accumRight, int outputStride) noexcept {
    for (int oscillator = 0; oscillator < oscillatorCount; oscillator += 8) {
        const __m256 x0 = _mm256_loadu_ps(re + oscillator);
        const __m256 y0 = _mm256_loadu_ps(im + oscillator);
        const __m256 c = _mm256_loadu_ps(cr + oscillator);
        const __m256 s = _mm256_loadu_ps(ci + oscillator);
        const __m256 panL = _mm256_loadu_ps(gl + oscillator);
        const __m256 panR = _mm256_loadu_ps(gr + oscillator);
        const __m256 base = _mm256_loadu_ps(baseGain + oscillator);

        alignas(32) int gatherIndex[8];
        alignas(32) int validLane[8];
        for (int lane = 0; lane < 8; ++lane) {
            const int partial = partialIndex[oscillator + lane];
            validLane[lane] = partial >= 0 ? -1 : 0;
            gatherIndex[lane] = partial >= 0 ? partial : 0;
        }
        const __m256i indices = _mm256_load_si256(
            reinterpret_cast<const __m256i*>(gatherIndex));
        const __m256 mask = _mm256_castsi256_ps(_mm256_load_si256(
            reinterpret_cast<const __m256i*>(validLane)));

        __m256 x = x0;
        __m256 y = y0;
        for (int frame = 0; frame < frames; ++frame) {
            const __m256 gathered = _mm256_i32gather_ps(
                partialEnvelope + frame * partialStride, indices, 4);
            const __m256 gain = _mm256_mul_ps(
                _mm256_and_ps(gathered, mask), base);
            // FMA3 reduces the recurrence to two fused operations per sample.
            const __m256 nextX = _mm256_fnmadd_ps(
                y, s, _mm256_mul_ps(x, c));
            const __m256 nextY = _mm256_fmadd_ps(
                x, s, _mm256_mul_ps(y, c));
            x = nextX;
            y = nextY;

            float* outL = accumLeft + frame * outputStride;
            float* outR = accumRight + frame * outputStride;
            const __m256 leftGain = _mm256_mul_ps(gain, panL);
            const __m256 rightGain = _mm256_mul_ps(gain, panR);
            const __m256 left = _mm256_loadu_ps(outL);
            const __m256 right = _mm256_loadu_ps(outR);
            _mm256_storeu_ps(outL, _mm256_fmadd_ps(y, leftGain, left));
            _mm256_storeu_ps(outR, _mm256_fmadd_ps(y, rightGain, right));
        }
        _mm256_storeu_ps(re + oscillator, x);
        _mm256_storeu_ps(im + oscillator, y);
    }
    _mm256_zeroupper();
}

extern "C" void fmvst_process_sympathetic_bank_avx2(
    const float* input, int frames, int stringCount,
    float* re, float* im,
    const float* cr, const float* ci, const float* drive,
    const float* stepCr, const float* stepCi, const float* stepDrive,
    float* accumEven, float* accumOdd, int outputStride) noexcept {
    for (int string = 0; string < stringCount; string += 8) {
        __m256 x = _mm256_loadu_ps(re + string);
        __m256 y = _mm256_loadu_ps(im + string);
        const __m256 c0 = _mm256_loadu_ps(cr + string);
        const __m256 s0 = _mm256_loadu_ps(ci + string);
        const __m256 d0 = _mm256_loadu_ps(drive + string);
        const __m256 dc = _mm256_loadu_ps(stepCr + string);
        const __m256 ds = _mm256_loadu_ps(stepCi + string);
        const __m256 dd = _mm256_loadu_ps(stepDrive + string);

        for (int frame = 0; frame < frames; ++frame) {
            const __m256 position = _mm256_set1_ps(float(frame + 1));
            const __m256 c = _mm256_fmadd_ps(dc, position, c0);
            const __m256 s = _mm256_fmadd_ps(ds, position, s0);
            const __m256 d = _mm256_fmadd_ps(dd, position, d0);
            const __m256 excitation = _mm256_set1_ps(input[frame]);
            const __m256 nextX = _mm256_fmadd_ps(
                excitation, d,
                _mm256_fnmadd_ps(y, s, _mm256_mul_ps(x, c)));
            const __m256 nextY = _mm256_fmadd_ps(
                x, s, _mm256_mul_ps(y, c));
            x = nextX;
            y = nextY;

            float* outEven = accumEven + frame * outputStride;
            float* outOdd = accumOdd + frame * outputStride;
            const __m128 yLow = _mm256_castps256_ps128(y);
            const __m128 yHigh = _mm256_extractf128_ps(y, 1);
            _mm_storeu_ps(outEven, _mm_add_ps(_mm_loadu_ps(outEven), yLow));
            _mm_storeu_ps(outOdd, _mm_add_ps(_mm_loadu_ps(outOdd), yHigh));
        }
        _mm256_storeu_ps(re + string, x);
        _mm256_storeu_ps(im + string, y);
    }
    _mm256_zeroupper();
}


extern "C" void fmvst_render_body_modes_avx2(
    int modeCount, int frames,
    float* re, float* im,
    const float* cr, const float* ci,
    const float* panLeft, const float* panRight, const float* envelope,
    float* accumLeft, float* accumRight, int outputStride) noexcept {
    for (int mode = 0; mode < modeCount; mode += 8) {
        __m256 x = _mm256_loadu_ps(re + mode);
        __m256 y = _mm256_loadu_ps(im + mode);
        const __m256 c = _mm256_loadu_ps(cr + mode);
        const __m256 s = _mm256_loadu_ps(ci + mode);
        const __m256 leftPan = _mm256_loadu_ps(panLeft + mode);
        const __m256 rightPan = _mm256_loadu_ps(panRight + mode);

        for (int frame = 0; frame < frames; ++frame) {
            const __m256 scaled = _mm256_mul_ps(
                y, _mm256_set1_ps(envelope[frame]));
            float* outLeft = accumLeft + frame * outputStride;
            float* outRight = accumRight + frame * outputStride;
            _mm256_storeu_ps(outLeft, _mm256_fmadd_ps(
                scaled, leftPan, _mm256_loadu_ps(outLeft)));
            _mm256_storeu_ps(outRight, _mm256_fmadd_ps(
                scaled, rightPan, _mm256_loadu_ps(outRight)));

            const __m256 nextX = _mm256_fnmadd_ps(
                y, s, _mm256_mul_ps(x, c));
            const __m256 nextY = _mm256_fmadd_ps(
                x, s, _mm256_mul_ps(y, c));
            x = nextX;
            y = nextY;
        }
        _mm256_storeu_ps(re + mode, x);
        _mm256_storeu_ps(im + mode, y);
    }
    _mm256_zeroupper();
}



static inline float fmvst_noise_random(uint32_t& state) noexcept {
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    return float(state / 2147483648.0 - 1.0);
}

extern "C" void fmvst_process_noise_bands_avx2(
    fmvst::dsp::NoiseBandState* bands, int bandCount, int frames,
    const float* envelope, const float* pan, int bandStride,
    float* outputLeft, float* outputRight) noexcept {
    if (bandCount < 8) {
        for (int frame = 0; frame < frames; ++frame) {
            float left = 0.f;
            float right = 0.f;
            for (int band = 0; band < bandCount; ++band) {
                auto& z = bands[band];
                const float input = fmvst_noise_random(z.rng);
                const float y = z.b0 * (input - z.x2) - z.a1 * z.y1 - z.a2 * z.y2;
                z.x2 = z.x1;
                z.x1 = input;
                z.y2 = z.y1;
                z.y1 = y;
                const float noise = y * envelope[frame * bandStride + band];
                const float balance = pan[frame * bandStride + band];
                const float norm = 1.f / std::sqrt(1.f + balance * balance);
                left += noise * (1.f - balance) * norm;
                right += noise * (1.f + balance) * norm;
            }
            outputLeft[frame] = left;
            outputRight[frame] = right;
        }
        _mm256_zeroupper();
        return;
    }

    alignas(32) float b0Values[8], a1Values[8], a2Values[8];
    alignas(32) float x1Values[8], x2Values[8], y1Values[8], y2Values[8];
    alignas(32) uint32_t randomValues[8];
    for (int lane = 0; lane < 8; ++lane) {
        const auto& z = bands[lane];
        b0Values[lane] = z.b0;
        a1Values[lane] = z.a1;
        a2Values[lane] = z.a2;
        x1Values[lane] = z.x1;
        x2Values[lane] = z.x2;
        y1Values[lane] = z.y1;
        y2Values[lane] = z.y2;
        randomValues[lane] = z.rng;
    }

    const __m256 b0 = _mm256_load_ps(b0Values);
    const __m256 a1 = _mm256_load_ps(a1Values);
    const __m256 a2 = _mm256_load_ps(a2Values);
    __m256 x1 = _mm256_load_ps(x1Values);
    __m256 x2 = _mm256_load_ps(x2Values);
    __m256 y1 = _mm256_load_ps(y1Values);
    __m256 y2 = _mm256_load_ps(y2Values);
    __m256i randomState = _mm256_load_si256(
        reinterpret_cast<const __m256i*>(randomValues));
    const __m256 randomHiScale = _mm256_set1_ps(1.0f / 32768.0f);
    const __m256 randomLoScale = _mm256_set1_ps(1.0f / 2147483648.0f);
    const __m256 one = _mm256_set1_ps(1.f);
    const __m256 zero = _mm256_setzero_ps();
    const __m256 activeMask = _mm256_cmp_ps(b0, zero, _CMP_NEQ_OQ);
    const __m256i activeBits = _mm256_castps_si256(activeMask);

    alignas(32) float laneLeft[8], laneRight[8];
    for (int frame = 0; frame < frames; ++frame) {
        __m256i nextRandomState = _mm256_xor_si256(
            randomState, _mm256_slli_epi32(randomState, 13));
        nextRandomState = _mm256_xor_si256(
            nextRandomState, _mm256_srli_epi32(nextRandomState, 17));
        nextRandomState = _mm256_xor_si256(
            nextRandomState, _mm256_slli_epi32(nextRandomState, 5));
        randomState = _mm256_blendv_epi8(
            randomState, nextRandomState, activeBits);

        // Split the uint32 into exact 16-bit halves. This preserves the
        // original double-to-float xorshift mapping, including values near 0.
        const __m256i highBits = _mm256_srli_epi32(randomState, 16);
        const __m256i lowBits = _mm256_and_si256(
            randomState, _mm256_set1_epi32(0xffff));
        const __m256 high = _mm256_cvtepi32_ps(highBits);
        const __m256 low = _mm256_cvtepi32_ps(lowBits);
        const __m256 randomBase = _mm256_sub_ps(
            _mm256_mul_ps(high, randomHiScale), one);
        const __m256 input = _mm256_fmadd_ps(
            low, randomLoScale, randomBase);

        const __m256 filterInput = _mm256_sub_ps(input, x2);
        __m256 filtered = _mm256_mul_ps(b0, filterInput);
        filtered = _mm256_sub_ps(filtered, _mm256_mul_ps(a1, y1));
        filtered = _mm256_sub_ps(filtered, _mm256_mul_ps(a2, y2));

        x2 = _mm256_blendv_ps(x2, x1, activeMask);
        x1 = _mm256_blendv_ps(x1, input, activeMask);
        y2 = _mm256_blendv_ps(y2, y1, activeMask);
        y1 = _mm256_blendv_ps(y1, filtered, activeMask);

        const __m256 frameEnvelope = _mm256_loadu_ps(
            envelope + frame * bandStride);
        const __m256 balance = _mm256_loadu_ps(pan + frame * bandStride);
        const __m256 normSquared = _mm256_add_ps(
            one, _mm256_mul_ps(balance, balance));
        // Refine AVX2's fast reciprocal-square-root estimate once. This keeps
        // scalar-reference parity while avoiding the per-frame vector divide.
        __m256 norm = _mm256_rsqrt_ps(normSquared);
        const __m256 halfNormSquared = _mm256_mul_ps(
            normSquared, _mm256_set1_ps(0.5f));
        const __m256 correction = _mm256_fnmadd_ps(
            halfNormSquared, _mm256_mul_ps(norm, norm),
            _mm256_set1_ps(1.5f));
        norm = _mm256_mul_ps(norm, correction);
        const __m256 noise = _mm256_mul_ps(filtered, frameEnvelope);
        const __m256 left = _mm256_mul_ps(
            _mm256_mul_ps(noise, _mm256_sub_ps(one, balance)), norm);
        const __m256 right = _mm256_mul_ps(
            _mm256_mul_ps(noise, _mm256_add_ps(one, balance)), norm);
        _mm256_store_ps(laneLeft, left);
        _mm256_store_ps(laneRight, right);

        float sumLeft = 0.f;
        float sumRight = 0.f;
        for (int lane = 0; lane < 8; ++lane) {
            sumLeft += laneLeft[lane];
            sumRight += laneRight[lane];
        }
        for (int band = 8; band < bandCount; ++band) {
            auto& z = bands[band];
            if (z.b0 == 0.f)
                continue;
            const float scalarInput = fmvst_noise_random(z.rng);
            const float y = z.b0 * (scalarInput - z.x2) -
                            z.a1 * z.y1 - z.a2 * z.y2;
            z.x2 = z.x1;
            z.x1 = scalarInput;
            z.y2 = z.y1;
            z.y1 = y;
            const float scalarNoise = y * envelope[frame * bandStride + band];
            const float scalarPan = pan[frame * bandStride + band];
            const float scalarNorm = 1.f /
                std::sqrt(1.f + scalarPan * scalarPan);
            sumLeft += scalarNoise * (1.f - scalarPan) * scalarNorm;
            sumRight += scalarNoise * (1.f + scalarPan) * scalarNorm;
        }
        outputLeft[frame] = sumLeft;
        outputRight[frame] = sumRight;
    }

    _mm256_store_ps(x1Values, x1);
    _mm256_store_ps(x2Values, x2);
    _mm256_store_ps(y1Values, y1);
    _mm256_store_ps(y2Values, y2);
    _mm256_store_si256(
        reinterpret_cast<__m256i*>(randomValues), randomState);
    for (int lane = 0; lane < 8; ++lane) {
        auto& z = bands[lane];
        z.x1 = x1Values[lane];
        z.x2 = x2Values[lane];
        z.y1 = y1Values[lane];
        z.y2 = y2Values[lane];
        z.rng = randomValues[lane];
    }
    _mm256_zeroupper();
}



extern "C" void fmvst_render_partial_envelopes_avx2(
    int partialCount, int frames,
    const float* amplitudeBase, const float* amplitudeDelta,
    const float* fraction, const float* commonEnvelope, const float* killGain,
    float masterGain, bool damping,
    float* damperState, const float* damperStep,
    float* output, int outputStride) noexcept {
    const __m256 master = _mm256_set1_ps(masterGain);
    const __m256 one = _mm256_set1_ps(1.f);
    for (int partial = 0; partial < partialCount; partial += 8) {
        const __m256 base = _mm256_loadu_ps(amplitudeBase + partial);
        const __m256 delta = _mm256_loadu_ps(amplitudeDelta + partial);
        __m256 release = damping
            ? _mm256_loadu_ps(damperState + partial) : one;
        const __m256 step = damping
            ? _mm256_loadu_ps(damperStep + partial) : one;
        for (int frame = 0; frame < frames; ++frame) {
            const __m256 blend = _mm256_set1_ps(fraction[frame]);
            const __m256 amplitude = _mm256_add_ps(
                base, _mm256_mul_ps(delta, blend));
            __m256 value = _mm256_mul_ps(
                _mm256_set1_ps(commonEnvelope[frame]), amplitude);
            value = _mm256_mul_ps(value, master);
            value = _mm256_mul_ps(value, release);
            value = _mm256_mul_ps(
                value, _mm256_set1_ps(killGain[frame]));
            _mm256_storeu_ps(output + frame * outputStride + partial, value);
            if (damping)
                release = _mm256_mul_ps(release, step);
        }
        if (damping)
            _mm256_storeu_ps(damperState + partial, release);
    }
    _mm256_zeroupper();
}
