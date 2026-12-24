#include "src/engine/Piano.h"
#include "src/dsp/Effects.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>

namespace {
int failures = 0;
void check(bool condition, const char* message) {
    if (!condition) { std::fprintf(stderr, "FAIL: %s\n", message); ++failures; }
}
bool finiteBuffer(const float* values, int count) {
    for (int i = 0; i < count; ++i) if (!std::isfinite(values[i])) return false;
    return true;
}
}

int main() {
    using namespace fmvst;
    check(PianoModel::keys() == 88, "Meta Piano data contains all 88 keys");
    check(PianoModel::layers() == 4, "Meta Piano data contains four velocity layers");
    check(PianoModel::partials() == 128, "Meta Piano data contains 128 measured partial slots");
    check(PianoModel::envelopePoints() >= 24,
          "Meta Piano stores a dense, time-varying synthesized excitation envelope");
    check(PianoModel::partialPoints() >= 16,
          "Meta Piano stores time-varying partial trajectories");

    for (int note = 21; note <= 108; ++note) {
        for (int velocity : {1, 24, 32, 48, 64, 80, 96, 112, 127}) {
            const auto noteData = PianoModel::lookup(note, velocity);
            check(std::isfinite(noteData.cents) && std::isfinite(noteData.inharmonicity),
                  "Meta Piano pitch and stiffness measurements are finite");
            check(noteData.attack >= 0.003f && noteData.attack <= 0.18f,
                  "Meta Piano measured attack is clamped to the supported range");
            check(noteData.decayT20 > 0.f && std::isfinite(noteData.decayT20),
                  "Meta Piano measured decay is finite");
            bool hasPartial = false;
            for (int h = 0; h < PianoModel::partials(); ++h) {
                const auto& p = noteData.partial[h];
                check(std::isfinite(p.phase) && std::isfinite(p.secondaryPhase) && std::isfinite(p.beatCents) &&
                      std::isfinite(p.unisonLevel) && p.unisonLevel >= 0.f && p.unisonLevel <= 0.9f &&
                      std::isfinite(p.decayT20) && p.decayT20 >= 0.15f && p.decayT20 <= 18.f,
                      "Meta Piano measured partial phase, beat split and unison strength are finite");
                for (int point = 0; point < PianoModel::partialPoints(); ++point) {
                    check(std::isfinite(p.amplitude[point]) &&
                          std::isfinite(p.ratio[point]) && std::isfinite(p.stereo[point]),
                          "Meta Piano interpolated partial trajectory is finite");
                    hasPartial = hasPartial || p.amplitude[point] > 1e-7f;
                }
            }
            check(hasPartial, "every measured key/velocity pair has audible partial data");
        }
    }

    // Exact integer-note/velocity-layer lookups have one nonzero source weight.
    // Compare every interpolated field and curve to the selected generated source
    // data; this guards that skipping zero-weight sources preserves full lookup.
    constexpr int exactLayerVelocities[] = {16, 48, 80, 112};
    for (int key = 0; key < PianoModel::keys(); ++key) {
        const int note = PianoModel::midi(key);
        for (int layer = 0; layer < PianoModel::layers(); ++layer) {
            const auto& source = pianodata::kNotes[key][layer];
            const auto actual = PianoModel::lookup(note, exactLayerVelocities[layer]);
            const auto near = [](float a, float b) {
                return std::fabs(a - b) <= 2e-5f * std::max(1.f, std::fabs(b));
            };
            check(near(actual.cents, source.cents) &&
                  near(actual.inharmonicity, std::clamp(source.inharmonicity, 1e-7f, 0.03f)) &&
                  near(actual.attack, source.attack) &&
                  near(actual.decayT20, source.decayT20) &&
                  near(actual.rms, source.rms) &&
                  near(actual.sustainGain, source.sustainGain) &&
                  near(actual.stereoCorr, source.stereoCorr) &&
                  near(actual.stereoWidthDb, source.stereoWidthDb),
                  "single-source note scalars match generated measurement data");
            for (int point = 0; point < PianoModel::envelopePoints(); ++point)
                check(near(actual.envelope[point], source.envelope[point]),
                      "single-source envelope matches generated measurement data");
            for (int band = 0; band < PianoModel::noiseBands(); ++band) {
                for (int point = 0; point < PianoModel::partialPoints(); ++point) {
                    check(near(actual.noise[band][point], source.noise[band][point]),
                          "single-source noise amplitude matches generated data");
                    check(near(actual.noisePan[band][point], source.noisePan[band][point]),
                          "single-source noise pan matches generated data");
                }
            }
            for (int mode = 0; mode < PianoModel::bodyModes(); ++mode) {
                check(near(actual.bodyAmp[mode], source.bodyAmp[mode]),
                      "single-source body-mode amplitude matches generated data");
                check(near(actual.bodyPan[mode], source.bodyPan[mode]),
                      "single-source body-mode pan matches generated data");
            }
            for (int h = 0; h < PianoModel::partials(); ++h) {
                const auto& got = actual.partial[h];
                const auto& expected = source.partial[h];
                const float phaseDifference = std::remainder(
                    got.phase - expected.phase, 6.283185307179586f);
                const float secondaryPhaseDifference = std::remainder(
                    got.secondaryPhase - expected.secondaryPhase, 6.283185307179586f);
                check(std::fabs(phaseDifference) <= 2e-5f &&
                      std::fabs(secondaryPhaseDifference) <= 2e-5f &&
                      near(got.beatCents, expected.beatCents) &&
                      near(got.unisonLevel, expected.unisonLevel) &&
                      near(got.decayT20, expected.decayT20),
                      "single-source partial metadata matches generated data");
                float expectedPeak = 0.f;
                for (int point = 0; point < PianoModel::partialPoints(); ++point) {
                    check(near(got.amplitude[point], expected.amplitude[point]),
                          "single-source partial amplitude matches generated data");
                    check(near(got.ratio[point], expected.ratio[point]),
                          "single-source partial ratio matches generated data");
                    check(near(got.stereo[point], expected.stereo[point]),
                          "single-source partial stereo matches generated data");
                    expectedPeak = std::max(expectedPeak, expected.amplitude[point]);
                }
                check(near(got.peakAmplitude, expectedPeak),
                      "single-source cached peak matches generated partial curve");
            }
        }
    }

    // Generated source activity flags must match the legacy energy test for
    // every measured key, velocity layer, and partial curve.
    for (int key = 0; key < PianoModel::keys(); ++key) {
        for (int layer = 0; layer < PianoModel::layers(); ++layer) {
            const auto& sourceNote = pianodata::kNotes[key][layer];
            for (int h = 0; h < PianoModel::partials(); ++h) {
                float legacyCurveEnergy = 0.f;
                for (int point = 0; point < PianoModel::partialPoints(); ++point) {
                    const float amplitude = sourceNote.partial[h].amplitude[point];
                    legacyCurveEnergy += amplitude * amplitude;
                }
                check(sourceNote.partial[h].hasAmplitude ==
                          (legacyCurveEnergy > 1e-10f),
                      "generated partial activity flag matches legacy energy threshold");
            }
        }
    }

    const auto dynamicNote = PianoModel::lookup(60, 96);
    // The batched partial lookup must match the scalar curve helper at the
    // endpoints, every knot, and the midpoint of every segment.
    float batchedRatios[PianoModel::partials()] {};
    float batchedStereo[PianoModel::partials()] {};
    float batchedAmplitude[PianoModel::partials()] {};
    float batchedAmplitudeStereo[PianoModel::partials()] {};
    const auto checkBatchedCurves = [&](float seconds) {
        PianoModel::partialRatioAndStereo(
            dynamicNote, seconds, batchedRatios, batchedStereo);
        PianoModel::partialAmplitudeAndStereo(
            dynamicNote, seconds, batchedAmplitude, batchedAmplitudeStereo);
        for (int h = 0; h < PianoModel::partials(); ++h) {
            check(std::fabs(batchedRatios[h] -
                            PianoModel::partialRatio(dynamicNote, h, seconds)) <= 1e-7f,
                  "batched partial ratio matches independent curve interpolation");
            check(std::fabs(batchedStereo[h] -
                            PianoModel::partialStereo(dynamicNote, h, seconds)) <= 1e-7f,
                  "batched partial stereo matches independent curve interpolation");
            check(std::fabs(batchedAmplitude[h] -
                            PianoModel::partialAmplitude(dynamicNote, h, seconds)) <= 1e-7f,
                  "batched partial amplitude matches independent curve interpolation");
            check(std::fabs(batchedAmplitudeStereo[h] -
                            PianoModel::partialStereo(dynamicNote, h, seconds)) <= 1e-7f,
                  "batched amplitude/stereo helper preserves stereo interpolation");
        }
    };
    // Frequency updates can contain duplicate oscillator indices for unison.
    // The active-bank helper must match scalar interpolation for all represented
    // harmonics and must leave unrequested output slots untouched.
    constexpr int kFrequencyBankOscillators = PianoModel::partials() * 2 + 2;
    int frequencyBankIndices[kFrequencyBankOscillators];
    for (int h = 0; h < PianoModel::partials(); ++h) {
        frequencyBankIndices[h * 2] = h;
        frequencyBankIndices[h * 2 + 1] = h;
    }
    frequencyBankIndices[kFrequencyBankOscillators - 2] = -1;
    frequencyBankIndices[kFrequencyBankOscillators - 1] = PianoModel::partials();
    float frequencyBankRatios[PianoModel::partials()] {};
    float frequencyBankStereo[PianoModel::partials()] {};
    const int sparseFrequencyIndices[] = {3, 3, 11, 64, -1, PianoModel::partials()};
    float sparseFrequencyRatios[PianoModel::partials()];
    float sparseFrequencyStereo[PianoModel::partials()];
    std::fill(sparseFrequencyRatios,
              sparseFrequencyRatios + PianoModel::partials(), -999.f);
    std::fill(sparseFrequencyStereo,
              sparseFrequencyStereo + PianoModel::partials(), -999.f);
    PianoModel::partialRatioAndStereoBank(
        dynamicNote, 0.5f, sparseFrequencyIndices,
        int(sizeof(sparseFrequencyIndices) / sizeof(sparseFrequencyIndices[0])),
        sparseFrequencyRatios, sparseFrequencyStereo);
    for (int h : {3, 11, 64}) {
        check(std::fabs(sparseFrequencyRatios[h] -
                        PianoModel::partialRatio(dynamicNote, h, 0.5f)) <= 1e-7f,
              "active partial ratio bank matches scalar curve for requested harmonic");
        check(std::fabs(sparseFrequencyStereo[h] -
                        PianoModel::partialStereo(dynamicNote, h, 0.5f)) <= 1e-7f,
              "active partial stereo bank matches scalar curve for requested harmonic");
    }
    for (int h = 0; h < PianoModel::partials(); ++h) {
        if (h != 3 && h != 11 && h != 64) {
            check(sparseFrequencyRatios[h] == -999.f &&
                  sparseFrequencyStereo[h] == -999.f,
                  "active partial curve bank leaves inactive outputs untouched");
        }
    }

    checkBatchedCurves(pianodata::kPartialTimes[0] - 1.f);
    for (int point = 0; point < PianoModel::partialPoints(); ++point) {
        checkBatchedCurves(pianodata::kPartialTimes[point]);
        if (point + 1 < PianoModel::partialPoints()) {
            const float midpoint = 0.5f *
                (pianodata::kPartialTimes[point] +
                 pianodata::kPartialTimes[point + 1]);
            checkBatchedCurves(midpoint);
        }
    }
    checkBatchedCurves(pianodata::kPartialTimes[PianoModel::partialPoints() - 1] + 1.f);
    const auto checkActiveFrequencyBank = [&](float seconds) {
        PianoModel::partialRatioAndStereoBank(
            dynamicNote, seconds, frequencyBankIndices,
            kFrequencyBankOscillators, frequencyBankRatios, frequencyBankStereo);
        for (int h = 0; h < PianoModel::partials(); ++h) {
            check(std::fabs(frequencyBankRatios[h] -
                            PianoModel::partialRatio(dynamicNote, h, seconds)) <= 1e-7f,
                  "deduplicated active ratio bank matches scalar interpolation");
            check(std::fabs(frequencyBankStereo[h] -
                            PianoModel::partialStereo(dynamicNote, h, seconds)) <= 1e-7f,
                  "deduplicated active stereo bank matches scalar interpolation");
        }
    };
    checkActiveFrequencyBank(pianodata::kPartialTimes[0] - 1.f);
    for (int point = 0; point < PianoModel::partialPoints(); ++point) {
        checkActiveFrequencyBank(pianodata::kPartialTimes[point]);
        if (point + 1 < PianoModel::partialPoints()) {
            const float midpoint = 0.5f *
                (pianodata::kPartialTimes[point] + pianodata::kPartialTimes[point + 1]);
            checkActiveFrequencyBank(midpoint);
        }
    }
    checkActiveFrequencyBank(
        pianodata::kPartialTimes[PianoModel::partialPoints() - 1] + 1.f);

    // The voice keeps this segment cursor across audio blocks. Check that its
    // forward-only path matches the independent binary-search implementation.
    int allPartialIndices[PianoModel::partials()];
    for (int h = 0; h < PianoModel::partials(); ++h)
        allPartialIndices[h] = h;
    float referenceRatios[PianoModel::partials()];
    float referenceStereo[PianoModel::partials()];
    float cachedRatios[PianoModel::partials()];
    float cachedStereo[PianoModel::partials()];
    int cachedPartialSegment = 0;
    constexpr int kCurveCacheFrames = 633600; // 13.2 seconds at 48 kHz.
    constexpr int kCurveCacheBlocks =
        (kCurveCacheFrames + kChunk - 1) / kChunk;
    bool cachedPartialCurvesMatch = true;
    for (int block = 0; block < kCurveCacheBlocks; ++block) {
        const float seconds = float(block * kChunk) / 48000.f;
        PianoModel::partialRatioAndStereoBank(
            dynamicNote, seconds, allPartialIndices, PianoModel::partials(),
            referenceRatios, referenceStereo);
        PianoModel::partialRatioAndStereoBank(
            dynamicNote, seconds, allPartialIndices, PianoModel::partials(),
            cachedRatios, cachedStereo, &cachedPartialSegment);
        for (int h = 0; h < PianoModel::partials(); ++h) {
            cachedPartialCurvesMatch = cachedPartialCurvesMatch &&
                std::fabs(referenceRatios[h] - cachedRatios[h]) <= 1e-7f &&
                std::fabs(referenceStereo[h] - cachedStereo[h]) <= 1e-7f;
        }
    }
    check(cachedPartialCurvesMatch,
          "persistent partial curve segment matches binary-search interpolation across blocks");
    PianoModel::partialRatioAndStereoBank(
        dynamicNote, 0.10f, allPartialIndices, PianoModel::partials(),
        referenceRatios, referenceStereo);
    PianoModel::partialRatioAndStereoBank(
        dynamicNote, 0.10f, allPartialIndices, PianoModel::partials(),
        cachedRatios, cachedStereo, &cachedPartialSegment);
    bool cachedSegmentCanRewind = true;
    for (int h = 0; h < PianoModel::partials(); ++h) {
        cachedSegmentCanRewind = cachedSegmentCanRewind &&
            std::fabs(referenceRatios[h] - cachedRatios[h]) <= 1e-7f &&
            std::fabs(referenceStereo[h] - cachedStereo[h]) <= 1e-7f;
    }
    check(cachedSegmentCanRewind,
          "persistent curve segment can safely rewind when the requested time moves backward");

    float previousEnvelope = -1.f;
    bool envelopeChanges = false;
    for (int point = 0; point < PianoModel::envelopePoints(); ++point) {
        const float seconds = pianodata::kEnvelopeTimes[point];
        const float value = PianoModel::envelope(dynamicNote, seconds);
        check(std::isfinite(value) && value >= 0.f,
              "measured note envelope is finite and non-negative");
        if (previousEnvelope >= 0.f && std::fabs(value - previousEnvelope) > 1e-4f)
            envelopeChanges = true;
        previousEnvelope = value;
    }
    check(envelopeChanges, "measured note envelope retains time-dependent dynamics");

    bool partialCurveChanges = false;
    for (int h = 0; h < PianoModel::partials(); ++h) {
        float previous = -1.f;
        for (int point = 0; point < PianoModel::partialPoints(); ++point) {
            const float seconds = pianodata::kPartialTimes[point];
            const float value = PianoModel::partialAmplitude(dynamicNote, h, seconds);
            const float ratio = PianoModel::partialRatio(dynamicNote, h, seconds);
            const float stereo = PianoModel::partialStereo(dynamicNote, h, seconds);
            check(std::isfinite(value) && value >= 0.f && std::isfinite(ratio) && ratio > 0.f
                  && std::isfinite(stereo) && stereo >= -0.9f && stereo <= 0.9f,
                  "time-varying partial amplitude, frequency and stereo remain finite");
            if (previous >= 0.f && std::fabs(value - previous) > 1e-4f)
                partialCurveChanges = true;
            previous = value;
        }
    }
    check(partialCurveChanges, "partial envelopes evolve over measured time points");

    for (int band = 0; band < PianoModel::noiseBands(); ++band) {
        for (int point = 0; point < PianoModel::partialPoints(); ++point) {
            const float value = dynamicNote.noise[band][point];
            const float pan = dynamicNote.noisePan[band][point];
            check(std::isfinite(value) && value >= 0.f &&
                  std::isfinite(pan) && pan >= -0.85f && pan <= 0.85f,
                  "time-varying residual noise amplitude and stereo are finite");
        }
    }

    check(PianoModel::bodyModes() == 24,
          "Meta Piano data contains 24 measured soundboard modes");
    for (int mode = 0; mode < PianoModel::bodyModes(); ++mode) {
        check(PianoModel::bodyModeHz(mode) > 0.f &&
              PianoModel::bodyModeTau(mode) > 0.f &&
              std::isfinite(dynamicNote.bodyPan[mode]) &&
              dynamicNote.bodyPan[mode] >= -0.85f &&
              dynamicNote.bodyPan[mode] <= 0.85f,
              "Meta Piano soundboard modes have measured frequency, decay and stereo position");
    }
    for (int note = 0; note <= 127; ++note) {
        for (int velocity : {0, 1, 30, 62, 94, 126, 127, 200, -10}) {
            const auto noteData = PianoModel::lookup(note, velocity);
            check(std::isfinite(noteData.cents) && std::isfinite(noteData.inharmonicity) &&
                  std::isfinite(noteData.sustainGain) && noteData.sustainGain >= 0.5f &&
                  noteData.sustainGain <= 2.0f,
                  "note pitch and measured sustain-gain parameters are finite");
            for (int h = 0; h < PianoModel::partials(); ++h) {
                const auto& p = noteData.partial[h];
                check(std::isfinite(p.phase) && std::isfinite(p.beatCents) &&
                      std::isfinite(p.unisonLevel) && p.unisonLevel >= 0.f && p.unisonLevel <= 0.9f,
                      "interpolated partial phase and unison measurements are finite");
                for (int point = 0; point < PianoModel::partialPoints(); ++point)
                    check(std::isfinite(p.amplitude[point]) &&
                          std::isfinite(p.ratio[point]) && std::isfinite(p.stereo[point]),
                          "interpolated partial curves are finite");
            }
        }
    }


    // The three cached closed-damper coefficients must select the same
    // exponential as the former per-harmonic calculation at every band edge.
    constexpr double damperTestRates[] = {22050.0, 44100.0, 48000.0, 96000.0, 192000.0};
    constexpr float damperTestFrequencies[] = {
        0.f, 100.f, 419.999f, 420.f, 420.001f,
        1000.f, 1799.999f, 1800.f, 1800.001f, 8000.f, 19000.f
    };
    for (double rate : damperTestRates) {
        const float closedSteps[3] = {
            float(std::exp(-6.90775527898 / (0.80 * rate))),
            float(std::exp(-6.90775527898 / (0.63 * rate))),
            float(std::exp(-6.90775527898 / (0.46 * rate)))
        };
        for (float frequency : damperTestFrequencies) {
            const int band = PianoVoice::damperT60BandIndex(frequency);
            const float oldT60 = frequency < 420.f ? 0.80f
                : (frequency < 1800.f ? 0.63f : 0.46f);
            const float expected = float(
                std::exp(-6.90775527898 / (double(oldT60) * rate)));
            check(closedSteps[band] == expected,
                  "cached closed damper step matches original per-partial exponential");
        }
    }



    // Sympathetic uses integer MIDI keys and fixed velocity layer 2. The
    // direct parameter path must exactly match a full velocity-80 model lookup
    // for tuning, stiffness, decay, and the fundamental's 400 ms amplitude.
    for (int key = 0; key < PianoModel::keys(); ++key) {
        const int note = PianoModel::midi(key);
        const auto full = PianoModel::lookup(note, 80);
        const auto& source = pianodata::kNotes[key][2];
        const float directFundamental = source.partial[0].hasAmplitude
            ? PianoModel::curve(
                source.partial[0].amplitude, pianodata::kPartialTimes,
                PianoModel::partialPoints(), 0.40f)
            : 0.f;
        const float fullFundamental =
            PianoModel::partialAmplitude(full, 0, 0.40f);
        check(std::fabs(source.cents - full.cents) <= 1e-6f,
              "direct sympathetic pitch equals full velocity-80 lookup");
        check(std::fabs(std::clamp(source.inharmonicity, 1e-7f, 0.03f) -
                        full.inharmonicity) <= 1e-6f,
              "direct sympathetic stiffness equals full velocity-80 lookup");
        check(std::fabs(source.decayT20 - full.decayT20) <= 1e-6f,
              "direct sympathetic decay equals full velocity-80 lookup");
        check(std::fabs(directFundamental - fullFundamental) <= 1e-7f,
              "direct fundamental curve interpolation equals full model amplitude");
    }

    // Sympathetic setup consumes pitch, stiffness, and decay from the same
    // velocity-80 model. Confirm the single-lookup fields match the legacy
    // scalar wrappers for every one of the 88 string notes.
    for (int note = Sympathetic::kLowest;
         note < Sympathetic::kLowest + Sympathetic::kStrings; ++note) {
        const auto measured = PianoModel::lookup(note, 80);
        check(PianoModel::pitchCents(note) == measured.cents,
              "sympathetic pitch scalar matches shared measured note");
        check(PianoModel::inharmonicity(note) == measured.inharmonicity,
              "sympathetic stiffness scalar matches shared measured note");
        const float expectedT60 = std::clamp(measured.decayT20 * 3.f, 0.45f, 7.f);
        check(PianoModel::sympatheticT60(note) == expectedT60,
              "sympathetic T60 matches shared measured note decay");
    }

    PianoTone tone;

    // Compare the legacy long-running float recurrence with the voice's
    // double-phase/256-sample rebase. This test measures angular drift, not
    // output loudness, and exercises the production oscillator rendering path.
    constexpr double precisionRate = 48000.0;
    constexpr double precisionHz = 440.1234;
    constexpr int precisionSamples = 240000; // Five seconds.
    const double precisionOmega =
        6.283185307179586476925286766559 * precisionHz / precisionRate;
    const float legacyCos = float(std::cos(precisionOmega));
    const float legacySin = float(std::sin(precisionOmega));
    float legacyRe = 1.f;
    float legacyIm = 0.f;
    for (int sample = 0; sample < precisionSamples; ++sample) {
        const float nextRe = std::fma(
            -legacyIm, legacySin, legacyRe * legacyCos);
        const float nextIm = std::fma(
            legacyRe, legacySin, legacyIm * legacyCos);
        legacyRe = nextRe;
        legacyIm = nextIm;
    }
    constexpr double twoPi = 6.283185307179586476925286766559;
    const double legacyPhaseError = std::fabs(std::remainder(
        std::atan2(double(legacyIm), double(legacyRe)) -
            precisionOmega * precisionSamples,
        twoPi));

    PianoVoice precisionVoice;
    precisionVoice.prepare(precisionRate);
    PianoVoice highRatePrecisionVoice;
    highRatePrecisionVoice.prepare(96000.0);
    check(precisionVoice.phaseCorrectionPeriodSamplesForTesting() == 256 &&
          highRatePrecisionVoice.phaseCorrectionPeriodSamplesForTesting() == 512,
          "double-phase correction cadence scales with host sample rate");
    precisionVoice.start(0, 60, 127, tone, 9001);
    bool precisionOutputFinite = true;
    for (int block = 0; block < precisionSamples / kChunk; ++block) {
        float precisionLeft[kChunk] = {};
        float precisionRight[kChunk] = {};
        precisionVoice.render(precisionLeft, precisionRight, kChunk);
        precisionOutputFinite = precisionOutputFinite &&
            finiteBuffer(precisionLeft, kChunk) &&
            finiteBuffer(precisionRight, kChunk);
    }
    const double correctedPhaseError =
        precisionVoice.maxPhaseCorrectionErrorForTesting();
    check(precisionOutputFinite && precisionVoice.active,
          "double-phase oscillator rendering remains finite for long notes");
    check(correctedPhaseError > 0.0 &&
          correctedPhaseError * 2.0 < legacyPhaseError,
          "periodic double-phase rebasing reduces long-run oscillator phase error by over 2x");

    PianoVoice voice;
    voice.prepare(48000.0);
    voice.start(0, 60, 96, tone, 1);
    check(voice.active && voice.held && voice.note == 60, "starting a note activates the voice");
    check(std::isfinite(voice.measuredStereoWidthCorrection()) &&
          voice.measuredStereoWidthCorrection() >= 0.5f &&
          voice.measuredStereoWidthCorrection() <= 1.8f,
          "additive stereo width is calibrated within safe bounds");

    // The 32-frame DSP kernel remains unchanged. Steady-state oscillator
    // frequency/stereo coefficients refresh every 96 samples; pitch glide
    // temporarily returns to the original 32-sample update cadence.
    PianoVoice cadenceVoice;
    cadenceVoice.prepare(48000.0);
    cadenceVoice.start(0, 60, 96, tone, 31);
    const int initialFrequencyUpdates =
        cadenceVoice.oscillatorFrequencyUpdateCountForTesting();
    float cadenceLeft[kChunk] = {}, cadenceRight[kChunk] = {};
    cadenceVoice.render(cadenceLeft, cadenceRight, kChunk);
    check(cadenceVoice.oscillatorFrequencyUpdateCountForTesting() ==
              initialFrequencyUpdates,
          "oscillator coefficients are reused through the first 32-frame block");
    cadenceVoice.render(cadenceLeft, cadenceRight, kChunk);
    check(cadenceVoice.oscillatorFrequencyUpdateCountForTesting() ==
              initialFrequencyUpdates,
          "oscillator coefficients are reused through the second 32-frame block");
    cadenceVoice.render(cadenceLeft, cadenceRight, kChunk);
    check(cadenceVoice.oscillatorFrequencyUpdateCountForTesting() ==
              initialFrequencyUpdates,
          "oscillator coefficients are reused through the third 32-frame block");
    cadenceVoice.render(cadenceLeft, cadenceRight, kChunk);
    check(cadenceVoice.oscillatorFrequencyUpdateCountForTesting() ==
              initialFrequencyUpdates + 1,
          "oscillator coefficients refresh after 96 audio samples");

    // Compare the optimized 96-sample refresh against a 32-sample reference
    // at the target 96 kHz rate to bound the audible trajectory difference.
    PianoVoice refresh96Voice, refresh32Reference;
    refresh96Voice.prepare(96000.0);
    refresh32Reference.prepare(96000.0);
    refresh96Voice.start(0, 60, 112, tone, 313);
    refresh32Reference.start(0, 60, 112, tone, 313);
    refresh32Reference.setOscillatorRefreshPeriodForTesting(32);
    double refreshDifferenceEnergy = 0.0;
    double refreshReferenceEnergy = 0.0;
    bool refreshOutputsFinite = true;
    constexpr int kRefreshComparisonBlocks = 256;
    for (int block = 0; block < kRefreshComparisonBlocks; ++block) {
        float optimizedL[kChunk] = {}, optimizedR[kChunk] = {};
        float referenceL[kChunk] = {}, referenceR[kChunk] = {};
        refresh96Voice.render(optimizedL, optimizedR, kChunk);
        refresh32Reference.render(referenceL, referenceR, kChunk);
        refreshOutputsFinite = refreshOutputsFinite &&
            finiteBuffer(optimizedL, kChunk) && finiteBuffer(optimizedR, kChunk) &&
            finiteBuffer(referenceL, kChunk) && finiteBuffer(referenceR, kChunk);
        for (int frame = 0; frame < kChunk; ++frame) {
            const double deltaL = optimizedL[frame] - referenceL[frame];
            const double deltaR = optimizedR[frame] - referenceR[frame];
            refreshDifferenceEnergy += deltaL * deltaL + deltaR * deltaR;
            refreshReferenceEnergy +=
                double(referenceL[frame]) * referenceL[frame] +
                double(referenceR[frame]) * referenceR[frame];
        }
    }
    const double refreshRelativeError = std::sqrt(
        refreshDifferenceEnergy / std::max(1e-18, refreshReferenceEnergy));
    check(refreshOutputsFinite && refreshRelativeError < 0.025,
          "96-sample oscillator refresh stays within 2.5% relative RMS of 32-sample reference");

    // Probe slower high-polyphony refresh periods against a 32-sample
    // reference in the bass, middle, and upper registers. Only 128 samples
    // is enabled by default until longer periods are proven acoustically safe.
    constexpr std::array<int, 3> refreshTestNotes = {21, 60, 88};
    constexpr std::array<int, 3> refreshPeriodCandidates = {128, 160, 192};
    for (const int refreshPeriod : refreshPeriodCandidates) {
        bool candidatePassesAllRegisters = true;
        for (const int refreshNote : refreshTestNotes) {
            auto optimizedVoice = std::make_unique<PianoVoice>();
            auto referenceVoice = std::make_unique<PianoVoice>();
            optimizedVoice->prepare(96000.0);
            referenceVoice->prepare(96000.0);
            optimizedVoice->start(
                0, refreshNote, 112, tone, 313 + refreshNote);
            referenceVoice->start(
                0, refreshNote, 112, tone, 313 + refreshNote);
            optimizedVoice->setOscillatorRefreshPeriodForTesting(refreshPeriod);
            referenceVoice->setOscillatorRefreshPeriodForTesting(32);
            double differenceEnergy = 0.0;
            double referenceEnergy = 0.0;
            bool outputsFinite = true;
            constexpr int comparisonBlocks = 192;
            for (int block = 0; block < comparisonBlocks; ++block) {
                float optimizedL[kChunk] = {}, optimizedR[kChunk] = {};
                float referenceL[kChunk] = {}, referenceR[kChunk] = {};
                optimizedVoice->render(optimizedL, optimizedR, kChunk);
                referenceVoice->render(referenceL, referenceR, kChunk);
                outputsFinite = outputsFinite &&
                    finiteBuffer(optimizedL, kChunk) && finiteBuffer(optimizedR, kChunk) &&
                    finiteBuffer(referenceL, kChunk) && finiteBuffer(referenceR, kChunk);
                for (int frame = 0; frame < kChunk; ++frame) {
                    const double deltaL = optimizedL[frame] - referenceL[frame];
                    const double deltaR = optimizedR[frame] - referenceR[frame];
                    differenceEnergy += deltaL * deltaL + deltaR * deltaR;
                    referenceEnergy +=
                        double(referenceL[frame]) * referenceL[frame] +
                        double(referenceR[frame]) * referenceR[frame];
                }
            }
            const double relativeError = std::sqrt(
                differenceEnergy / std::max(1e-18, referenceEnergy));
            candidatePassesAllRegisters = candidatePassesAllRegisters &&
                outputsFinite && relativeError < 0.025;
            std::printf(
                "oscillator refresh probe: samples=%d, note=%d, relative_rms=%.5f\\n",
                refreshPeriod, refreshNote, relativeError);
        }
        if (refreshPeriod == 128) {
            check(candidatePassesAllRegisters,
                  "128-sample high-polyphony refresh remains within 2.5% RMS in all registers");
        }
    }

    // During pitch glide, the optimized voice must match the fast-refresh
    // reference because both paths deliberately use the 32-sample cadence.
    PianoVoice glideOptimized, glideReference;
    glideOptimized.prepare(96000.0);
    glideReference.prepare(96000.0);
    glideOptimized.start(0, 67, 112, tone, 314);
    glideReference.start(0, 67, 112, tone, 314);
    glideReference.setOscillatorRefreshPeriodForTesting(32);
    glideOptimized.setGlide(1.5, 0.05);
    glideReference.setGlide(1.5, 0.05);
    double glideDifferenceEnergy = 0.0;
    double glideReferenceEnergy = 0.0;
    for (int block = 0; block < 96; ++block) {
        float optimizedL[kChunk] = {}, optimizedR[kChunk] = {};
        float referenceL[kChunk] = {}, referenceR[kChunk] = {};
        glideOptimized.render(optimizedL, optimizedR, kChunk);
        glideReference.render(referenceL, referenceR, kChunk);
        for (int frame = 0; frame < kChunk; ++frame) {
            const double deltaL = optimizedL[frame] - referenceL[frame];
            const double deltaR = optimizedR[frame] - referenceR[frame];
            glideDifferenceEnergy += deltaL * deltaL + deltaR * deltaR;
            glideReferenceEnergy +=
                double(referenceL[frame]) * referenceL[frame] +
                double(referenceR[frame]) * referenceR[frame];
        }
    }
    const double glideRelativeError = std::sqrt(
        glideDifferenceEnergy / std::max(1e-18, glideReferenceEnergy));
    check(glideRelativeError < 1e-6,
          "pitch glide retains bit-near-identical 32-sample oscillator refresh");

    float peak = 0;
    for (int block = 0; block < 24; ++block) {
        float left[kChunk] = {}, right[kChunk] = {};
        voice.render(left, right, kChunk);
        check(finiteBuffer(left, kChunk) && finiteBuffer(right, kChunk), "voice output remains finite");
        for (int i = 0; i < kChunk; ++i)
            peak = std::max(peak, std::max(std::fabs(left[i]), std::fabs(right[i])));
    }
    check(peak > 1e-6f, "a played note produces audible output");
    voice.release();
    check(!voice.held, "release clears the held state");

    // All Sound Off must apply its 6 ms ramp exactly once to every
    // synthesized component. Identically seeded voices provide a sample-
    // accurate reference for the expected linear gain.
    auto normalFadeVoice = std::make_unique<PianoVoice>();
    auto killedFadeVoice = std::make_unique<PianoVoice>();
    normalFadeVoice->prepare(48000.0);
    killedFadeVoice->prepare(48000.0);
    normalFadeVoice->start(0, 60, 96, tone, 81);
    killedFadeVoice->start(0, 60, 96, tone, 81);
    killedFadeVoice->kill();
    float normalFadeL[kChunk] = {}, normalFadeR[kChunk] = {};
    float killedFadeL[kChunk] = {}, killedFadeR[kChunk] = {};
    normalFadeVoice->render(normalFadeL, normalFadeR, kChunk);
    killedFadeVoice->render(killedFadeL, killedFadeR, kChunk);
    const float killFadeStep = 1.f / (0.006f * 48000.f);
    bool singleKillRamp = true;
    for (int i = 0; i < kChunk; ++i) {
        const float expectedGain = 1.f - killFadeStep * i;
        singleKillRamp = singleKillRamp &&
            std::fabs(killedFadeL[i] - normalFadeL[i] * expectedGain) < 1e-6f &&
            std::fabs(killedFadeR[i] - normalFadeR[i] * expectedGain) < 1e-6f;
    }
    check(singleKillRamp,
          "All Sound Off applies its linear fade exactly once to the full synthesized voice");


    voice.start(0, 67, 80, tone, 2);
    voice.setSustain(true);
    voice.release();
    check(voice.sustained, "sustain holds a released note");
    voice.setSustain(false);
    check(!voice.sustained, "releasing sustain clears the pedal state");

    // Turning an already-off sustain pedal off must not apply the damper twice.
    PianoVoice releaseOnly, releaseThenPedalOff;
    releaseOnly.prepare(48000.0);
    releaseThenPedalOff.prepare(48000.0);
    releaseOnly.start(0, 60, 96, tone, 77);
    releaseThenPedalOff.start(0, 60, 96, tone, 77);
    releaseOnly.release();
    releaseThenPedalOff.release();
    releaseThenPedalOff.setSustain(false);
    float onceL[kChunk] = {}, onceR[kChunk] = {};
    float twiceL[kChunk] = {}, twiceR[kChunk] = {};
    releaseOnly.render(onceL, onceR, kChunk);
    releaseThenPedalOff.render(twiceL, twiceR, kChunk);
    bool sameRelease = true;
    for (int i = 0; i < kChunk; ++i)
        sameRelease = sameRelease && std::fabs(onceL[i] - twiceL[i]) < 1e-7f
                                  && std::fabs(onceR[i] - twiceR[i]) < 1e-7f;
    check(sameRelease, "releasing an already-off sustain pedal does not double-damp a voice");

    PianoVoice halfPedalVoice;
    halfPedalVoice.prepare(48000.0);
    halfPedalVoice.start(0, 60, 96, tone, 79);
    halfPedalVoice.setSustainAmount(0.5f);
    halfPedalVoice.release();
    check(halfPedalVoice.sustained &&
          std::fabs(halfPedalVoice.sustainPedalAmount() - 0.5f) < 1e-6f,
          "half-pedal holds released voice with a continuous damper-lift amount");
    halfPedalVoice.setSustainAmount(0.85f);
    check(halfPedalVoice.sustained &&
          std::fabs(halfPedalVoice.sustainPedalAmount() - 0.85f) < 1e-6f,
          "increasing pedal depth updates released-note damping without restarting its envelope");
    halfPedalVoice.setSustainAmount(0.f);
    check(!halfPedalVoice.sustained &&
          halfPedalVoice.sustainPedalAmount() == 0.f,
          "lifting a half pedal starts full damper closure");

    PianoVoice shallowPedalVoice, deepPedalVoice;
    shallowPedalVoice.prepare(48000.0);
    deepPedalVoice.prepare(48000.0);
    shallowPedalVoice.start(0, 60, 96, tone, 80);
    deepPedalVoice.start(0, 60, 96, tone, 80);
    shallowPedalVoice.setSustainAmount(0.25f);
    deepPedalVoice.setSustainAmount(0.90f);
    for (int block = 0; block < 12; ++block) {
        float shallowL[kChunk] = {}, shallowR[kChunk] = {};
        float deepL[kChunk] = {}, deepR[kChunk] = {};
        shallowPedalVoice.render(shallowL, shallowR, kChunk);
        deepPedalVoice.render(deepL, deepR, kChunk);
    }
    shallowPedalVoice.release();
    deepPedalVoice.release();
    double shallowLateEnergy = 0.0;
    double deepLateEnergy = 0.0;
    for (int block = 0; block < 96; ++block) {
        float shallowL[kChunk] = {}, shallowR[kChunk] = {};
        float deepL[kChunk] = {}, deepR[kChunk] = {};
        shallowPedalVoice.render(shallowL, shallowR, kChunk);
        deepPedalVoice.render(deepL, deepR, kChunk);
        if (block >= 64) {
            for (int i = 0; i < kChunk; ++i) {
                shallowLateEnergy += double(shallowL[i]) * shallowL[i] +
                                     double(shallowR[i]) * shallowR[i];
                deepLateEnergy += double(deepL[i]) * deepL[i] +
                                  double(deepR[i]) * deepR[i];
            }
        }
    }
    check(deepLateEnergy > shallowLateEnergy * 1.05,
          "deeper half-pedal preserves more released-note energy");

    PianoVoice longRelease;
    longRelease.prepare(48000.0);
    longRelease.start(0, 60, 96, tone, 78);
    // Let the measured attack settle into its decay phase before checking
    // damper behaviour. Releasing during the first few milliseconds lets the
    // natural attack rise mask the reduction from the recursive damper.
    for (int block = 0; block < 600; ++block) {
        float preL[kChunk] = {}, preR[kChunk] = {};
        longRelease.render(preL, preR, kChunk);
    }
    longRelease.release();
    double earlyReleaseEnergy = 0.0;
    double lateReleaseEnergy = 0.0;
    bool releaseFinite = true;
    for (int block = 0; block < 160; ++block) {
        float relL[kChunk] = {}, relR[kChunk] = {};
        longRelease.render(relL, relR, kChunk);
        releaseFinite = releaseFinite && finiteBuffer(relL, kChunk)
                        && finiteBuffer(relR, kChunk);
        double blockEnergy = 0.0;
        for (int i = 0; i < kChunk; ++i)
            blockEnergy += double(relL[i]) * relL[i] + double(relR[i]) * relR[i];
        if (block < 16)
            earlyReleaseEnergy += blockEnergy;
        if (block >= 144)
            lateReleaseEnergy += blockEnergy;
    }
    check(releaseFinite, "recursive damper decay remains finite across audio blocks");
    check(earlyReleaseEnergy > 0.0 && lateReleaseEnergy < earlyReleaseEnergy,
          "recursive damper decay continuously reduces released-note energy");

    voice.start(0, -12, 90, tone, 3);
    check(voice.note == 21, "low notes clamp to the lowest measured key");
    voice.start(0, 200, 90, tone, 4);
    check(voice.note == 108, "high notes clamp to the highest measured key");

    voice.prepare(8000.0); // High noise bands must be disabled above Nyquist.
    voice.start(0, 60, 90, tone, 5);
    float lowRateLeft[kChunk] = {}, lowRateRight[kChunk] = {};
    voice.render(lowRateLeft, lowRateRight, kChunk);
    check(finiteBuffer(lowRateLeft, kChunk) && finiteBuffer(lowRateRight, kChunk),
          "low sample rates do not create invalid noise filters");

    // Harmonic frequency/stereo trajectories stop changing after their
    // final measured point. Move the diagnostic voice clock beyond that point
    // without rendering away its quiet oscillator lanes, then request a glide.
    PianoVoice frozenVoice, glidedVoice;
    frozenVoice.prepare(48000.0);
    glidedVoice.prepare(48000.0);
    frozenVoice.start(0, 60, 127, tone, 91);
    glidedVoice.start(0, 60, 127, tone, 91);
    const float finalCurveSeconds =
        pianodata::kPartialTimes[PianoModel::partialPoints() - 1] + 0.1f;
    frozenVoice.setOscillatorBankTimeForTesting(finalCurveSeconds);
    glidedVoice.setOscillatorBankTimeForTesting(finalCurveSeconds);
    check(frozenVoice.active && glidedVoice.active,
          "voices remain active after the final measured harmonic curve");
    check(frozenVoice.oscillators() > 0 && glidedVoice.oscillators() > 0,
          "voices retain oscillator lanes for frozen-bank diagnostics");
    check(frozenVoice.oscillatorFrequencyBankFrozen() &&
          glidedVoice.oscillatorFrequencyBankFrozen(),
          "oscillator frequency banks freeze after the final measured curve");
    const double frozenBankChecksum =
        frozenVoice.oscillatorBankCoefficientChecksum();
    const double glidedBankChecksumBefore =
        glidedVoice.oscillatorBankCoefficientChecksum();
    check(std::fabs(frozenBankChecksum - glidedBankChecksumBefore) < 1e-10,
          "matching voices have identical frozen oscillator banks");
    float frozenTailL[kChunk] = {}, frozenTailR[kChunk] = {};
    frozenVoice.render(frozenTailL, frozenTailR, kChunk);
    check(std::fabs(frozenBankChecksum -
                    frozenVoice.oscillatorBankCoefficientChecksum()) < 1e-10,
          "frozen oscillator bank coefficients remain unchanged on later blocks");
    glidedVoice.setGlide(1.35, 0.0);
    const double glidedBankChecksumAfter =
        glidedVoice.oscillatorBankCoefficientChecksum();
    check(glidedVoice.oscillatorFrequencyBankFrozen(),
          "completed glide can refreeze the final-curve oscillator bank");
    check(finiteBuffer(frozenTailL, kChunk),
          "frozen voice remains finite after the final measured harmonic curve");
    check(std::fabs(glidedBankChecksumBefore - glidedBankChecksumAfter) > 1e-7,
          "a new immediate glide recalculates oscillator frequency coefficients");
    float glidedTailL[kChunk] = {}, glidedTailR[kChunk] = {};
    glidedVoice.render(glidedTailL, glidedTailR, kChunk);
    check(finiteBuffer(glidedTailL, kChunk) && finiteBuffer(glidedTailR, kChunk),
          "post-freeze pitch change remains finite");

    voice.prepare(0.0);
    voice.start(0, 60, 90, tone, 6);
    float oversizedLeft[kChunk + 1] = {}, oversizedRight[kChunk + 1] = {};
    oversizedLeft[kChunk] = 123.f;
    voice.render(oversizedLeft, oversizedRight, kChunk + 1);
    check(oversizedLeft[kChunk] == 123.f, "oversized voice blocks are rejected safely");


    // The compaction amplitude bank must match scalar interpolation for
    // duplicate unison indices, all partials, and invalid/sentinel indices.
    constexpr int kCompactionOscillators = 258;
    int compactionIndices[kCompactionOscillators];
    float compactionAmplitudes[kCompactionOscillators] {};
    for (int i = 0; i < kCompactionOscillators; ++i) {
        compactionIndices[i] = i == 0 ? -1 : (i == 1 ? PianoModel::partials()
            : ((i - 2) / 2) % PianoModel::partials());
    }
    const auto checkCompactionAmplitudeBank = [&](float seconds) {
        PianoModel::partialAmplitudeBank(
            dynamicNote, seconds, compactionIndices,
            kCompactionOscillators, compactionAmplitudes);
        for (int i = 0; i < kCompactionOscillators; ++i) {
            const int partial = compactionIndices[i];
            const float expected = (partial >= 0 && partial < PianoModel::partials())
                ? PianoModel::partialAmplitude(dynamicNote, partial, seconds) : 0.f;
            check(std::fabs(compactionAmplitudes[i] - expected) <= 1e-7f,
                  "batched compaction amplitude matches scalar interpolation");
        }
    };
    checkCompactionAmplitudeBank(pianodata::kPartialTimes[0] - 1.f);
    for (int point = 0; point < PianoModel::partialPoints(); ++point) {
        checkCompactionAmplitudeBank(pianodata::kPartialTimes[point]);
        if (point + 1 < PianoModel::partialPoints()) {
            const float midpoint = 0.5f *
                (pianodata::kPartialTimes[point] + pianodata::kPartialTimes[point + 1]);
            checkCompactionAmplitudeBank(midpoint);
        }
    }
    checkCompactionAmplitudeBank(
        pianodata::kPartialTimes[PianoModel::partialPoints() - 1] + 1.f);


    // lookup() caches each interpolated partial's peak while creating the curve.
    // Verify the cache is exactly the max of the stored curve for several
    // note/velocity interpolation paths, including silent and active partials.
    constexpr int peakTestNotes[] = {21, 36, 48, 60, 72, 84, 96, 108};
    constexpr int peakTestVelocities[] = {1, 24, 39, 40, 55, 56, 71, 72, 87, 88, 103, 104, 127};
    for (const int testNote : peakTestNotes) {
        for (const int testVelocity : peakTestVelocities) {
            const auto noteData = PianoModel::lookup(testNote, testVelocity);
            for (int h = 0; h < PianoModel::partials(); ++h) {
                float expectedPeak = 0.f;
                for (int point = 0; point < PianoModel::partialPoints(); ++point)
                    expectedPeak = std::max(expectedPeak, noteData.partial[h].amplitude[point]);
                check(noteData.partial[h].peakAmplitude == expectedPeak,
                      "cached partial peak equals maximum interpolated curve amplitude");
            }
        }
    }



    // sympatheticT60() uses the fixed velocity-80 note decay. The scalar
    // path must remain exactly equivalent to the full model lookup for every
    // MIDI input, including values clamped beyond the supported key range.
    for (int testNote = 0; testNote <= 127; ++testNote) {
        const float expectedDecay = PianoModel::lookup(testNote, 80).decayT20;
        check(PianoModel::decayT20(testNote) == expectedDecay,
              "scalar note decay matches full velocity-80 model lookup");
        const float expectedT60 = std::clamp(expectedDecay * 3.f, 0.45f, 7.f);
        check(PianoModel::sympatheticT60(testNote) == expectedT60,
              "scalar sympathetic T60 matches full model reference");
    }

    check(Sympathetic::kStrings == 88 && Sympathetic::kLowest == 21,
          "sympathetic resonator bank covers all 88 piano keys");
    Sympathetic sympathetic;
    sympathetic.prepare(0.0, -1.0);
    sympathetic.update([](int note) { return note == 60; });
    float left[kChunk] = {}, right[kChunk] = {};
    left[0] = right[0] = 0.25f;
    sympathetic.process(1.5f, left, right, kChunk);
    check(finiteBuffer(left, kChunk) && finiteBuffer(right, kChunk), "sympathetic output remains finite");
    sympathetic.process(NAN, left, right, kChunk);
    check(finiteBuffer(left, kChunk) && finiteBuffer(right, kChunk),
          "non-finite resonance amounts are treated as zero");
    sympathetic.update([](int) { return true; });
    for (int block = 0; block < 8; ++block) {
        std::fill(left, left + kChunk, 0.f);
        std::fill(right, right + kChunk, 0.f);
        sympathetic.process(1.5f, left, right, kChunk);
        check(finiteBuffer(left, kChunk) && finiteBuffer(right, kChunk),
              "open-pedal sympathetic transition remains finite");
    }
    sympathetic.update([](int) { return false; });
    bool transitionFinite = true;
    for (int block = 0; block < 32; ++block) {
        std::fill(left, left + kChunk, 0.f);
        std::fill(right, right + kChunk, 0.f);
        sympathetic.process(1.5f, left, right, kChunk);
        transitionFinite = transitionFinite && finiteBuffer(left, kChunk)
                           && finiteBuffer(right, kChunk);
    }
    check(transitionFinite, "damper closure smoothly transitions all sympathetic strings");

    sympathetic.update([](int) { return 0.5f; });
    for (int block = 0; block < 8; ++block) {
        std::fill(left, left + kChunk, 0.f);
        std::fill(right, right + kChunk, 0.f);
        sympathetic.process(1.5f, left, right, kChunk);
        check(finiteBuffer(left, kChunk) && finiteBuffer(right, kChunk),
              "half-pedal sympathetic resonators remain finite");
    }
    sympathetic.update([](int note) { return note == 60 ? 0.25f : 0.0f; });
    for (int block = 0; block < 8; ++block) {
        std::fill(left, left + kChunk, 0.f);
        std::fill(right, right + kChunk, 0.f);
        sympathetic.process(1.5f, left, right, kChunk);
        check(finiteBuffer(left, kChunk) && finiteBuffer(right, kChunk),
              "per-string half-pedal depth transitions remain finite");
    }

    float untouchedLeft = 1.25f, untouchedRight = -0.75f;
    Chorus unpreparedChorus;
    Echo unpreparedEcho;
    Reverb unpreparedReverb;
    unpreparedChorus.process(0.5f, untouchedLeft, untouchedRight);
    unpreparedEcho.process(0.5f, untouchedLeft, untouchedRight);
    unpreparedReverb.process(0.5f, untouchedLeft, untouchedRight);
    check(untouchedLeft == 1.25f && untouchedRight == -0.75f,
          "unprepared effects safely leave the output untouched");

    Chorus chorus;
    chorus.prepare(-1.0); // Invalid sample rates fall back to a safe default.
    chorus.set(NAN, NAN, NAN, NAN);
    Echo echo;
    echo.prepare(0.0);
    echo.set(NAN, NAN, NAN);
    Reverb reverb;
    reverb.prepare(0.0, -1.0, NAN);
    reverb.tune(NAN, NAN);
    float effectLeft = 0, effectRight = 0;
    for (int i = 0; i < 20000; ++i) {
        const float input = i == 0 ? 0.5f : 0.f;
        chorus.process(input, effectLeft, effectRight);
        echo.process(input, effectLeft, effectRight);
        reverb.process(input, effectLeft, effectRight);
    }
    check(std::isfinite(effectLeft) && std::isfinite(effectRight), "send effects remain finite after an impulse");

    if (failures != 0) { std::fprintf(stderr, "%d engine smoke test(s) failed\n", failures); return 1; }
    std::puts("all engine smoke tests passed");
    return 0;
}