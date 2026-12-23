#include "src/dsp/SimdKernels.h"
#include "src/engine/DataInterface.h"
#include "src/engine/Sympathetic.h"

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

void initializeEnvelope(
    float* amplitudeBase, float* amplitudeDelta,
    float* damperState, float* damperStep) {
    for (int i = 0; i < 128; ++i) {
        amplitudeBase[i] = 0.06f + 0.0013f * float(i);
        amplitudeDelta[i] = -0.012f + 0.00011f * float(i);
        damperState[i] = 0.98f - 0.0002f * float(i);
        damperStep[i] = 0.999f - 0.000001f * float(i);
    }
}


double runZeroWeightLookupSourceBenchmark(bool skipZeroWeights) {
    constexpr int partials = fmvst::PianoModel::partials();
    constexpr int points = fmvst::PianoModel::partialPoints();
    constexpr int iterations = 600;
    constexpr int notes[] = {36, 60, 84, 96};
    constexpr int velocities[] = {80, 96};
    struct LookupCase {
        const fmvst::pianodata::Note* source[4];
        float weight[4];
        int activeSources[4];
        int activeCount = 0;
    };
    LookupCase cases[sizeof(notes) / sizeof(notes[0]) *
                     sizeof(velocities) / sizeof(velocities[0])];

    int caseIndex = 0;
    for (int note : notes) {
        int key0 = 0;
        while (key0 < fmvst::PianoModel::keys() - 2 &&
               note >= fmvst::PianoModel::midi(key0 + 1))
            ++key0;
        const int key1 = key0 + 1;
        const float keyFraction = std::clamp(
            (note - fmvst::PianoModel::midi(key0)) /
                float(fmvst::PianoModel::midi(key1) -
                      fmvst::PianoModel::midi(key0)),
            0.f, 1.f);
        for (int velocity : velocities) {
            int v0 = 0, v1 = 0;
            float blend = 0.f;
            if (velocity < 88) {
                v0 = v1 = 2;
            } else {
                v0 = 2; v1 = 3; blend = (velocity - 88) / 16.f;
            }
            const float lower = std::cos(blend * 1.57079632679f);
            const float upper = std::sin(blend * 1.57079632679f);
            auto& item = cases[caseIndex++];
            item.source[0] = &fmvst::pianodata::kNotes[key0][v0];
            item.source[1] = &fmvst::pianodata::kNotes[key1][v0];
            item.source[2] = &fmvst::pianodata::kNotes[key0][v1];
            item.source[3] = &fmvst::pianodata::kNotes[key1][v1];
            item.weight[0] = (1.f - keyFraction) * lower;
            item.weight[1] = keyFraction * lower;
            item.weight[2] = (1.f - keyFraction) * upper;
            item.weight[3] = keyFraction * upper;
            for (int source = 0; source < 4; ++source) {
                if (item.weight[source] > 0.f)
                    item.activeSources[item.activeCount++] = source;
            }
        }
    }

    double checksum = 0.0;
    const auto start = std::chrono::steady_clock::now();
    for (int iteration = 0; iteration < iterations; ++iteration) {
        for (const auto& item : cases) {
            for (int h = 0; h < partials; ++h) {
                float validWeight = 0.f;
                float phaseSin = 0.f, phaseCos = 0.f;
                float secondarySin = 0.f, secondaryCos = 0.f;
                float beat = 0.f, unison = 0.f, decay = 0.f;
                float amplitudeEnergy[points] {};
                float ratio[points] {};
                float stereo[points] {};
                const int sourceCount = skipZeroWeights ? item.activeCount : 4;
                for (int sourceSlot = 0; sourceSlot < sourceCount; ++sourceSlot) {
                    const int sourceIndex = skipZeroWeights
                        ? item.activeSources[sourceSlot] : sourceSlot;
                    const float weight = item.weight[sourceIndex];
                    const auto& source = item.source[sourceIndex]->partial[h];
                    if (!source.hasAmplitude)
                        continue;
                    validWeight += weight;
                    beat += weight * source.beatCents;
                    unison += weight * source.unisonLevel;
                    decay += weight * source.decayT20;
                    phaseSin += weight * std::sin(source.phase);
                    phaseCos += weight * std::cos(source.phase);
                    secondarySin += weight * std::sin(source.secondaryPhase);
                    secondaryCos += weight * std::cos(source.secondaryPhase);
                    for (int point = 0; point < points; ++point) {
                        amplitudeEnergy[point] += weight * weight *
                            source.amplitude[point] * source.amplitude[point];
                        ratio[point] += weight * source.ratio[point];
                        stereo[point] += weight * source.stereo[point];
                    }
                }
                if (validWeight > 1e-5f) {
                    const float inv = 1.f / validWeight;
                    beat *= inv;
                    unison = std::clamp(unison * inv, 0.f, 0.9f);
                    decay = std::clamp(decay * inv, 0.15f, 18.f);
                    const float phase = std::atan2(phaseSin, phaseCos);
                    const float secondaryPhase = std::atan2(secondarySin, secondaryCos);
                    checksum += double(beat + unison + decay + phase + secondaryPhase) * 1e-4;
                    for (int point = 0; point < points; ++point) {
                        const float amplitude = std::sqrt(
                            std::max(0.f, amplitudeEnergy[point]));
                        checksum += double(amplitude +
                            std::clamp(ratio[point] * inv, 0.90f, 1.10f) +
                            std::clamp(stereo[point] * inv, -0.85f, 0.85f)) * 1e-5;
                    }
                } else {
                    checksum += 0.00001;
                }
            }
        }
    }
    const auto stop = std::chrono::steady_clock::now();
    checksumSink += checksum;
    return std::chrono::duration<double, std::milli>(stop - start).count();
}

double runPartialActivityLookupBenchmark(bool cached) {
    constexpr int iterations = 12000;
    constexpr int partials = fmvst::PianoModel::partials();
    constexpr int points = fmvst::PianoModel::partialPoints();
    const fmvst::pianodata::Note* sources[4] = {
        &fmvst::pianodata::kNotes[39][1],
        &fmvst::pianodata::kNotes[40][1],
        &fmvst::pianodata::kNotes[39][2],
        &fmvst::pianodata::kNotes[40][2]
    };
    double checksum = 0.0;
    const auto start = std::chrono::steady_clock::now();
    for (int iteration = 0; iteration < iterations; ++iteration) {
        for (int source = 0; source < 4; ++source) {
            for (int h = 0; h < partials; ++h) {
                bool active = false;
                if (cached) {
                    active = sources[source]->partial[h].hasAmplitude;
                } else {
                    float energy = 0.f;
                    for (int point = 0; point < points; ++point) {
                        const float amplitude =
                            sources[source]->partial[h].amplitude[point];
                        energy += amplitude * amplitude;
                    }
                    active = energy > 1e-10f;
                }
                checksum += active ? double(h + 1) * 0.001 : 0.0001;
            }
        }
    }
    const auto stop = std::chrono::steady_clock::now();
    checksumSink += checksum;
    return std::chrono::duration<double, std::milli>(stop - start).count();
}

double runEnvelopeKernel(
    void (*kernel)(int, int, const float*, const float*, const float*,
                   const float*, const float*, float, bool, float*,
                   const float*, float*, int) noexcept,
    float* damperState,
    const float* amplitudeBase, const float* amplitudeDelta,
    const float* fraction, const float* commonEnvelope, const float* killGain,
    const float* damperStep, float* output) {
    constexpr int iterations = 20000;
    constexpr int partials = 128;
    double checksum = 0.0;
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < iterations; ++i) {
        kernel(partials, kFrames, amplitudeBase, amplitudeDelta,
               fraction, commonEnvelope, killGain, 0.82f, true,
               damperState, damperStep, output, partials);
        checksum += double(output[(i % kFrames) * partials + (i * 13) % partials]);
    }
    const auto stop = std::chrono::steady_clock::now();
    checksumSink += checksum;
    return std::chrono::duration<double, std::milli>(stop - start).count();
}



double runPartialEnvelopePrefixBenchmark(bool activePrefix, int& averagePrefix) {
    constexpr int partials = fmvst::PianoModel::partials();
    constexpr int frames = fmvst::kChunk;
    constexpr int blocks = 1200;
    constexpr double sampleRate = 48000.0;
    constexpr float maxFrequency = 19000.f;
    constexpr int testNotes[] = {36, 60, 84, 96};
    int prefixSum = 0;
    double checksum = 0.0;
    double elapsedMs = 0.0;

    for (int noteNumber : testNotes) {
        const auto note = fmvst::PianoModel::lookup(noteNumber, 96);
        const double fundamental = 440.0 * std::exp2(
            (noteNumber - 69) / 12.0 + note.cents / 1200.0);
        float startRatios[partials];
        float startStereo[partials];
        fmvst::PianoModel::partialRatioAndStereo(
            note, 0.16f, startRatios, startStereo);

        int activeIndices[partials];
        int activeCount = 0;
        int prefixCount = 0;
        for (int h = 0; h < partials; ++h) {
            const auto& partial = note.partial[h];
            if (partial.peakAmplitude < 1e-5f)
                continue;
            const double frequency =
                double(h + 1) * fundamental * startRatios[h];
            if (frequency >= std::min(double(maxFrequency), sampleRate * 0.46))
                continue;
            activeIndices[activeCount++] = h;
            prefixCount = (h + 8) & ~7;
        }
        prefixSum += prefixCount;

        float amplitudeBase[partials];
        float amplitudeDelta[partials];
        float damperStep[partials];
        float fraction[frames];
        float common[frames];
        float kill[frames];
        float fullState[partials];
        float activeState[partials];
        float fullOutput[frames * partials] {};
        float activeOutput[frames * partials] {};
        for (int h = 0; h < partials; ++h) {
            const auto& curve = note.partial[h].amplitude;
            amplitudeBase[h] = curve[5];
            amplitudeDelta[h] = curve[6] - curve[5];
            damperStep[h] = 0.9997f - 0.0000005f * float(h);
            fullState[h] = activeState[h] = 0.93f - 0.0001f * float(h);
        }
        for (int frame = 0; frame < frames; ++frame) {
            fraction[frame] = float(frame) / float(frames);
            common[frame] = 0.91f - 0.004f * float(frame);
            kill[frame] = 1.f - 0.002f * float(frame);
        }

        // Check that every live harmonic and its damper state match the full bank.
        fmvst::dsp::renderPartialEnvelopeBank(
            partials, frames, amplitudeBase, amplitudeDelta, fraction,
            common, kill, 0.82f, true, fullState, damperStep,
            fullOutput, partials);
        fmvst::dsp::renderPartialEnvelopeBank(
            prefixCount, frames, amplitudeBase, amplitudeDelta, fraction,
            common, kill, 0.82f, true, activeState, damperStep,
            activeOutput, partials);
        for (int index = 0; index < activeCount; ++index) {
            const int h = activeIndices[index];
            if (std::fabs(fullState[h] - activeState[h]) > 1e-7f)
                return -1.0;
            for (int frame = 0; frame < frames; ++frame) {
                const float a = fullOutput[frame * partials + h];
                const float b = activeOutput[frame * partials + h];
                if (std::fabs(a - b) > 1e-7f)
                    return -1.0;
            }
        }

        // Reset state before timing and consume only live oscillator lanes.
        for (int h = 0; h < partials; ++h)
            fullState[h] = activeState[h] = 0.93f - 0.0001f * float(h);
        float* state = activePrefix ? activeState : fullState;
        const int renderCount = activePrefix ? prefixCount : partials;
        float output[frames * partials] {};
        const auto start = std::chrono::steady_clock::now();
        for (int block = 0; block < blocks; ++block) {
            fmvst::dsp::renderPartialEnvelopeBank(
                renderCount, frames, amplitudeBase, amplitudeDelta, fraction,
                common, kill, 0.82f, true, state, damperStep,
                output, partials);
            if (activeCount > 0) {
                const int index = block % activeCount;
                const int frame = (block * 7) % frames;
                checksum += double(output[frame * partials + activeIndices[index]]);
            }
        }
        const auto stop = std::chrono::steady_clock::now();
        elapsedMs += std::chrono::duration<double, std::milli>(stop - start).count();
    }

    averagePrefix = prefixSum /
        int(sizeof(testNotes) / sizeof(testNotes[0]));
    checksumSink += checksum;
    return elapsedMs;
}

double runCompactionCurveLookupBenchmark(bool sharedSegment) {
    constexpr int oscillators = 256;
    constexpr int partials = fmvst::PianoModel::partials();
    constexpr int blocks = 12000;
    constexpr float masterGain = 0.82f;
    const auto note = fmvst::PianoModel::lookup(60, 96);
    int partialIndices[oscillators];
    float baseGain[oscillators];
    float amplitudes[oscillators];
    for (int i = 0; i < oscillators; ++i) {
        partialIndices[i] = (i / 2) % partials;
        baseGain[i] = 0.35f + 0.001f * float(i % 31);
    }

    double checksum = 0.0;
    const float first = fmvst::pianodata::kPartialTimes[0];
    const float last = fmvst::pianodata::kPartialTimes[
        fmvst::PianoModel::partialPoints() - 1];
    const auto start = std::chrono::steady_clock::now();
    for (int block = 0; block < blocks; ++block) {
        const float phase = float(block % 4096) / 4095.f;
        const float seconds = first + (last - first) * phase;
        const float common = fmvst::PianoModel::envelope(note, seconds);
        if (sharedSegment) {
            fmvst::PianoModel::partialAmplitudeBank(
                note, seconds, partialIndices, oscillators, amplitudes);
        }
        for (int i = 0; i < oscillators; ++i) {
            const float partialAmplitude = sharedSegment
                ? amplitudes[i]
                : fmvst::PianoModel::partialAmplitude(
                    note, partialIndices[i], seconds);
            const float value = partialAmplitude * common *
                                masterGain * baseGain[i];
            checksum += double(value) * (1.0 + 0.0001 * i);
        }
    }
    const auto stop = std::chrono::steady_clock::now();
    checksumSink += checksum;
    return std::chrono::duration<double, std::milli>(stop - start).count();
}


double runPartialPeakLookupBenchmark(bool cached) {
    constexpr int partials = fmvst::PianoModel::partials();
    constexpr int points = fmvst::PianoModel::partialPoints();
    constexpr int iterations = 12000;
    const auto note = fmvst::PianoModel::lookup(60, 96);
    double checksum = 0.0;
    const auto start = std::chrono::steady_clock::now();
    for (int iteration = 0; iteration < iterations; ++iteration) {
        for (int h = 0; h < partials; ++h) {
            float peak = cached ? note.partial[h].peakAmplitude : 0.f;
            if (!cached) {
                for (int point = 0; point < points; ++point)
                    peak = std::max(peak, note.partial[h].amplitude[point]);
            }
            checksum += double(peak) * (1.0 + 0.00001 * h);
        }
    }
    const auto stop = std::chrono::steady_clock::now();
    checksumSink += checksum;
    return std::chrono::duration<double, std::milli>(stop - start).count();
}


double runSympatheticDecayLookupBenchmark(bool fullLookup) {
    constexpr int iterations = 1200;
    constexpr int noteCount = 4;
    constexpr int notes[noteCount] = {36, 60, 84, 96};
    double checksum = 0.0;
    const auto start = std::chrono::steady_clock::now();
    for (int iteration = 0; iteration < iterations; ++iteration) {
        for (int note : notes) {
            const float decay = fullLookup
                ? fmvst::PianoModel::lookup(note, 80).decayT20
                : fmvst::PianoModel::decayT20(note);
            checksum += double(decay) * (1.0 + 0.0001 * note);
        }
    }
    const auto stop = std::chrono::steady_clock::now();
    checksumSink += checksum;
    return std::chrono::duration<double, std::milli>(stop - start).count();
}


double runDamperClosedStepBenchmark(bool cached) {
    constexpr int partials = fmvst::PianoModel::partials();
    constexpr int iterations = 12000;
    constexpr double sampleRate = 48000.0;
    constexpr double ln1000 = 6.90775527898;
    float frequencies[partials];
    for (int h = 0; h < partials; ++h)
        frequencies[h] = 110.f * float(h + 1) *
                         (1.f + 0.0001f * float(h % 17));

    double checksum = 0.0;
    const auto start = std::chrono::steady_clock::now();
    for (int iteration = 0; iteration < iterations; ++iteration) {
        float closedSteps[3];
        if (cached) {
            closedSteps[0] = float(std::exp(-ln1000 / (0.80 * sampleRate)));
            closedSteps[1] = float(std::exp(-ln1000 / (0.63 * sampleRate)));
            closedSteps[2] = float(std::exp(-ln1000 / (0.46 * sampleRate)));
        }
        for (int h = 0; h < partials; ++h) {
            const float frequency = frequencies[h];
            const float closedT60 = frequency < 420.f ? 0.80f
                : (frequency < 1800.f ? 0.63f : 0.46f);
            const float step = cached
                ? closedSteps[frequency < 420.f ? 0 : (frequency < 1800.f ? 1 : 2)]
                : float(std::exp(-ln1000 / (double(closedT60) * sampleRate)));
            checksum += double(step) * (1.0 + 0.0001 * h);
        }
    }
    const auto stop = std::chrono::steady_clock::now();
    checksumSink += checksum;
    return std::chrono::duration<double, std::milli>(stop - start).count();
}


double runSympatheticPrepareLookupBenchmark(bool sharedLookup) {
    constexpr int firstNote = fmvst::Sympathetic::kLowest;
    constexpr int noteCount = fmvst::Sympathetic::kStrings;
    constexpr int iterations = 12;
    double checksum = 0.0;
    const auto start = std::chrono::steady_clock::now();
    for (int iteration = 0; iteration < iterations; ++iteration) {
        for (int note = firstNote; note < firstNote + noteCount; ++note) {
            float cents = 0.f;
            float inharmonicity = 0.f;
            float decayT60 = 0.f;
            float fundamentalExcitation = 0.f;
            if (sharedLookup) {
                const auto measured = fmvst::PianoModel::lookup(note, 80);
                cents = measured.cents;
                inharmonicity = measured.inharmonicity;
                decayT60 = std::clamp(measured.decayT20 * 3.f, 0.45f, 7.f);
                fundamentalExcitation =
                    fmvst::PianoModel::partialAmplitude(measured, 0, 0.40f);
            } else {
                cents = fmvst::PianoModel::pitchCents(note);
                inharmonicity = fmvst::PianoModel::inharmonicity(note);
                const auto measured = fmvst::PianoModel::lookup(note, 80);
                fundamentalExcitation =
                    fmvst::PianoModel::partialAmplitude(measured, 0, 0.40f);
                decayT60 = fmvst::PianoModel::sympatheticT60(note);
            }
            const double baseFrequency = 440.0 * std::exp2(
                (note - 69) / 12.0 + double(cents) / 1200.0);
            checksum += baseFrequency * (1.0 + double(inharmonicity)) +
                        double(decayT60) * 0.2 +
                        double(fundamentalExcitation) * 0.1;
        }
    }
    const auto stop = std::chrono::steady_clock::now();
    checksumSink += checksum;
    return std::chrono::duration<double, std::milli>(stop - start).count();
}


double runSympatheticDirectParameterBenchmark(bool directSource) {
    constexpr int firstNote = fmvst::Sympathetic::kLowest;
    constexpr int noteCount = fmvst::Sympathetic::kStrings;
    constexpr int iterations = 12;
    double checksum = 0.0;
    const auto start = std::chrono::steady_clock::now();
    for (int iteration = 0; iteration < iterations; ++iteration) {
        for (int index = 0; index < noteCount; ++index) {
            const int note = firstNote + index;
            float cents = 0.f;
            float inharmonicity = 0.f;
            float decayT60 = 0.f;
            float fundamentalExcitation = 0.f;
            if (directSource) {
                const auto& measured = fmvst::pianodata::kNotes[index][2];
                cents = measured.cents;
                inharmonicity = measured.inharmonicity;
                decayT60 = std::clamp(measured.decayT20 * 3.f, 0.45f, 7.f);
                fundamentalExcitation = fmvst::PianoModel::curve(
                    measured.partial[0].amplitude,
                    fmvst::pianodata::kPartialTimes,
                    fmvst::PianoModel::partialPoints(), 0.40f);
            } else {
                const auto measured = fmvst::PianoModel::lookup(note, 80);
                cents = measured.cents;
                inharmonicity = measured.inharmonicity;
                decayT60 = std::clamp(measured.decayT20 * 3.f, 0.45f, 7.f);
                fundamentalExcitation =
                    fmvst::PianoModel::partialAmplitude(measured, 0, 0.40f);
            }
            const double baseFrequency = 440.0 * std::exp2(
                (note - 69) / 12.0 + double(cents) / 1200.0);
            checksum += baseFrequency * (1.0 + double(inharmonicity)) +
                        double(decayT60) * 0.2 +
                        double(fundamentalExcitation) * 0.1;
        }
    }
    const auto stop = std::chrono::steady_clock::now();
    checksumSink += checksum;
    return std::chrono::duration<double, std::milli>(stop - start).count();
}

double runFinalCurveFrequencyUpdateBenchmark(bool frozen, int& averageOscillators) {
    constexpr int blocks = 12000;
    constexpr double sampleRate = 48000.0;
    constexpr double radiansPerHz = 6.283185307179586 / sampleRate;
    constexpr double maxFrequency = 19000.0;
    constexpr int testNotes[] = {36, 60, 84, 96};
    const float finalSeconds = fmvst::pianodata::kPartialTimes[
        fmvst::PianoModel::partialPoints() - 1];
    int totalOscillators = 0;
    double checksum = 0.0;
    double elapsedMs = 0.0;

    for (int noteNumber : testNotes) {
        const auto note = fmvst::PianoModel::lookup(noteNumber, 96);
        const double fundamental = 440.0 * std::exp2(
            (noteNumber - 69) / 12.0 + note.cents / 1200.0);
        float startRatios[fmvst::PianoModel::partials()];
        float startStereo[fmvst::PianoModel::partials()];
        fmvst::PianoModel::partialRatioAndStereo(
            note, 0.16f, startRatios, startStereo);

        int activeIndices[fmvst::PianoModel::partials()];
        int activeCount = 0;
        int oscillatorPartial[(fmvst::PianoModel::partials() * 2)];
        double frequencyBase[(fmvst::PianoModel::partials() * 2)];
        float panScale[(fmvst::PianoModel::partials() * 2)];
        float ratiosA[fmvst::PianoModel::partials()];
        float stereoA[fmvst::PianoModel::partials()];
        float ratiosB[fmvst::PianoModel::partials()];
        float stereoB[fmvst::PianoModel::partials()];
        double phaseCos[(fmvst::PianoModel::partials() * 2)] {};
        double phaseSin[(fmvst::PianoModel::partials() * 2)] {};
        float leftPan[(fmvst::PianoModel::partials() * 2)] {};
        float rightPan[(fmvst::PianoModel::partials() * 2)] {};
        int oscillatorCount = 0;

        for (int h = 0; h < fmvst::PianoModel::partials(); ++h) {
            const auto& partial = note.partial[h];
            if (partial.peakAmplitude < 1e-5f)
                continue;
            const float startFrequency =
                float((h + 1) * fundamental * startRatios[h]);
            if (startFrequency >= std::min(maxFrequency, sampleRate * 0.46))
                continue;

            activeIndices[activeCount++] = h;
            const float splitCents = std::clamp(partial.beatCents, -12.f, 12.f);
            const float unisonLevel = std::clamp(partial.unisonLevel, 0.f, 0.90f);
            if (oscillatorCount < (fmvst::PianoModel::partials() * 2)) {
                oscillatorPartial[oscillatorCount] = h;
                frequencyBase[oscillatorCount] = double(h + 1) * fundamental;
                panScale[oscillatorCount] = 1.f;
                ++oscillatorCount;
            }
            const double companionHz = double(startFrequency) *
                std::exp2(double(splitCents) / 1200.0);
            if (unisonLevel > 0.015f && companionHz < std::min(maxFrequency, sampleRate * 0.46) &&
                oscillatorCount < (fmvst::PianoModel::partials() * 2)) {
                oscillatorPartial[oscillatorCount] = h;
                frequencyBase[oscillatorCount] = double(h + 1) * fundamental *
                    std::exp2(double(splitCents) / 1200.0);
                panScale[oscillatorCount] = -0.65f;
                ++oscillatorCount;
            }
        }
        totalOscillators += oscillatorCount;

        // Confirm that both measured trajectories are constant after their
        // final sample before benchmarking cached oscillator coefficients.
        fmvst::PianoModel::partialRatioAndStereoBank(
            note, finalSeconds, activeIndices, activeCount, ratiosA, stereoA);
        fmvst::PianoModel::partialRatioAndStereoBank(
            note, finalSeconds + 0.25f, activeIndices, activeCount, ratiosB, stereoB);
        for (int index = 0; index < activeCount; ++index) {
            const int h = activeIndices[index];
            if (std::fabs(ratiosA[h] - ratiosB[h]) > 1e-7f ||
                std::fabs(stereoA[h] - stereoB[h]) > 1e-7f)
                return -1.0;
        }

        const auto start = std::chrono::steady_clock::now();
        for (int block = 0; block < blocks; ++block) {
            if (!frozen || block == 0) {
                fmvst::PianoModel::partialRatioAndStereoBank(
                    note, finalSeconds + 0.01f, activeIndices, activeCount,
                    ratiosA, stereoA);
                for (int i = 0; i < oscillatorCount; ++i) {
                    const int h = oscillatorPartial[i];
                    const double hz = frequencyBase[i] * ratiosA[h];
                    const double omega = hz * radiansPerHz;
                    phaseCos[i] = std::cos(omega);
                    phaseSin[i] = std::sin(omega);
                    const float pan = std::clamp(
                        stereoA[h] * panScale[i], -0.8f, 0.8f);
                    leftPan[i] = 1.f - pan;
                    rightPan[i] = 1.f + pan;
                }
            }
            if (oscillatorCount > 0) {
                const int i = block % oscillatorCount;
                checksum += phaseCos[i] * 0.125 +
                            phaseSin[i] * 0.0625 +
                            double(leftPan[i] + rightPan[i]) * 0.0001;
            }
        }
        const auto stop = std::chrono::steady_clock::now();
        elapsedMs += std::chrono::duration<double, std::milli>(stop - start).count();
    }

    averageOscillators = totalOscillators /
        int(sizeof(testNotes) / sizeof(testNotes[0]));
    checksumSink += checksum;
    return elapsedMs;
}

double runFrequencyUpdateBenchmark(bool cached) {
    constexpr int oscillators = 256;
    constexpr int partials = 128;
    constexpr int blocks = 12000;
    constexpr double sampleRate = 48000.0;
    constexpr double f0 = 440.0;
    constexpr double radiansPerHz = 6.283185307179586 / sampleRate;
    double frequencyBase[oscillators] {};
    double splitCents[oscillators] {};
    float measuredRatio[partials] {};
    int harmonic[oscillators] {};
    double sum = 0.0;
    for (int i = 0; i < oscillators; ++i) {
        harmonic[i] = i % partials;
        splitCents[i] = (i & 1) ? 4.3 : -3.7;
        frequencyBase[i] = double(harmonic[i] + 1) * f0 *
                           std::exp2(splitCents[i] / 1200.0);
    }
    const auto start = std::chrono::steady_clock::now();
    for (int block = 0; block < blocks; ++block) {
        const double glide = 0.997 + 0.0000004 * double(block);
        for (int h = 0; h < partials; ++h)
            measuredRatio[h] = 1.f + 0.00001f * float((block + h) % 37);
        for (int i = 0; i < oscillators; ++i) {
            const int h = harmonic[i];
            const double hz = cached
                ? frequencyBase[i] * measuredRatio[h] * glide
                : double(h + 1) * f0 * measuredRatio[h] *
                  std::exp2(splitCents[i] / 1200.0) * glide;
            const double om = cached
                ? hz * radiansPerHz
                : 6.283185307179586 * hz / sampleRate;
            sum += std::cos(om) * 0.25 + std::sin(om) * 0.125;
        }
    }
    const auto stop = std::chrono::steady_clock::now();
    checksumSink += sum;
    return std::chrono::duration<double, std::milli>(stop - start).count();
}


double runPartialCurveLookupBenchmark(bool sharedSegment) {
    constexpr int partials = fmvst::PianoModel::partials();
    constexpr int points = fmvst::PianoModel::partialPoints();
    constexpr int blocks = 12000;
    const auto data = fmvst::PianoModel::lookup(60, 96);
    float ratios[partials] {};
    float stereo[partials] {};
    double checksum = 0.0;
    const float first = fmvst::pianodata::kPartialTimes[0];
    const float last = fmvst::pianodata::kPartialTimes[points - 1];
    const auto start = std::chrono::steady_clock::now();
    for (int block = 0; block < blocks; ++block) {
        const float phase = float(block % 4096) / 4095.f;
        const float seconds = first + (last - first) * phase;
        if (sharedSegment) {
            fmvst::PianoModel::partialRatioAndStereo(
                data, seconds, ratios, stereo);
        } else {
            for (int h = 0; h < partials; ++h) {
                ratios[h] = fmvst::PianoModel::partialRatio(data, h, seconds);
                stereo[h] = fmvst::PianoModel::partialStereo(data, h, seconds);
            }
        }
        for (int h = 0; h < partials; ++h)
            checksum += double(ratios[h]) * 0.75 + double(stereo[h]) * 0.25;
    }
    const auto stop = std::chrono::steady_clock::now();
    checksumSink += checksum;
    return std::chrono::duration<double, std::milli>(stop - start).count();
}


void locateCurveSegmentForBenchmark(
    const float* times, int count, float seconds,
    int& segment, float& fraction, std::uint64_t& segmentAdvances) {
    if (count <= 1 || seconds <= times[0]) {
        segment = 0;
        fraction = 0.f;
        return;
    }
    while (segment < count - 2 && seconds > times[segment + 1]) {
        ++segment;
        ++segmentAdvances;
    }
    if (seconds >= times[count - 1]) {
        segment = count - 2;
        fraction = 1.f;
        return;
    }
    const float span = std::max(1e-6f, times[segment + 1] - times[segment]);
    fraction = std::clamp((seconds - times[segment]) / span, 0.f, 1.f);
}

double runCurveSegmentCacheBenchmark(
    bool persistent, std::uint64_t& segmentAdvances, double& checksum) {
    constexpr int blocks = 20000;
    constexpr double sampleRate = 48000.0;
    int partialSegment = 0;
    int envelopeSegment = 0;
    double sum = 0.0;
    const auto start = std::chrono::steady_clock::now();
    for (int block = 0; block < blocks; ++block) {
        int blockPartialSegment = persistent ? partialSegment : 0;
        int blockEnvelopeSegment = persistent ? envelopeSegment : 0;
        for (int frame = 0; frame < fmvst::kChunk; ++frame) {
            const float seconds = float(
                double(block * fmvst::kChunk + frame) / sampleRate);
            float partialFraction = 0.f;
            float envelopeFraction = 0.f;
            locateCurveSegmentForBenchmark(
                fmvst::pianodata::kPartialTimes,
                fmvst::PianoModel::partialPoints(),
                seconds, blockPartialSegment, partialFraction, segmentAdvances);
            locateCurveSegmentForBenchmark(
                fmvst::pianodata::kEnvelopeTimes,
                fmvst::PianoModel::envelopePoints(),
                seconds, blockEnvelopeSegment, envelopeFraction, segmentAdvances);
            sum += (double(blockPartialSegment) + partialFraction) * 0.75 +
                   (double(blockEnvelopeSegment) + envelopeFraction) * 0.25;
        }
        if (persistent) {
            partialSegment = blockPartialSegment;
            envelopeSegment = blockEnvelopeSegment;
        }
    }
    const auto stop = std::chrono::steady_clock::now();
    checksum = sum;
    checksumSink += sum;
    return std::chrono::duration<double, std::milli>(stop - start).count();
}

double runActivePartialCurveBankBenchmark(bool activeOnly) {
    constexpr int partials = fmvst::PianoModel::partials();
    constexpr int blocks = 12000;
    constexpr double sampleRate = 48000.0;
    constexpr double maxFrequency = 19000.0;
    constexpr int testNotes[] = {36, 60, 84, 96};
    float ratios[partials];
    float stereo[partials];
    double checksum = 0.0;
    const float first = fmvst::pianodata::kPartialTimes[0];
    const float last = fmvst::pianodata::kPartialTimes[
        fmvst::PianoModel::partialPoints() - 1];
    const auto start = std::chrono::steady_clock::now();

    for (int noteNumber : testNotes) {
        const auto note = fmvst::PianoModel::lookup(noteNumber, 96);
        const double fundamental = 440.0 * std::exp2((noteNumber - 69) / 12.0 +
                                                     note.cents / 1200.0);
        float startRatios[partials];
        float startStereo[partials];
        fmvst::PianoModel::partialRatioAndStereo(
            note, 0.16f, startRatios, startStereo);
        // Mirror PianoVoice's note-start list: one ascending entry per
        // active partial, independent of whether a unison companion is added.
        int activeIndices[partials];
        int activeCount = 0;
        for (int h = 0; h < partials; ++h) {
            const auto& partial = note.partial[h];
            if (partial.peakAmplitude < 1e-5f)
                continue;
            const double frequency =
                double(h + 1) * fundamental * startRatios[h];
            if (frequency >= std::min(maxFrequency, sampleRate * 0.46))
                continue;
            activeIndices[activeCount++] = h;
            // A unison companion shares h, so no second index is stored.
        }

        for (int block = 0; block < blocks; ++block) {
            const float phase = float(block % 4096) / 4095.f;
            const float seconds = first + (last - first) * phase;
            if (activeOnly) {
                fmvst::PianoModel::partialRatioAndStereoBank(
                    note, seconds, activeIndices, activeCount, ratios, stereo);
            } else {
                fmvst::PianoModel::partialRatioAndStereo(
                    note, seconds, ratios, stereo);
            }
            for (int i = 0; i < activeCount; ++i) {
                const int h = activeIndices[i];
                checksum += double(ratios[h]) * 0.75 + double(stereo[h]) * 0.25;
            }
        }
    }
    const auto stop = std::chrono::steady_clock::now();
    checksumSink += checksum;
    return std::chrono::duration<double, std::milli>(stop - start).count();
}

double runNoteStartCurveLookupBenchmark(bool sharedSegment) {
    constexpr int partials = fmvst::PianoModel::partials();
    constexpr int points = fmvst::PianoModel::partialPoints();
    constexpr int blocks = 12000;
    constexpr float fundamental = 440.f;
    constexpr float maxFrequency = 19000.f;
    const auto note = fmvst::PianoModel::lookup(60, 96);
    float ratios[partials];
    float stereo[partials];
    float calibrationAmplitude[partials];
    float calibrationStereo[partials];
    bool hasAmplitude[partials] {};
    for (int h = 0; h < partials; ++h) {
        for (int point = 0; point < points; ++point)
            hasAmplitude[h] = hasAmplitude[h] ||
                note.partial[h].amplitude[point] >= 1e-5f;
    }

    double checksum = 0.0;
    const float first = fmvst::pianodata::kPartialTimes[0];
    const float last = fmvst::pianodata::kPartialTimes[points - 1];
    const auto start = std::chrono::steady_clock::now();
    for (int block = 0; block < blocks; ++block) {
        const float phase = float(block % 4096) / 4095.f;
        const float seconds = first + (last - first) * phase;
        if (sharedSegment) {
            fmvst::PianoModel::partialRatioAndStereo(
                note, seconds, ratios, stereo);
            fmvst::PianoModel::partialAmplitudeAndStereo(
                note, seconds, calibrationAmplitude, calibrationStereo);
        }

        for (int h = 0; h < partials; ++h) {
            const float amplitude = sharedSegment
                ? calibrationAmplitude[h]
                : fmvst::PianoModel::partialAmplitude(note, h, seconds);
            const float widthStereo = sharedSegment
                ? calibrationStereo[h]
                : fmvst::PianoModel::partialStereo(note, h, seconds);
            checksum += double(amplitude) * 0.2 + double(widthStereo) * 0.15;
            const float damperRatio = sharedSegment
                ? ratios[h]
                : fmvst::PianoModel::partialRatio(note, h, seconds);
            const float damperFrequency =
                float(h + 1) * fundamental * damperRatio;
            checksum += double(damperFrequency) * 1e-5;
            if (!hasAmplitude[h])
                continue;

            const float oscillatorRatio = sharedSegment
                ? ratios[h]
                : fmvst::PianoModel::partialRatio(note, h, seconds);
            const float frequency =
                float(h + 1) * fundamental * oscillatorRatio;
            if (frequency >= maxFrequency)
                continue;

            const float primaryStereo = sharedSegment
                ? stereo[h]
                : fmvst::PianoModel::partialStereo(note, h, seconds);
            checksum += double(primaryStereo) * 0.25;

            float splitCents = std::clamp(note.partial[h].beatCents, -12.f, 12.f);
            float splitSign = splitCents < 0.f ? -1.f : 1.f;
            if (std::fabs(splitCents) < 0.05f)
                splitSign = (h & 1) ? 1.f : -1.f;
            const double companionHz =
                frequency * std::exp2(double(splitCents) / 1200.0);
            if (note.partial[h].unisonLevel > 0.015f &&
                companionHz < maxFrequency) {
                const float companionStereo = sharedSegment
                    ? stereo[h]
                    : fmvst::PianoModel::partialStereo(note, h, seconds);
                checksum += double(companionStereo) * 0.125;
            }
        }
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
    constexpr int kPartials = 128;
    float amplitudeBase[kPartials] {}, amplitudeDelta[kPartials] {};
    float scalarDamper[kPartials] {}, selectedDamper[kPartials] {};
    float damperStep[kPartials] {};
    float fraction[kFrames] {}, common[kFrames] {}, kill[kFrames] {};
    float scalarEnvelope[kFrames][kPartials] {};
    float selectedEnvelope[kFrames][kPartials] {};
    initializeEnvelope(amplitudeBase, amplitudeDelta, scalarDamper, damperStep);
    for (int p = 0; p < kPartials; ++p)
        selectedDamper[p] = scalarDamper[p];
    for (int frame = 0; frame < kFrames; ++frame) {
        fraction[frame] = 0.015f * float(frame);
        common[frame] = 0.92f - 0.006f * float(frame);
        kill[frame] = 1.f - 0.003f * float(frame);
    }
    const double fourSourceAggregationMs = runZeroWeightLookupSourceBenchmark(false);
    const double activeSourceAggregationMs = runZeroWeightLookupSourceBenchmark(true);
    const double activeSourceAggregationSpeedup = activeSourceAggregationMs > 0.0
        ? fourSourceAggregationMs / activeSourceAggregationMs : 0.0;
    std::printf(
        "Zero-weight source aggregation microbenchmark (4 registers, 2 velocity regions, 600 iterations)\n"
        "  four-source loop: %.3f ms\n"
        "  active-source loop: %.3f ms\n"
        "  speedup: %.3fx\n",
        fourSourceAggregationMs, activeSourceAggregationMs,
        activeSourceAggregationSpeedup);

    const double scannedActivityMs = runPartialActivityLookupBenchmark(false);
    const double cachedActivityMs = runPartialActivityLookupBenchmark(true);
    const double activitySpeedup = cachedActivityMs > 0.0
        ? scannedActivityMs / cachedActivityMs : 0.0;
    std::printf(
        "Note-start partial-activity lookup microbenchmark (4 source notes, 128 partials, 22 points, 12000 iterations)\n"
        "  energy scan: %.3f ms\n"
        "  cached flag: %.3f ms\n"
        "  speedup: %.3fx\n",
        scannedActivityMs, cachedActivityMs, activitySpeedup);

    const double scalarEnvelopeMs = runEnvelopeKernel(
        fmvst::dsp::renderPartialEnvelopeBankScalar, scalarDamper,
        amplitudeBase, amplitudeDelta, fraction, common, kill,
        damperStep, &scalarEnvelope[0][0]);
    const double selectedEnvelopeMs = runEnvelopeKernel(
        fmvst::dsp::renderPartialEnvelopeBank, selectedDamper,
        amplitudeBase, amplitudeDelta, fraction, common, kill,
        damperStep, &selectedEnvelope[0][0]);
    const double envelopeSpeedup = selectedEnvelopeMs > 0.0
        ? scalarEnvelopeMs / selectedEnvelopeMs : 0.0;

    std::printf(
        "Partial-envelope microbenchmark (128 partials, 32 frames/call, 20000 iterations)\n"
        "  scalar:  %.3f ms\n"
        "  selected: %.3f ms\n"
        "  speedup: %.3fx\n",
        scalarEnvelopeMs, selectedEnvelopeMs, envelopeSpeedup);

    int averageActivePrefix = 0;
    int ignoredAveragePrefix = 0;
    const double fullPartialEnvelopeMs =
        runPartialEnvelopePrefixBenchmark(false, ignoredAveragePrefix);
    const double activePartialEnvelopeMs =
        runPartialEnvelopePrefixBenchmark(true, averageActivePrefix);
    if (fullPartialEnvelopeMs <= 0.0 || activePartialEnvelopeMs <= 0.0) {
        std::fprintf(stderr, "Active-prefix partial-envelope parity check failed.\\n");
        return 1;
    }
    const double activePartialEnvelopeSpeedup = activePartialEnvelopeMs > 0.0
        ? fullPartialEnvelopeMs / activePartialEnvelopeMs : 0.0;
    std::printf(
        "Active-prefix partial-envelope microbenchmark (4 registers, 1200 blocks each)\n"
        "  full 128 partials: %.3f ms\n"
        "  active prefix:     %.3f ms\n"
        "  average prefix:    %d / 128 partials\n"
        "  speedup: %.3fx\n",
        fullPartialEnvelopeMs, activePartialEnvelopeMs,
        averageActivePrefix, activePartialEnvelopeSpeedup);

    const double scalarCompactionMs = runCompactionCurveLookupBenchmark(false);
    const double batchedCompactionMs = runCompactionCurveLookupBenchmark(true);
    const double compactionSpeedup = batchedCompactionMs > 0.0
        ? scalarCompactionMs / batchedCompactionMs : 0.0;
    std::printf(
        "Voice-compaction amplitude lookup microbenchmark (256 oscillators, 12000 blocks)\n"
        "  scalar lookups: %.3f ms\n"
        "  shared segment: %.3f ms\n"
        "  speedup: %.3fx\n",
        scalarCompactionMs, batchedCompactionMs, compactionSpeedup);

    const double scalarPeakMs = runPartialPeakLookupBenchmark(false);
    const double cachedPeakMs = runPartialPeakLookupBenchmark(true);
    const double peakSpeedup = cachedPeakMs > 0.0 ? scalarPeakMs / cachedPeakMs : 0.0;
    std::printf(
        "Note-start partial peak lookup microbenchmark (128 partials, 22 points, 12000 iterations)\n"
        "  curve scan: %.3f ms\n"
        "  cached peak: %.3f ms\n"
        "  speedup: %.3fx\n",
        scalarPeakMs, cachedPeakMs, peakSpeedup);

    const double fullSympatheticLookupMs = runSympatheticDecayLookupBenchmark(true);
    const double scalarSympatheticLookupMs = runSympatheticDecayLookupBenchmark(false);
    const double sympatheticLookupSpeedup = scalarSympatheticLookupMs > 0.0
        ? fullSympatheticLookupMs / scalarSympatheticLookupMs : 0.0;
    std::printf(
        "Sympathetic note-decay lookup microbenchmark (4 notes, 1200 iterations)\n"
        "  full model lookup: %.3f ms\n"
        "  scalar note decay: %.3f ms\n"
        "  speedup: %.3fx\n",
        fullSympatheticLookupMs, scalarSympatheticLookupMs, sympatheticLookupSpeedup);

    const double uncachedDamperStepMs = runDamperClosedStepBenchmark(false);
    const double cachedDamperStepMs = runDamperClosedStepBenchmark(true);
    const double damperStepSpeedup = cachedDamperStepMs > 0.0
        ? uncachedDamperStepMs / cachedDamperStepMs : 0.0;
    std::printf(
        "Closed damper coefficient microbenchmark (128 partials, 12000 note starts)\n"
        "  per-partial exp: %.3f ms\n"
        "  three cached exp: %.3f ms\n"
        "  speedup: %.3fx\n",
        uncachedDamperStepMs, cachedDamperStepMs, damperStepSpeedup);

    const double fullSympatheticNoteMs = runSympatheticDirectParameterBenchmark(false);
    const double directSympatheticNoteMs = runSympatheticDirectParameterBenchmark(true);
    const double directSympatheticSpeedup = directSympatheticNoteMs > 0.0
        ? fullSympatheticNoteMs / directSympatheticNoteMs : 0.0;
    std::printf(
        "Sympathetic direct velocity-layer lookup microbenchmark (88 strings, 12 passes)\n"
        "  full interpolated note: %.3f ms\n"
        "  direct scalars + fundamental curve: %.3f ms\n"
        "  speedup: %.3fx\n",
        fullSympatheticNoteMs, directSympatheticNoteMs, directSympatheticSpeedup);

    const double repeatedSympatheticLookupMs = runSympatheticPrepareLookupBenchmark(false);
    const double sharedSympatheticLookupMs = runSympatheticPrepareLookupBenchmark(true);
    const double sharedSympatheticSpeedup = sharedSympatheticLookupMs > 0.0
        ? repeatedSympatheticLookupMs / sharedSympatheticLookupMs : 0.0;
    std::printf(
        "Sympathetic 88-string setup lookup microbenchmark (12 passes)\n"
        "  repeated full model lookups: %.3f ms\n"
        "  one shared measured lookup: %.3f ms\n"
        "  speedup: %.3fx\n",
        repeatedSympatheticLookupMs, sharedSympatheticLookupMs,
        sharedSympatheticSpeedup);

    int averageFinalCurveOscillators = 0;
    int ignoredFinalCurveOscillators = 0;
    const double repeatedFinalCurveUpdateMs =
        runFinalCurveFrequencyUpdateBenchmark(false, ignoredFinalCurveOscillators);
    const double frozenFinalCurveUpdateMs =
        runFinalCurveFrequencyUpdateBenchmark(true, averageFinalCurveOscillators);
    if (repeatedFinalCurveUpdateMs <= 0.0 || frozenFinalCurveUpdateMs <= 0.0) {
        std::fprintf(stderr, "Final-curve oscillator bank parity check failed.\n");
        return 1;
    }
    const double frozenFinalCurveSpeedup = frozenFinalCurveUpdateMs > 0.0
        ? repeatedFinalCurveUpdateMs / frozenFinalCurveUpdateMs : 0.0;
    std::printf(
        "Final-curve oscillator frequency/stereo update microbenchmark (4 registers, 12000 blocks each)\n"
        "  repeated update: %.3f ms\n"
        "  frozen bank:    %.3f ms\n"
        "  average oscillators: %d\n"
        "  speedup: %.3fx\n",
        repeatedFinalCurveUpdateMs, frozenFinalCurveUpdateMs,
        averageFinalCurveOscillators, frozenFinalCurveSpeedup);

    const double uncachedFrequencyMs = runFrequencyUpdateBenchmark(false);
    const double cachedFrequencyMs = runFrequencyUpdateBenchmark(true);
    const double frequencySpeedup = cachedFrequencyMs > 0.0
        ? uncachedFrequencyMs / cachedFrequencyMs : 0.0;
    std::printf(
        "Oscillator frequency-update microbenchmark (256 oscillators, 128 partials, 12000 blocks)\n"
        "  recomputed split: %.3f ms\n"
        "  cached split:     %.3f ms\n"
        "  speedup: %.3fx\n",
        uncachedFrequencyMs, cachedFrequencyMs, frequencySpeedup);

    std::uint64_t resetCurveSegmentAdvances = 0;
    std::uint64_t persistentCurveSegmentAdvances = 0;
    double resetCurveSegmentChecksum = 0.0;
    double persistentCurveSegmentChecksum = 0.0;
    const double resetCurveSegmentMs = runCurveSegmentCacheBenchmark(
        false, resetCurveSegmentAdvances, resetCurveSegmentChecksum);
    const double persistentCurveSegmentMs = runCurveSegmentCacheBenchmark(
        true, persistentCurveSegmentAdvances, persistentCurveSegmentChecksum);
    if (resetCurveSegmentMs <= 0.0 || persistentCurveSegmentMs <= 0.0 ||
        std::fabs(resetCurveSegmentChecksum - persistentCurveSegmentChecksum) > 1e-5) {
        std::fprintf(stderr, "Persistent curve segment parity check failed.\n");
        return 1;
    }
    const double persistentCurveSegmentSpeedup =
        resetCurveSegmentMs / persistentCurveSegmentMs;
    std::printf(
        "Persistent per-voice curve segment microbenchmark (2 timelines, 32 frames/block, 20000 blocks)\n"
        "  reset every block: %.3f ms\n"
        "  persistent cursor: %.3f ms\n"
        "  segment advances:  %llu -> %llu\n"
        "  speedup: %.3fx\n",
        resetCurveSegmentMs, persistentCurveSegmentMs,
        static_cast<unsigned long long>(resetCurveSegmentAdvances),
        static_cast<unsigned long long>(persistentCurveSegmentAdvances),
        persistentCurveSegmentSpeedup);

    const double fullFrequencyBankMs = runActivePartialCurveBankBenchmark(false);
    const double activeFrequencyBankMs = runActivePartialCurveBankBenchmark(true);
    const double activeFrequencySpeedup = activeFrequencyBankMs > 0.0
        ? fullFrequencyBankMs / activeFrequencyBankMs : 0.0;
    std::printf(
        "Active harmonic ratio/stereo lookup microbenchmark (4 registers, 12000 blocks each)\n"
        "  full 128-partial bank: %.3f ms\n"
        "  active deduplicated bank: %.3f ms\n"
        "  speedup: %.3fx\n",
        fullFrequencyBankMs, activeFrequencyBankMs, activeFrequencySpeedup);

    const double independentCurveMs = runPartialCurveLookupBenchmark(false);
    const double sharedCurveMs = runPartialCurveLookupBenchmark(true);
    const double curveSpeedup = sharedCurveMs > 0.0
        ? independentCurveMs / sharedCurveMs : 0.0;

    const double independentNoteStartMs = runNoteStartCurveLookupBenchmark(false);
    const double sharedNoteStartMs = runNoteStartCurveLookupBenchmark(true);
    const double noteStartSpeedup = sharedNoteStartMs > 0.0
        ? independentNoteStartMs / sharedNoteStartMs : 0.0;
    std::printf(
        "Partial ratio/stereo curve lookup microbenchmark (128 partials, 12000 blocks)\n"
        "  independent search: %.3f ms\n"
        "  shared segment:     %.3f ms\n"
        "  speedup: %.3fx\n",
        independentCurveMs, sharedCurveMs, curveSpeedup);

    std::printf(
        "Note-start partial curve lookup microbenchmark (128 partials, 12000 blocks)\n"
        "  independent lookups: %.3f ms\n"
        "  shared segment:      %.3f ms\n"
        "  speedup: %.3fx\n",
        independentNoteStartMs, sharedNoteStartMs, noteStartSpeedup);

    return std::isfinite(scalarMs) && std::isfinite(selectedMs) &&
           std::isfinite(fourSourceAggregationMs) &&
           std::isfinite(activeSourceAggregationMs) &&
           std::isfinite(scannedActivityMs) && std::isfinite(cachedActivityMs) &&
           std::isfinite(scalarEnvelopeMs) && std::isfinite(selectedEnvelopeMs) &&
           std::isfinite(scalarCompactionMs) && std::isfinite(batchedCompactionMs) &&
           std::isfinite(scalarPeakMs) && std::isfinite(cachedPeakMs) &&
           std::isfinite(fullSympatheticLookupMs) && std::isfinite(scalarSympatheticLookupMs) &&
           std::isfinite(uncachedDamperStepMs) && std::isfinite(cachedDamperStepMs) &&
           std::isfinite(fullSympatheticNoteMs) &&
           std::isfinite(directSympatheticNoteMs) &&
           std::isfinite(repeatedSympatheticLookupMs) &&
           std::isfinite(sharedSympatheticLookupMs) &&
           std::isfinite(uncachedFrequencyMs) && std::isfinite(cachedFrequencyMs) &&
           repeatedFinalCurveUpdateMs > 0.0 && frozenFinalCurveUpdateMs > 0.0 &&
           std::isfinite(independentCurveMs) && std::isfinite(sharedCurveMs) &&
           std::isfinite(fullFrequencyBankMs) && std::isfinite(activeFrequencyBankMs) &&
           std::isfinite(independentNoteStartMs) && std::isfinite(sharedNoteStartMs) &&
           resetCurveSegmentMs > 0.0 && persistentCurveSegmentMs > 0.0 &&
           fullPartialEnvelopeMs > 0.0 && activePartialEnvelopeMs > 0.0 ? 0 : 1;
}
