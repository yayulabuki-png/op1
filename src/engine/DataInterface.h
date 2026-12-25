// High-resolution Meta Piano data adapter.
// All note/velocity-dependent measurements are kept behind PianoModel.
#pragma once
#include "MetaPianoData.h"
#include "PresetFile.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <mutex>
#include <vector>

namespace fmvst {

struct PianoModel {
    static constexpr int keys() { return pianodata::kKeys; }
    static constexpr int layers() { return pianodata::kLayers; }
    static constexpr int partials() { return pianodata::kPartials; }
    static constexpr int noiseBands() { return pianodata::kNoiseBands; }
    static constexpr int bodyModes() { return pianodata::kBodyModes; }
    static constexpr int envelopePoints() { return pianodata::kEnvelopePoints; }
    static constexpr int partialPoints() { return pianodata::kPartialPoints; }

    // Touch every measured parameter page once during engine preparation.
    // The binary contains no PCM/waveform material; this only makes the scalar
    // synthesis model resident before the first note is played.
    static void preload() {
        static std::once_flag once;
        std::call_once(once, [] {
            double checksum = 0.0;
            const auto touch = [&checksum](const float& value) {
                const volatile float* resident = &value;
                checksum += *resident;
            };
            for (int key = 0; key < keys(); ++key) {
                for (int layer = 0; layer < layers(); ++layer) {
                    const auto& note = pianodata::kNotes[key][layer];
                    touch(note.cents);
                    touch(note.inharmonicity);
                    touch(note.attack);
                    touch(note.decayT20);
                    touch(note.rms);
                    touch(note.sustainGain);
                    touch(note.stereoCorr);
                    touch(note.stereoWidthDb);
                    for (float value : note.envelope)
                        touch(value);
                    for (const auto& band : note.noise)
                        for (float value : band)
                            touch(value);
                    for (const auto& band : note.noisePan)
                        for (float value : band)
                            touch(value);
                    for (float value : note.bodyAmp)
                        touch(value);
                    for (float value : note.bodyPan)
                        touch(value);
                    for (const auto& partial : note.partial) {
                        touch(partial.phase);
                        touch(partial.secondaryPhase);
                        touch(partial.beatCents);
                        touch(partial.unisonLevel);
                        touch(partial.decayT20);
                        for (float value : partial.amplitude)
                            touch(value);
                        for (float value : partial.ratio)
                            touch(value);
                        for (float value : partial.stereo)
                            touch(value);
                    }
                }
            }
            static volatile double residentParameterFingerprint = 0.0;
            residentParameterFingerprint = checksum;
        });
    }

    static int midi(int i) { return pianodata::kMidi[i]; }
    static int velocity(int i) { return pianodata::kVelocity[i]; }
    static float noiseHz(int i) { return pianodata::kNoiseHz[i]; }
    static float bodyModeHz(int i) {
        const auto preset = detail::RuntimePresetStore::acquire();
        return preset.bodyModeHz(i);
    }
    static float bodyModeTau(int i) {
        const auto preset = detail::RuntimePresetStore::acquire();
        return preset.bodyModeTau(i);
    }
    static float referenceRms() {
        const auto preset = detail::RuntimePresetStore::acquire();
        return preset.referenceRms();
    }

    struct SympatheticParameters {
        float cents = 0.0f;
        float inharmonicity = 0.0002f;
        float decayT20 = 2.5f;
        float fundamentalExcitation = 0.0f;
    };

    static SympatheticParameters sympatheticParameters(int note) {
        const int midiNote = std::clamp(note, midi(0), midi(keys() - 1));
        const int keyIndex = midiNote - midi(0);
        const auto preset = detail::RuntimePresetStore::acquire();
        const auto& measured = preset.sympatheticNote(keyIndex);
        SympatheticParameters out;
        out.cents = measured.cents;
        out.inharmonicity = measured.inharmonicity;
        out.decayT20 = measured.decayT20;
        out.fundamentalExcitation = measured.partial[0].hasAmplitude
            ? curve(measured.partial[0].amplitude, pianodata::kPartialTimes,
                    partialPoints(), 0.40f)
            : 0.0f;
        return out;
    }

    using PresetScope = detail::RuntimePresetStore::Scope;

    static bool loadPresetFromFile(const std::filesystem::path& path,
                                   std::string* error = nullptr) {
        return detail::RuntimePresetStore::load(path, error);
    }

    static bool loadPresetFromBytes(const void* bytes, size_t size,
                                    std::string* error = nullptr) {
        return detail::RuntimePresetStore::loadBytes(bytes, size, error);
    }

    static bool readPresetBytes(const std::filesystem::path& path,
                                std::vector<char>& bytes,
                                std::string* error = nullptr) {
        return detail::RuntimePresetStore::readFileBytes(path, bytes, error);
    }

    static uint64_t presetGeneration() noexcept {
        return detail::RuntimePresetStore::generation();
    }

    static void resetPreset() noexcept {
        detail::RuntimePresetStore::reset();
    }

    static bool acousticEvent(std::uint32_t eventId, int note, int velocity,
                              AcousticEventModel& output,
                              std::uint32_t variant = 0) noexcept {
        const auto preset = detail::RuntimePresetStore::acquire();
        return preset.findAcousticEvent(eventId, note, velocity, variant, output);
    }

    static std::uint32_t acousticEventVariantCount(
        std::uint32_t eventId, int note, int velocity) noexcept {
        const auto preset = detail::RuntimePresetStore::acquire();
        return preset.acousticEventVariantCount(eventId, note, velocity);
    }

    static bool loadKontaktPlaybackBankFromBytes(
        const void* bytes, size_t size, std::string* error = nullptr) {
        return detail::RuntimePresetStore::loadKontaktPlaybackBankBytes(
            bytes, size, error);
    }

    static std::shared_ptr<const KontaktPlaybackBank> kontaktPlaybackBank() noexcept {
        return detail::RuntimePresetStore::kontaktPlaybackBank();
    }

    static void clearKontaktPlaybackBank() noexcept {
        detail::RuntimePresetStore::clearKontaktPlaybackBank();
    }

    static size_t microphoneCount() noexcept {
        const auto preset = detail::RuntimePresetStore::acquire();
        return preset.microphoneCount();
    }

    static size_t referenceMicrophoneIndex() noexcept {
        const auto preset = detail::RuntimePresetStore::acquire();
        return preset.referenceMicrophoneIndex();
    }

    static bool microphoneTransfer(size_t index,
                                   MicrophoneTransferModel& output) noexcept {
        const auto preset = detail::RuntimePresetStore::acquire();
        return preset.microphoneTransfer(index, output);
    }

    static bool microphoneProfile(size_t index,
                                  AcousticMicrophoneProfile& output) {
        const auto preset = detail::RuntimePresetStore::acquire();
        return preset.microphoneProfile(index, output);
    }

    struct Partial {
        float phase = 0.f;
        float secondaryPhase = 0.f;
        float beatCents = 0.f;
        float unisonLevel = 0.f;
        float decayT20 = 0.f;
        float peakAmplitude = 0.f;
        float amplitude[pianodata::kPartialPoints] {};
        float ratio[pianodata::kPartialPoints] {};
        float stereo[pianodata::kPartialPoints] {};
    };

    struct Interp {
        float cents = 0.f;
        float inharmonicity = 0.0002f;
        float attack = 0.028f;
        float decayT20 = 2.5f;
        float rms = 0.f;
        float sustainGain = 1.f;
        float stereoCorr = 0.f;
        float stereoWidthDb = 0.f;
        float envelope[pianodata::kEnvelopePoints] {};
        float noise[pianodata::kNoiseBands][pianodata::kPartialPoints] {};
        float noisePan[pianodata::kNoiseBands][pianodata::kPartialPoints] {};
        float bodyAmp[pianodata::kBodyModes] {};
        float bodyPan[pianodata::kBodyModes] {};
        Partial partial[pianodata::kPartials] {};
    };

    static Interp lookup(int note, int velocityValue) {
        const auto preset = detail::RuntimePresetStore::acquire();
        Interp out {};
        out.cents = out.attack = out.decayT20 = out.rms = out.sustainGain = 0.f;
        out.stereoCorr = out.stereoWidthDb = 0.f;
        const int key = std::clamp(note, midi(0), midi(keys() - 1));
        int k0 = 0;
        while (k0 < keys() - 2 && key >= midi(k0 + 1))
            ++k0;
        const int k1 = k0 + 1;
        const float kx = std::clamp(
            (key - midi(k0)) / float(midi(k1) - midi(k0)), 0.f, 1.f);

        const int velocity = std::clamp(velocityValue, 1, 127);
        const auto velocityAtK0 = preset.velocitySelection(k0, velocity);
        const auto velocityAtK1 = preset.velocitySelection(k1, velocity);
        const float v0Lower = std::cos(velocityAtK0.fraction * 1.57079632679f);
        const float v0Upper = std::sin(velocityAtK0.fraction * 1.57079632679f);
        const float v1Lower = std::cos(velocityAtK1.fraction * 1.57079632679f);
        const float v1Upper = std::sin(velocityAtK1.fraction * 1.57079632679f);
        const float w[4] = {
            (1.f - kx) * v0Lower,
            kx * v1Lower,
            (1.f - kx) * v0Upper,
            kx * v1Upper
        };
        const pianodata::Note* src[4] = {
            velocityAtK0.lower,
            velocityAtK1.lower,
            velocityAtK0.upper,
            velocityAtK1.upper
        };
        // Integer MIDI notes and velocity layers usually leave half or more
        // source weights exactly zero. Build an ordered active-source list
        // once so the large curve/partial loops do not visit zero-weight data.
        int activeSources[4];
        int activeSourceCount = 0;
        for (int i = 0; i < 4; ++i) {
            if (w[i] > 0.f)
                activeSources[activeSourceCount++] = i;
        }

        float weightSum = 0.f;
        float weightPowerSum = 0.f;
        for (int i = 0; i < 4; ++i) {
            weightSum += w[i];
            weightPowerSum += w[i] * w[i];
        }
        const float invWeightSum = 1.f / std::max(weightSum, 1e-6f);
        const float invWeightPower = 1.f / std::max(weightPowerSum, 1e-6f);
        float logB = 0.f;
        float rmsPower = 0.f;
        for (int sourceIndex = 0; sourceIndex < activeSourceCount; ++sourceIndex) {
            const int i = activeSources[sourceIndex];
            const float wn = w[i] * invWeightSum;
            out.cents += wn * src[i]->cents;
            logB += wn * std::log(std::max(src[i]->inharmonicity, 1e-7f));
            out.attack += wn * src[i]->attack;
            out.decayT20 += wn * src[i]->decayT20;
            rmsPower += w[i] * w[i] * src[i]->rms * src[i]->rms;
            out.sustainGain += wn * src[i]->sustainGain;
            out.stereoCorr += wn * src[i]->stereoCorr;
            out.stereoWidthDb += wn * src[i]->stereoWidthDb;
        }
        out.rms = std::sqrt(std::max(0.f, rmsPower * invWeightPower));
        out.inharmonicity = std::exp(logB);
        out.sustainGain = std::clamp(out.sustainGain, 0.5f, 2.0f);

        for (int point = 0; point < envelopePoints(); ++point) {
            float energy = 0.f;
            for (int sourceIndex = 0; sourceIndex < activeSourceCount; ++sourceIndex) {
                const int i = activeSources[sourceIndex];
                const float value = src[i]->envelope[point];
                energy += w[i] * w[i] * value * value;
            }
            out.envelope[point] = std::sqrt(std::max(0.f, energy * invWeightPower));
        }
        for (int band = 0; band < noiseBands(); ++band) {
            for (int point = 0; point < partialPoints(); ++point) {
                float energy = 0.f;
                float pan = 0.f;
                for (int sourceIndex = 0; sourceIndex < activeSourceCount; ++sourceIndex) {
                    const int i = activeSources[sourceIndex];
                    const float value = src[i]->noise[band][point];
                    energy += w[i] * w[i] * value * value;
                    pan += w[i] * invWeightSum * src[i]->noisePan[band][point];
                }
                out.noise[band][point] = std::sqrt(std::max(0.f, energy * invWeightPower));
                out.noisePan[band][point] = std::clamp(pan, -0.85f, 0.85f);
            }
        }
        for (int mode = 0; mode < bodyModes(); ++mode) {
            float energy = 0.f;
            float pan = 0.f;
            for (int sourceIndex = 0; sourceIndex < activeSourceCount; ++sourceIndex) {
                const int i = activeSources[sourceIndex];
                const float value = src[i]->bodyAmp[mode];
                energy += w[i] * w[i] * value * value;
                pan += w[i] * invWeightSum * src[i]->bodyPan[mode];
            }
            out.bodyAmp[mode] = std::sqrt(std::max(0.f, energy * invWeightPower));
            out.bodyPan[mode] = std::clamp(pan, -0.85f, 0.85f);
        }

        for (int h = 0; h < partials(); ++h) {
            Partial& dst = out.partial[h];
            float validWeight = 0.f;
            float phaseSin = 0.f;
            float phaseCos = 0.f;
            float secondaryPhaseSin = 0.f;
            float secondaryPhaseCos = 0.f;
            for (int sourceIndex = 0; sourceIndex < activeSourceCount; ++sourceIndex) {
                const int i = activeSources[sourceIndex];
                const auto& source = src[i]->partial[h];
                if (!source.hasAmplitude)
                    continue;
                validWeight += w[i];
                dst.beatCents += w[i] * source.beatCents;
                dst.unisonLevel += w[i] * source.unisonLevel;
                dst.decayT20 += w[i] * source.decayT20;
                phaseSin += w[i] * std::sin(source.phase);
                phaseCos += w[i] * std::cos(source.phase);
                secondaryPhaseSin += w[i] * std::sin(source.secondaryPhase);
                secondaryPhaseCos += w[i] * std::cos(source.secondaryPhase);
                for (int point = 0; point < partialPoints(); ++point) {
                    dst.amplitude[point] += w[i] * w[i] *
                        source.amplitude[point] * source.amplitude[point];
                    dst.ratio[point] += w[i] * source.ratio[point];
                    dst.stereo[point] += w[i] * source.stereo[point];
                }
            }
            if (validWeight > 1e-5f) {
                const float inv = 1.f / validWeight;
                dst.beatCents *= inv;
                dst.unisonLevel = std::clamp(dst.unisonLevel * inv, 0.f, 0.9f);
                dst.decayT20 = std::clamp(dst.decayT20 * inv, 0.15f, 18.f);
                dst.phase = std::atan2(phaseSin, phaseCos);
                dst.secondaryPhase = std::atan2(secondaryPhaseSin, secondaryPhaseCos);
                for (int point = 0; point < partialPoints(); ++point) {
                    dst.amplitude[point] = std::sqrt(
                        std::max(0.f, dst.amplitude[point] * invWeightPower));
                    dst.peakAmplitude = std::max(
                        dst.peakAmplitude, dst.amplitude[point]);
                    dst.ratio[point] = std::clamp(
                        dst.ratio[point] * inv,
                        detail::kMinPartialFrequencyRatio,
                        detail::kMaxPartialFrequencyRatio);
                    dst.stereo[point] = std::clamp(dst.stereo[point] * inv, -0.85f, 0.85f);
                }
            } else {
                dst.decayT20 = 2.5f;
                for (int point = 0; point < partialPoints(); ++point)
                    dst.ratio[point] = 1.f;
            }
        }

        out.attack = std::clamp(out.attack, 0.003f, 0.18f);
        out.decayT20 = std::clamp(out.decayT20, 0.15f, 18.f);
        out.inharmonicity = std::clamp(out.inharmonicity, 1e-7f, 0.25f);
        return out;
    }

    static float curve(const float* values, const float* times, int count, float seconds) {
        if (values == nullptr || times == nullptr || count <= 0)
            return 0.f;
        if (seconds <= times[0])
            return values[0];
        if (seconds >= times[count - 1])
            return values[count - 1];
        const float* upper = std::upper_bound(times, times + count, seconds);
        const int hi = std::clamp(int(upper - times), 1, count - 1);
        const int lo = hi - 1;
        const float span = std::max(1e-6f, times[hi] - times[lo]);
        const float x = std::clamp((seconds - times[lo]) / span, 0.f, 1.f);
        return values[lo] + (values[hi] - values[lo]) * x;
    }

    static float envelope(const Interp& data, float seconds) {
        return curve(data.envelope, pianodata::kEnvelopeTimes, envelopePoints(), seconds);
    }

    static float partialAmplitude(const Interp& data, int partial, float seconds) {
        if (partial < 0 || partial >= partials())
            return 0.f;
        return curve(data.partial[partial].amplitude, pianodata::kPartialTimes,
                     partialPoints(), seconds);
    }

    static float partialRatio(const Interp& data, int partial, float seconds) {
        if (partial < 0 || partial >= partials())
            return 1.f;
        return curve(data.partial[partial].ratio, pianodata::kPartialTimes,
                     partialPoints(), seconds);
    }

    static float partialStereo(const Interp& data, int partial, float seconds) {
        if (partial < 0 || partial >= partials())
            return 0.f;
        return curve(data.partial[partial].stereo, pianodata::kPartialTimes,
                     partialPoints(), seconds);
    }

    // Ratio and stereo trajectories share the same time axis. Locate the
    // active segment once for the whole partial bank instead of performing
    // two independent upper_bound searches for every partial.
    static void partialRatioAndStereo(
        const Interp& data, float seconds,
        float* ratios, float* stereo) {
        if (ratios == nullptr || stereo == nullptr)
            return;
        constexpr int count = pianodata::kPartialPoints;
        const float* times = pianodata::kPartialTimes;
        const bool before = seconds <= times[0];
        const bool after = seconds >= times[count - 1];
        int segment = 0;
        float fraction = 0.f;
        if (!before && !after) {
            const float* upper = std::upper_bound(times, times + count, seconds);
            const int hi = std::clamp(int(upper - times), 1, count - 1);
            segment = hi - 1;
            const float span = std::max(1e-6f, times[hi] - times[segment]);
            fraction = std::clamp(
                (seconds - times[segment]) / span, 0.f, 1.f);
        }
        for (int h = 0; h < partials(); ++h) {
            const auto& partial = data.partial[h];
            if (before) {
                ratios[h] = partial.ratio[0];
                stereo[h] = partial.stereo[0];
            } else if (after) {
                ratios[h] = partial.ratio[count - 1];
                stereo[h] = partial.stereo[count - 1];
            } else {
                ratios[h] = partial.ratio[segment] +
                    (partial.ratio[segment + 1] - partial.ratio[segment]) * fraction;
                stereo[h] = partial.stereo[segment] +
                    (partial.stereo[segment + 1] - partial.stereo[segment]) * fraction;
            }
        }
    }


    // The render path only needs harmonics represented by active oscillators.
    // Resolve the shared curve segment once and interpolate each active harmonic
    // at most once, even when primary/companion unison oscillators share an index.
    // Output slots for inactive indices are deliberately left untouched.
    static void partialRatioAndStereoBank(
        const Interp& data, float seconds,
        const int* partialIndices, int oscillatorCount,
        float* ratios, float* stereo, int* cachedSegment = nullptr) {
        if (partialIndices == nullptr || ratios == nullptr || stereo == nullptr ||
            oscillatorCount <= 0)
            return;
        constexpr int count = pianodata::kPartialPoints;
        // Callers pass an ordered active-harmonic list. Repeated adjacent
        // indices (for unison oscillators) need only one curve interpolation.
        int previousPartial = -1;
        const float* times = pianodata::kPartialTimes;
        const bool before = seconds <= times[0];
        const bool after = seconds >= times[count - 1];
        int segment = 0;
        float fraction = 0.f;
        if (before) {
            segment = 0;
        } else if (after) {
            segment = count - 2;
            fraction = 1.f;
        } else {
            if (cachedSegment != nullptr) {
                // Voice time is monotonic. Reuse the previous segment and
                // advance only across curve points crossed since the last
                // block instead of binary-searching the full timeline.
                segment = std::clamp(*cachedSegment, 0, count - 2);
                while (segment > 0 && seconds < times[segment])
                    --segment;
                while (segment < count - 2 && seconds > times[segment + 1])
                    ++segment;
            } else {
                const float* upper = std::upper_bound(times, times + count, seconds);
                const int hi = std::clamp(int(upper - times), 1, count - 1);
                segment = hi - 1;
            }
            const float span = std::max(
                1e-6f, times[segment + 1] - times[segment]);
            fraction = std::clamp(
                (seconds - times[segment]) / span, 0.f, 1.f);
        }
        if (cachedSegment != nullptr)
            *cachedSegment = segment;
        for (int i = 0; i < oscillatorCount; ++i) {
            const int h = partialIndices[i];
            if (h < 0 || h >= partials() || h == previousPartial)
                continue;
            previousPartial = h;
            const auto& partial = data.partial[h];
            if (before) {
                ratios[h] = partial.ratio[0];
                stereo[h] = partial.stereo[0];
            } else if (after) {
                ratios[h] = partial.ratio[count - 1];
                stereo[h] = partial.stereo[count - 1];
            } else {
                ratios[h] = partial.ratio[segment] +
                    (partial.ratio[segment + 1] - partial.ratio[segment]) * fraction;
                stereo[h] = partial.stereo[segment] +
                    (partial.stereo[segment + 1] - partial.stereo[segment]) * fraction;
            }
        }
    }

    // Amplitude and stereo trajectories also share one time axis. Use one
    // segment lookup for both values across the full partial bank.
    static void partialAmplitudeAndStereo(
        const Interp& data, float seconds,
        float* amplitudes, float* stereo) {
        if (amplitudes == nullptr || stereo == nullptr)
            return;
        constexpr int count = pianodata::kPartialPoints;
        const float* times = pianodata::kPartialTimes;
        const bool before = seconds <= times[0];
        const bool after = seconds >= times[count - 1];
        int segment = 0;
        float fraction = 0.f;
        if (!before && !after) {
            const float* upper = std::upper_bound(times, times + count, seconds);
            const int hi = std::clamp(int(upper - times), 1, count - 1);
            segment = hi - 1;
            const float span = std::max(1e-6f, times[hi] - times[segment]);
            fraction = std::clamp(
                (seconds - times[segment]) / span, 0.f, 1.f);
        }
        for (int h = 0; h < partials(); ++h) {
            const auto& partial = data.partial[h];
            if (before) {
                amplitudes[h] = partial.amplitude[0];
                stereo[h] = partial.stereo[0];
            } else if (after) {
                amplitudes[h] = partial.amplitude[count - 1];
                stereo[h] = partial.stereo[count - 1];
            } else {
                amplitudes[h] = partial.amplitude[segment] +
                    (partial.amplitude[segment + 1] -
                     partial.amplitude[segment]) * fraction;
                stereo[h] = partial.stereo[segment] +
                    (partial.stereo[segment + 1] -
                     partial.stereo[segment]) * fraction;
            }
        }
    }

    static float noiseStereo(const Interp& data, int band, float seconds) {
        if (band < 0 || band >= noiseBands())
            return 0.f;
        return curve(data.noisePan[band], pianodata::kPartialTimes,
                     partialPoints(), seconds);
    }

    static float noiseAmplitude(const Interp& data, int band, float seconds) {
        if (band < 0 || band >= noiseBands())
            return 0.f;
        return curve(data.noise[band], pianodata::kPartialTimes, partialPoints(), seconds);
    }

    static float pitchCents(int note) {
        return lookup(note, 80).cents;
    }

    static float inharmonicity(int note) {
        return lookup(note, 80).inharmonicity;
    }

    static float decayT20(int note) {
        // sympatheticT60() needs only the note-level decay at velocity 80
        // (fixed layer 2). Avoid constructing the full interpolated model,
        // including 128 partial curves, noise bands and body-mode data.
        const int key = std::clamp(note, midi(0), midi(keys() - 1));
        int k0 = 0;
        while (k0 < keys() - 2 && key >= midi(k0 + 1))
            ++k0;
        const int k1 = k0 + 1;
        const float keyFraction = std::clamp(
            (key - midi(k0)) / float(midi(k1) - midi(k0)), 0.f, 1.f);
        const auto preset = detail::RuntimePresetStore::acquire();
        const float lower = preset.sympatheticNote(k0).decayT20;
        const float upper = preset.sympatheticNote(k1).decayT20;
        return std::clamp(
            lower + (upper - lower) * keyFraction, 0.15f, 18.f);
    }

    static float sympatheticT60(int note) {
        // T20 is the time to decay by 20 dB; extrapolate to 60 dB
        // for an exponential tail, with a practical resonator cap.
        // The selected preset may contain an arbitrary count of measured velocity
        // profiles; sympathetic tuning uses the profile closest to velocity 80.
        return std::clamp(decayT20(note) * 3.0f, 0.45f, 7.0f);
    }

    // Compacting can inspect the same partial more than once because unison
    // oscillators share a harmonic index. Locate the time segment once, then
    // interpolate only the active oscillator indices.
    static void partialAmplitudeBank(
        const Interp& data, float seconds,
        const int* partialIndices, int oscillatorCount, float* amplitudes) {
        if (partialIndices == nullptr || amplitudes == nullptr || oscillatorCount <= 0)
            return;
        constexpr int count = pianodata::kPartialPoints;
        const float* times = pianodata::kPartialTimes;
        const bool before = seconds <= times[0];
        const bool after = seconds >= times[count - 1];
        int segment = 0;
        float fraction = 0.f;
        if (!before && !after) {
            const float* upper = std::upper_bound(times, times + count, seconds);
            const int hi = std::clamp(int(upper - times), 1, count - 1);
            segment = hi - 1;
            const float span = std::max(1e-6f, times[hi] - times[segment]);
            fraction = std::clamp(
                (seconds - times[segment]) / span, 0.f, 1.f);
        }
        for (int i = 0; i < oscillatorCount; ++i) {
            const int partialIndex = partialIndices[i];
            if (partialIndex < 0 || partialIndex >= partials()) {
                amplitudes[i] = 0.f;
                continue;
            }
            const auto& curveValues = data.partial[partialIndex].amplitude;
            if (before) {
                amplitudes[i] = curveValues[0];
            } else if (after) {
                amplitudes[i] = curveValues[count - 1];
            } else {
                amplitudes[i] = curveValues[segment] +
                    (curveValues[segment + 1] - curveValues[segment]) * fraction;
            }
        }
    }

};

} // namespace fmvst
