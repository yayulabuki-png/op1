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
#if defined(FMVST_EXPECT_SIMD_FALLBACK)
    check(!avx2FmaActive(), "fallback test does not execute AVX2/FMA3 instructions");
#endif

    constexpr int kOscillators = 24;
    constexpr int kFrames = 17;
    constexpr int kPartials = 5;
    float re[kOscillators] {}, im[kOscillators] {};
    float cr[kOscillators] {}, ci[kOscillators] {};
    float gl[kOscillators] {}, gr[kOscillators] {}, baseGain[kOscillators] {};
    int partialIndex[kOscillators] {};
    float envelope[fmvst::kChunk][kPartials] {};
    float actualLeft[fmvst::kChunk][kKernelWidth] {};
    float actualRight[fmvst::kChunk][kKernelWidth] {};
    float expectedLeft[fmvst::kChunk][kKernelWidth] {};
    float expectedRight[fmvst::kChunk][kKernelWidth] {};
    float expectedRe[kOscillators] {}, expectedIm[kOscillators] {};

    for (int partial = 0; partial < kPartials; ++partial)
        for (int frame = 0; frame < fmvst::kChunk; ++frame)
            envelope[frame][partial] = 0.25f + 0.015f * partial + 0.003f * frame;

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
                    ? envelope[frame][partial] * baseGain[index] : 0.f;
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
        kPartials, kOscillators, kFrames, &actualLeft[0][0],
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
    float input[fmvst::kChunk] {};
    float resonatorRe[kStrings] {}, resonatorIm[kStrings] {};
    float resonatorCr[kStrings] {}, resonatorCi[kStrings] {}, drive[kStrings] {};
    float stepCr[kStrings] {}, stepCi[kStrings] {}, stepDrive[kStrings] {};
    float actualEven[fmvst::kChunk][kResonatorAccumWidth] {}, actualOdd[fmvst::kChunk][kResonatorAccumWidth] {};
    float expectedEven[fmvst::kChunk][kResonatorAccumWidth] {}, expectedOdd[fmvst::kChunk][kResonatorAccumWidth] {};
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
    check(resonatorMatch, "SIMD sympathetic kernel matches scalar reference");

    constexpr int kBodyModes = 24;
    float bodyRe[kBodyModes] {}, bodyIm[kBodyModes] {};
    float bodyCr[kBodyModes] {}, bodyCi[kBodyModes] {};
    float panLeft[kBodyModes] {}, panRight[kBodyModes] {};
    float noteEnvelope[fmvst::kChunk] {};
    float actualBodyLeft[fmvst::kChunk][kKernelWidth] {};
    float actualBodyRight[fmvst::kChunk][kKernelWidth] {};
    float expectedBodyLeft[fmvst::kChunk][kKernelWidth] {};
    float expectedBodyRight[fmvst::kChunk][kKernelWidth] {};
    float expectedBodyRe[kBodyModes] {}, expectedBodyIm[kBodyModes] {};
    for (int frame = 0; frame < kFrames; ++frame)
        noteEnvelope[frame] = 0.18f + 0.012f * float(frame);
    for (int mode = 0; mode < kBodyModes; ++mode) {
        const float phase = 0.023f * float(mode + 2);
        const float angle = 0.004f + 0.0003f * float(mode);
        bodyRe[mode] = expectedBodyRe[mode] = 0.03f * std::cos(phase);
        bodyIm[mode] = expectedBodyIm[mode] = 0.03f * std::sin(phase);
        bodyCr[mode] = std::cos(angle);
        bodyCi[mode] = std::sin(angle);
        panLeft[mode] = 0.42f + 0.009f * float(mode);
        panRight[mode] = 1.58f - 0.009f * float(mode);
    }

    for (int mode = 0; mode < kBodyModes; ++mode) {
        for (int frame = 0; frame < kFrames; ++frame) {
            const float x = expectedBodyRe[mode];
            const float y = expectedBodyIm[mode];
            const float output = y * noteEnvelope[frame];
            expectedBodyLeft[frame][mode % kKernelWidth] +=
                output * panLeft[mode];
            expectedBodyRight[frame][mode % kKernelWidth] +=
                output * panRight[mode];
            expectedBodyRe[mode] = x * bodyCr[mode] - y * bodyCi[mode];
            expectedBodyIm[mode] = x * bodyCi[mode] + y * bodyCr[mode];
        }
    }

    renderBodyModes(
        kBodyModes, kFrames, bodyRe, bodyIm, bodyCr, bodyCi,
        panLeft, panRight, noteEnvelope,
        &actualBodyLeft[0][0], &actualBodyRight[0][0], kKernelWidth);

    bool bodyMatch = true;
    for (int mode = 0; mode < kBodyModes; ++mode)
        bodyMatch = bodyMatch && closeEnough(bodyRe[mode], expectedBodyRe[mode])
                    && closeEnough(bodyIm[mode], expectedBodyIm[mode]);
    for (int frame = 0; frame < kFrames; ++frame)
        for (int lane = 0; lane < kKernelWidth; ++lane)
            bodyMatch = bodyMatch &&
                closeEnough(actualBodyLeft[frame][lane], expectedBodyLeft[frame][lane]) &&
                closeEnough(actualBodyRight[frame][lane], expectedBodyRight[frame][lane]);
    check(bodyMatch, "SIMD body-mode resonator kernel matches scalar reference");


    constexpr int kNoiseBands = 10;
    NoiseBandState actualNoise[kNoiseBands] {};
    NoiseBandState expectedNoise[kNoiseBands] {};
    float noiseEnvelope[kFrames][kNoiseBands] {};
    float noisePan[kFrames][kNoiseBands] {};
    float actualNoiseLeft[kFrames] {}, actualNoiseRight[kFrames] {};
    float expectedNoiseLeft[kFrames] {}, expectedNoiseRight[kFrames] {};
    for (int band = 0; band < kNoiseBands; ++band) {
        NoiseBandState state {};
        state.b0 = 0.018f + 0.0007f * float(band);
        state.a1 = -1.62f + 0.008f * float(band);
        state.a2 = 0.71f - 0.006f * float(band);
        state.x1 = 0.01f * float(band + 1);
        state.x2 = -0.006f * float(band + 1);
        state.y1 = 0.004f * float(band + 1);
        state.y2 = -0.003f * float(band + 1);
        state.rng = 0x9e3779b9u * uint32_t(band + 1) | 1u;
        if (band == 6) {
            state = {};
            state.rng = 0x1234567u;
        }
        actualNoise[band] = expectedNoise[band] = state;
    }
    for (int frame = 0; frame < kFrames; ++frame) {
        for (int band = 0; band < kNoiseBands; ++band) {
            noiseEnvelope[frame][band] =
                0.08f + 0.004f * float(band) + 0.001f * float(frame);
            noisePan[frame][band] =
                -0.72f + 0.14f * float(band) + 0.003f * float(frame);
        }
    }
    processNoiseBandsScalar(
        expectedNoise, kNoiseBands, kFrames, &noiseEnvelope[0][0],
        &noisePan[0][0], kNoiseBands, expectedNoiseLeft, expectedNoiseRight);
    processNoiseBands(
        actualNoise, kNoiseBands, kFrames, &noiseEnvelope[0][0],
        &noisePan[0][0], kNoiseBands, actualNoiseLeft, actualNoiseRight);

    bool noiseMatch = true;
    for (int band = 0; band < kNoiseBands; ++band) {
        noiseMatch = noiseMatch &&
            actualNoise[band].rng == expectedNoise[band].rng &&
            closeEnough(actualNoise[band].x1, expectedNoise[band].x1, 2.0e-6f) &&
            closeEnough(actualNoise[band].x2, expectedNoise[band].x2, 2.0e-6f) &&
            closeEnough(actualNoise[band].y1, expectedNoise[band].y1, 2.0e-6f) &&
            closeEnough(actualNoise[band].y2, expectedNoise[band].y2, 2.0e-6f);
    }
    for (int frame = 0; frame < kFrames; ++frame) {
        noiseMatch = noiseMatch &&
            closeEnough(actualNoiseLeft[frame], expectedNoiseLeft[frame], 2.0e-6f) &&
            closeEnough(actualNoiseRight[frame], expectedNoiseRight[frame], 2.0e-6f);
    }
    check(noiseMatch, "AVX2/FMA3 noise-band filter matches scalar reference");


    constexpr int kEnvelopePartials = 24;
    float amplitudeBase[kEnvelopePartials] {};
    float amplitudeDelta[kEnvelopePartials] {};
    float envelopeFraction[kFrames] {};
    float commonEnvelope[kFrames] {};
    float killGain[kFrames] {};
    float damperStep[kEnvelopePartials] {};
    float actualDamper[kEnvelopePartials] {};
    float expectedDamper[kEnvelopePartials] {};
    float actualPartialEnvelope[kFrames][kEnvelopePartials] {};
    float expectedPartialEnvelope[kFrames][kEnvelopePartials] {};
    for (int partial = 0; partial < kEnvelopePartials; ++partial) {
        amplitudeBase[partial] = 0.18f + 0.009f * float(partial);
        amplitudeDelta[partial] = -0.035f + 0.0012f * float(partial);
        damperStep[partial] = 0.996f - 0.00003f * float(partial);
        actualDamper[partial] = expectedDamper[partial] =
            0.92f + 0.002f * float(partial);
    }
    for (int frame = 0; frame < kFrames; ++frame) {
        envelopeFraction[frame] = 0.03f * float(frame);
        commonEnvelope[frame] = 0.91f - 0.012f * float(frame);
        killGain[frame] = 1.f - 0.008f * float(frame);
    }
    constexpr float kEnvelopeMasterGain = 0.73f;
    for (int partial = 0; partial < kEnvelopePartials; ++partial) {
        for (int frame = 0; frame < kFrames; ++frame) {
            const float amplitude = amplitudeBase[partial] +
                amplitudeDelta[partial] * envelopeFraction[frame];
            float value = commonEnvelope[frame] * amplitude * kEnvelopeMasterGain;
            value *= expectedDamper[partial];
            value *= killGain[frame];
            expectedPartialEnvelope[frame][partial] = value;
            expectedDamper[partial] *= damperStep[partial];
        }
    }
    renderPartialEnvelopeBank(
        kEnvelopePartials, kFrames, amplitudeBase, amplitudeDelta,
        envelopeFraction, commonEnvelope, killGain, kEnvelopeMasterGain, true,
        actualDamper, damperStep, &actualPartialEnvelope[0][0],
        kEnvelopePartials);
    bool partialEnvelopeMatch = true;
    for (int partial = 0; partial < kEnvelopePartials; ++partial) {
        partialEnvelopeMatch = partialEnvelopeMatch &&
            closeEnough(actualDamper[partial], expectedDamper[partial], 2.0e-6f);
    }
    for (int frame = 0; frame < kFrames; ++frame) {
        for (int partial = 0; partial < kEnvelopePartials; ++partial) {
            partialEnvelopeMatch = partialEnvelopeMatch &&
                closeEnough(actualPartialEnvelope[frame][partial],
                            expectedPartialEnvelope[frame][partial], 2.0e-6f);
        }
    }
    check(partialEnvelopeMatch,
          "AVX2/FMA3 partial-envelope kernel matches scalar reference");

    // With damping bypassed, the release-state array must remain untouched.
    float dryDamper[kEnvelopePartials] {};
    float dryDamperBefore[kEnvelopePartials] {};
    float dryEnvelope[kFrames][kEnvelopePartials] {};
    for (int partial = 0; partial < kEnvelopePartials; ++partial)
        dryDamper[partial] = dryDamperBefore[partial] = 0.4f + 0.01f * partial;
    renderPartialEnvelopeBank(
        kEnvelopePartials, kFrames, amplitudeBase, amplitudeDelta,
        envelopeFraction, commonEnvelope, killGain, kEnvelopeMasterGain, false,
        dryDamper, damperStep, &dryEnvelope[0][0], kEnvelopePartials);
    for (int partial = 0; partial < kEnvelopePartials; ++partial) {
        check(closeEnough(dryDamper[partial], dryDamperBefore[partial]),
              "partial damper state is unchanged while damping is bypassed");
    }

    if (failures != 0) {
        std::fprintf(stderr, "%d SIMD test(s) failed\n", failures);
        return 1;
    }
    std::puts("all SIMD kernel tests passed");
    return 0;
}
