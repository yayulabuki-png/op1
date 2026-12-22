#include <immintrin.h>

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
            gatherIndex[lane] = partial >= 0 ? partial * partialStride : 0;
        }
        const __m256i indices = _mm256_load_si256(
            reinterpret_cast<const __m256i*>(gatherIndex));
        const __m256 mask = _mm256_castsi256_ps(_mm256_load_si256(
            reinterpret_cast<const __m256i*>(validLane)));

        __m256 x = x0;
        __m256 y = y0;
        for (int frame = 0; frame < frames; ++frame) {
            const __m256 gathered = _mm256_i32gather_ps(
                partialEnvelope + frame, indices, 4);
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
