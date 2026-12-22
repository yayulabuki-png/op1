#include "src/dsp/SimdKernels.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace {
int failures = 0;

void check(bool condition, const char* message) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        ++failures;
    }
}

bool closeEnough(float a, float b, float tolerance = 2.0e-5f) {
    return std::isfinite(a) && std::isfinite(b) &&
           std::fabs(a - b) <= tolerance * std::max(1.f, std::fabs(b));
}
}

int main() {
    using namespace fmvst::dsp;
    std::printf("SIMD backend: %s\n", backendName());
    check(backendName() != nullptr && std::strlen(backendName()) > 0,
          "a runtime SIMD backend is selected");

    constexpr int kOscillators = 24;
    constexpr int kFrames = 17;
    constexpr int kPartials = 5;
    float re[kOscillators] {}, im[kOscillators] {};
    float cr[kOscillators] {}, ci[kOscillators] {};
    float gl[kOscillators] {}, gr[kOscillators] {}, baseGain[kOscillators] {};
    int partialIndex[kOscillators] {};
    float envelope[kPartials][kChunk] {};
    float actualLeft[kChunk][kKernelWidth] {};
    float actualRight[kChunk][kKernelWidth] {};
    float expectedLeft[kChunk][kKernelWidth] {};
    float expectedRight[kChunk][kKernelWidth] {};
    float expectedRe[kOscillators] {}, expectedIm[kOscillators] {};

    for (int partial = 0; partial < kPartials; ++partial)
        for (int frame = 0; frame < kChunk; ++frame)
            envelope[partial][frame] = 0.25f + 0.015f * partial + 0.003f * frame;

    for (int i = 0; i < kOscillators; ++i) {
        const float phase = 0.07f * float(i + 1);
        const float angle = 0.013f * float(i + 2);
        re[i] = expectedRe[i] = std::cos(phase);
        im[i] = expectedIm[i] = std::sin(phase);
        cr[i] = std::cos(angle);
        ci[i] = std::sin(angle);
        gl[i] = 0.55f + 0.01f * float(i);
        gr[i] = 1.45f - 0.01f * float(i);
        baseGain[i] = 0.2f + 0.025f * float(i);
        partialIndex[i] = (i % 7 == 0) ? -1 : i % kPartials;
    }

    for (int oscillator = 0; oscillator < kOscillators; oscillator += kKernelWidth) {
        for (int frame = 0; frame < kFrames; ++frame) {
            for (int lane = 0; lane < kKernelWidth; ++lane) {
                const int index = oscillator + lane;
                const int partial = partialIndex[index];
                const float gain = partial >= 0
                    ? envelope[partial][frame] * baseGain[index] : 0.f;
                const float x = expectedRe[index];
                const float y = expectedIm[index];
                expectedRe[index] = x * cr[index] - y * ci[index];
                expectedIm[index] = x * ci[index] + y * cr[index];
                expectedLeft[frame][lane] += expectedIm[index] * gl[index] * gain;
                expectedRight[frame][lane] += expectedIm[index] * gr[index] * gain;
            }
        }
    }

    renderOscillatorBank(
        re, im, cr, ci, gl, gr, baseGain, partialIndex, &envelope[0][0],
        kChunk, kOscillators, kFrames, &actualLeft[0][0],
        &actualRight[0][0], kKernelWidth);

    bool oscillatorMatch = true;
    for (int i = 0; i < kOscillators; ++i)
        oscillatorMatch = oscillatorMatch && closeEnough(re[i], expectedRe[i])
                          && closeEnough(im[i], expectedIm[i]);
    for (int frame = 0; frame < kFrames; ++frame)
        for (int lane = 0; lane < kKernelWidth; ++lane)
            oscillatorMatch = oscillatorMatch &&
                closeEnough(actualLeft[frame][lane], expectedLeft[frame][lane]) &&
                closeEnough(actualRight[frame][lane], expectedRight[frame][lane]);
    check(oscillatorMatch, "AVX2/FMA3 oscillator kernel matches scalar reference");

    constexpr int kStrings = 24;
    float input[kChunk] {};
    float resonatorRe[kStrings] {}, resonatorIm[kStrings] {};
    float resonatorCr[kStrings] {}, resonatorCi[kStrings] {}, drive[kStrings] {};
    float stepCr[kStrings] {}, stepCi[kStrings] {}, stepDrive[kStrings] {};
    float actualEven[kChunk][kResonatorAccumWidth] {}, actualOdd[kChunk][kResonatorAccumWidth] {};
    float expectedEven[kChunk][kResonatorAccumWidth] {}, expectedOdd[kChunk][kResonatorAccumWidth] {};
    float expectedResonatorRe[kStrings] {}, expectedResonatorIm[kStrings] {};
    for (int frame = 0; frame < kFrames; ++frame)
        input[frame] = 0.18f * std::sin(0.11f * float(frame + 1));
    for (int i = 0; i < kStrings; ++i) {
        resonatorRe[i] = expectedResonatorRe[i] = 0.004f * float(i + 1);
        resonatorIm[i] = expectedResonatorIm[i] = -0.002f * float(i + 1);
        resonatorCr[i] = 0.995f - 0.0001f * float(i);
        resonatorCi[i] = 0.012f + 0.0002f * float(i);
        drive[i] = 0.0008f + 0.00001f * float(i);
        stepCr[i] = -0.000001f;
        stepCi[i] = 0.0000005f;
        stepDrive[i] = 0.0000002f;
    }

    for (int string = 0; string < kStrings; string += kKernelWidth) {
        for (int half = 0; half < 2; ++half) {
            float (*expected)[kResonatorAccumWidth] =
                half == 0 ? expectedEven : expectedOdd;
            const int start = string + half * 4;
            for (int frame = 0; frame < kFrames; ++frame) {
                const float position = float(frame + 1);
                for (int lane = 0; lane < kResonatorAccumWidth; ++lane) {
                    const int index = start + lane;
                    const float c = resonatorCr[index] + stepCr[index] * position;
                    const float s = resonatorCi[index] + stepCi[index] * position;
                    const float d = drive[index] + stepDrive[index] * position;
                    const float x = expectedResonatorRe[index];
                    const float y = expectedResonatorIm[index];
                    expectedResonatorRe[index] =
                        x * c - y * s + input[frame] * d;
                    expectedResonatorIm[index] = x * s + y * c;
                    expected[frame][lane] += expectedResonatorIm[index];
                }
            }
        }
    }

    processSympatheticBank(
        input, kFrames, kStrings, resonatorRe, resonatorIm,
        resonatorCr, resonatorCi, drive, stepCr, stepCi, stepDrive,
        &actualEven[0][0], &actualOdd[0][0], kResonatorAccumWidth);

    bool resonatorMatch = true;
    for (int i = 0; i < kStrings; ++i)
        resonatorMatch = resonatorMatch &&
            closeEnough(resonatorRe[i], expectedResonatorRe[i]) &&
            closeEnough(resonatorIm[i], expectedResonatorIm[i]);
    for (int frame = 0; frame < kFrames; ++frame)
        for (int lane = 0; lane < kResonatorAccumWidth; ++lane)
            resonatorMatch = resonatorMatch &&
                closeEnough(actualEven[frame][lane], expectedEven[frame][lane]) &&
                closeEnough(actualOdd[frame][lane], expectedOdd[frame][lane]);
    check(resonatorMatch, "AVX2/FMA3 sympathetic kernel matches scalar reference");

    if (failures != 0) {
        std::fprintf(stderr, "%d SIMD test(s) failed\n", failures);
        return 1;
    }
    std::puts("all SIMD kernel tests passed");
    return 0;
}
