#include "src/measurement/NoteAnalysis.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <numeric>
#include <utility>
#include <vector>

namespace fmvst::measurement {
namespace {

constexpr double kPi = 3.1415926535897932384626433832795;

constexpr std::array<double, kNativeEnvelopePointCount> kEnvelopeTimes {{
    0.000, 0.005, 0.010, 0.015, 0.020, 0.030, 0.040, 0.055, 0.075,
    0.100, 0.140, 0.200, 0.280, 0.400, 0.560, 0.800, 1.200, 1.800,
    2.600, 3.800, 5.500, 8.000, 10.0, 12.0, 14.0, 16.0, 18.0
}};

void setError(NoteAnalysisError& error, const char* code,
              std::string message) {
    error.code = code;
    error.message = std::move(message);
}

void relayProgress(const NoteAnalysisProgressCallback& callback,
                   const char* stage, int midi, int velocity,
                   std::uint64_t completed, std::uint64_t total,
                   std::string detail = {}) {
    if (callback)
        callback({stage, midi, velocity, completed, total, std::move(detail)});
}

double db(double value) noexcept {
    return 20.0 * std::log10(std::max(value, 1e-15));
}

double clamp(double value, double lower, double upper) noexcept {
    return std::max(lower, std::min(value, upper));
}

double selectedChannelMean(const AudioSummary& summary,
                           AnalysisChannel channel) noexcept {
    switch (channel) {
    case AnalysisChannel::Left: return summary.leftMean;
    case AnalysisChannel::Right: return summary.rightMean;
    case AnalysisChannel::Side: return summary.sideMean;
    case AnalysisChannel::Mid: return summary.midMean;
    case AnalysisChannel::Mono:
    default: return summary.monoMean;
    }
}

double selectedChannelPeak(const AudioSummary& summary,
                           AnalysisChannel channel) noexcept {
    switch (channel) {
    case AnalysisChannel::Left: return summary.leftPeak;
    case AnalysisChannel::Right: return summary.rightPeak;
    case AnalysisChannel::Side: return summary.sidePeak;
    case AnalysisChannel::Mid: return summary.midPeak;
    case AnalysisChannel::Mono:
    default: return summary.monoPeak;
    }
}

bool checkCancelled(const std::atomic<bool>* cancel) noexcept {
    return cancel != nullptr && cancel->load(std::memory_order_relaxed);
}

bool findPeak(const SpectralProfile& spectrum, double expectedHz,
              double toleranceHz, double minimumAmplitude,
              SpectralPeak& peak) noexcept {
    return peakInBand(spectrum, expectedHz, toleranceHz, peak) &&
           peak.amplitude >= minimumAmplitude;
}

bool analyzeStereoBalance(const SpectralProfile& left,
                          const SpectralProfile& right,
                          double frequencyHz, double& balance) noexcept {
    SpectralPeak leftPeak;
    SpectralPeak rightPeak;
    const double tolerance = std::max(4.0, frequencyHz * 0.025);
    const bool hasLeft = peakInBand(left, frequencyHz, tolerance, leftPeak);
    const bool hasRight = peakInBand(right, frequencyHz, tolerance, rightPeak);
    const double leftLevel = hasLeft ? leftPeak.amplitude : 0.0;
    const double rightLevel = hasRight ? rightPeak.amplitude : 0.0;
    balance = clamp((rightLevel - leftLevel) /
        std::max(rightLevel + leftLevel, 1e-15), -0.85, 0.85);
    return hasLeft || hasRight;
}

} // namespace

double expectedPianoFrequency(int midi) noexcept {
    return 440.0 * std::pow(2.0, (static_cast<double>(midi) - 69.0) / 12.0);
}

double predictedPianoPartialFrequency(int harmonic, double fundamentalHz,
                                     double inharmonicity) noexcept {
    if (harmonic <= 0 || !std::isfinite(fundamentalHz) ||
        !std::isfinite(inharmonicity) || fundamentalHz <= 0.0)
        return 0.0;
    const double order = static_cast<double>(harmonic);
    const double stretch = std::max(
        0.0, 1.0 + inharmonicity * (order * order - 1.0));
    return order * fundamentalHz * std::sqrt(stretch);
}

bool analyzeStablePianoNote(AudioFileReader& reader, int midi, int velocity,
                            StableNoteAnalysis& result,
                            NoteAnalysisError& error,
                            const std::atomic<bool>* cancel,
                            const NoteAnalysisProgressCallback& progress) {
    error = {};
    result = {};
    result.midi = midi;
    result.velocity = velocity;
    if (midi < 21 || midi > 108) {
        setError(error, "midi-out-of-range",
            "PURE PIANO note analysis supports MIDI keys 21 through 108.");
        return false;
    }
    if (velocity < 1 || velocity > 127) {
        setError(error, "velocity-out-of-range",
            "MIDI velocity must be in the range 1 through 127.");
        return false;
    }

    const AudioFileInfo& info = reader.info();
    if (info.sampleRate < 22050 || info.sampleRate > 192000) {
        setError(error, "sample-rate-out-of-range",
            "Supported analysis sample rates are 22050 through 192000 Hz.");
        return false;
    }
    if (info.channels != 1 && info.channels != 2) {
        setError(error, "unsupported-channel-layout",
            "PURE PIANO note analysis accepts mono or stereo recordings only.");
        return false;
    }
    if (info.frames == 0) {
        setError(error, "empty-audio",
            "The selected audio recording contains no frames.");
        return false;
    }
    if (checkCancelled(cancel)) {
        setError(error, "cancelled", "Note analysis was cancelled.");
        return false;
    }

    result.sampleRate = info.sampleRate;
    result.channels = info.channels;
    result.frames = info.frames;
    result.durationSeconds =
        static_cast<double>(info.frames) / info.sampleRate;
    relayProgress(progress, "Summarizing source audio", midi, velocity, 0, 1);

    AudioSummary summary;
    SignalAnalysisError signalError;
    if (!summarizeAudio(reader, summary, signalError, cancel)) {
        setError(error, signalError.code.c_str(), signalError.message);
        return false;
    }
    result.analysisChannel = summary.analysisChannel;
    result.sampleRms = summary.sampleRms;
    result.signalPeak = selectedChannelPeak(summary, summary.analysisChannel);
    result.audioPeak = summary.audioPeak;
    result.clippingFraction = summary.clippingFraction;
    result.stereoCorrelation = summary.stereoCorrelation;
    result.stereoWidthDb = db(summary.sideRms /
        std::max(summary.midRms, 1e-15));
    relayProgress(progress, "Source audio summarized", midi, velocity, 1, 1);

    FrameEnvelope envelope;
    if (!computeFrameRms(reader, summary.analysisChannel, envelope,
                         signalError, 2.5, cancel)) {
        setError(error, signalError.code.c_str(), signalError.message);
        return false;
    }
    if (envelope.rms.empty()) {
        setError(error, "empty-frame-envelope",
            "Frame RMS analysis did not produce an envelope.");
        return false;
    }

    result.onsetSeconds = onsetFromEnvelope(envelope);
    const auto peak = std::max_element(
        envelope.rms.begin(), envelope.rms.end());
    const std::size_t peakIndex = static_cast<std::size_t>(
        peak - envelope.rms.begin());
    result.decayT20Seconds = decayFitT20(envelope, peakIndex);

    const std::size_t onsetIndex = std::min(
        envelope.rms.size() - 1,
        static_cast<std::size_t>(result.onsetSeconds / envelope.frameSeconds));
    const std::size_t attackEnd = std::min(
        envelope.rms.size(),
        std::max(onsetIndex + 1, static_cast<std::size_t>(
            (result.onsetSeconds + 0.25) / envelope.frameSeconds)));
    const double peakAttack = *std::max_element(
        envelope.rms.begin() + static_cast<std::ptrdiff_t>(onsetIndex),
        envelope.rms.begin() + static_cast<std::ptrdiff_t>(attackEnd));
    const double threshold10 = peakAttack * 0.10;
    const double threshold90 = peakAttack * 0.90;
    auto onsetBegin = envelope.rms.begin() +
        static_cast<std::ptrdiff_t>(onsetIndex);
    auto attackFinish = envelope.rms.begin() +
        static_cast<std::ptrdiff_t>(attackEnd);
    const auto index10 = std::find_if(onsetBegin, attackFinish,
        [threshold10](double value) { return value >= threshold10; });
    const auto index90 = std::find_if(onsetBegin, attackFinish,
        [threshold90](double value) { return value >= threshold90; });
    result.attackSeconds = 0.028;
    if (index10 != attackFinish && index90 != attackFinish) {
        result.attackSeconds = clamp(
            static_cast<double>(index90 - index10) * envelope.frameSeconds,
            0.003, 0.18);
    }

    const auto sampledEnvelope = sampleEnvelopeCurve(
        envelope, result.onsetSeconds,
        std::vector<double>(kEnvelopeTimes.begin(), kEnvelopeTimes.end()));
    for (std::size_t i = 0; i < sampledEnvelope.size(); ++i) {
        result.envelope[i] = clamp(
            sampledEnvelope[i] / result.sampleRms, 0.0, 8.0);
    }
    relayProgress(progress, "Envelope and decay measured", midi, velocity, 1, 1);

    const double expectedHz = expectedPianoFrequency(midi);
    result.stableWindowSeconds = clamp(48.0 / expectedHz, 0.24, 1.50);
    result.partialWindowSeconds = clamp(5.0 / expectedHz, 0.05, 0.18);
    result.frequencyWindowSeconds = clamp(
        12.0 / expectedHz, result.partialWindowSeconds, 0.55);
    const double stableCentre = std::min(
        result.onsetSeconds + std::max(
            0.34, result.stableWindowSeconds * 0.70),
        std::max(
            result.onsetSeconds + result.stableWindowSeconds * 0.50,
            result.durationSeconds - result.stableWindowSeconds * 0.50));

    SpectralProfile stableSpectrum;
    SignalAnalysisError spectralError;
    double stableAnalysisCentre = stableCentre;
    double stableAnalysisWindow = result.stableWindowSeconds;
    if (!computeSpectrum(reader, result.analysisChannel,
                         stableAnalysisCentre, stableAnalysisWindow,
                         stableSpectrum, spectralError, cancel)) {
        stableAnalysisCentre = std::max(
            result.onsetSeconds + 0.06, result.durationSeconds - 0.20);
        stableAnalysisWindow = 0.18;
        if (!computeSpectrum(reader, result.analysisChannel,
                             stableAnalysisCentre, stableAnalysisWindow,
                             stableSpectrum, spectralError, cancel)) {
            setError(error, spectralError.code.c_str(),
                "Insufficient audio for stable spectral analysis: " +
                spectralError.message);
            return false;
        }
    }

    SpectralPeak fundamental;
    if (!findPeak(stableSpectrum, expectedHz,
                  std::max(4.0, expectedHz * 0.075), 1e-7,
                  fundamental)) {
        setError(error, "fundamental-not-found",
            "The expected piano fundamental was not detected in the stable window.");
        return false;
    }
    const double stableStopSeconds = stableSpectrum.stopSeconds;
    const double stableDuration = stableStopSeconds -
        stableSpectrum.startSeconds;
    double fundamentalHz = 0.0;
    if (!refineFrequencyPeak(
            reader, result.analysisChannel, stableSpectrum,
            fundamental.frequencyHz, fundamentalHz,
            std::max(2.0 / std::max(stableDuration, 0.03), 0.5),
            5, &spectralError, cancel)) {
        setError(error, spectralError.code.c_str(), spectralError.message);
        return false;
    }
    result.pitchCents = 1200.0 * std::log2(fundamentalHz / expectedHz);

    std::vector<double> inharmonicityCandidates;
    for (int harmonic = 2; harmonic <= 3; ++harmonic) {
        const double target = harmonic * fundamentalHz;
        const double tolerance = harmonic == 2
            ? std::max(4.0, std::min(target * 0.40, fundamentalHz * 0.72))
            : std::max(4.0, std::min(target * 0.08, fundamentalHz * 0.24));
        SpectralPeak picked;
        if (!findPeak(stableSpectrum, target, tolerance,
                      result.sampleRms * 0.00015, picked))
            continue;
        double refined = 0.0;
        if (!refineFrequencyPeak(
                reader, result.analysisChannel, stableSpectrum,
                picked.frequencyHz, refined,
                std::max(2.0 / std::max(stableDuration, 0.03), 0.5),
                5, &spectralError, cancel)) {
            if (spectralError.code == "cancelled") {
                setError(error, spectralError.code.c_str(), spectralError.message);
                return false;
            }
            continue;
        }
        const double ratio2 = (refined / target) * (refined / target);
        const double candidate = (ratio2 - 1.0) /
            std::max(harmonic * harmonic - 1.0, 1e-9);
        if (candidate >= 0.0 && candidate <= 0.2505)
            inharmonicityCandidates.push_back(candidate);
    }
    if (!inharmonicityCandidates.empty()) {
        std::sort(inharmonicityCandidates.begin(),
                  inharmonicityCandidates.end());
        if (inharmonicityCandidates.size() == 1) {
            result.inharmonicity = inharmonicityCandidates.front();
        } else {
            result.inharmonicity = 0.5 * (
                inharmonicityCandidates[0] +
                inharmonicityCandidates[1]);
        }
    }
    result.inharmonicity = clamp(result.inharmonicity, 1e-7, 0.25);

    SpectralProfile stableLeft;
    SpectralProfile stableRight;
    const bool hasStereoProfiles = info.channels == 2 &&
        computeSpectrum(reader, AnalysisChannel::Left, stableCentre, 0.24,
                        stableLeft, spectralError, cancel) &&
        computeSpectrum(reader, AnalysisChannel::Right, stableCentre, 0.24,
                        stableRight, spectralError, cancel);

    relayProgress(progress, "Tracking stable piano partials",
                  midi, velocity, 0, kNativePartialCount);
    for (int harmonic = 1;
         harmonic <= static_cast<int>(kNativePartialCount); ++harmonic) {
        if (checkCancelled(cancel)) {
            setError(error, "cancelled", "Stable partial analysis was cancelled.");
            return false;
        }
        const double predictedHz = predictedPianoPartialFrequency(
            harmonic, fundamentalHz, result.inharmonicity);
        if (predictedHz >= info.sampleRate * 0.47) {
            relayProgress(progress, "Tracking stable piano partials",
                          midi, velocity, harmonic, kNativePartialCount,
                          "Above Nyquist analysis ceiling");
            continue;
        }
        ++result.searchablePartialCount;
        const double previousHz = harmonic > 1
            ? predictedPianoPartialFrequency(
                harmonic - 1, fundamentalHz, result.inharmonicity)
            : 0.0;
        const double nextHz = harmonic < static_cast<int>(kNativePartialCount)
            ? predictedPianoPartialFrequency(
                harmonic + 1, fundamentalHz, result.inharmonicity)
            : predictedHz + std::max(predictedHz - previousHz, fundamentalHz);
        const double neighborSpacing = std::min(
            predictedHz - previousHz, nextHz - predictedHz);
        const double tolerance = std::max(
            4.0, std::min(predictedHz * 0.035, neighborSpacing * 0.42));
        SpectralPeak picked;
        if (!findPeak(stableSpectrum, predictedHz, tolerance,
                      result.sampleRms * 0.00015, picked)) {
            relayProgress(progress, "Tracking stable piano partials",
                          midi, velocity, harmonic, kNativePartialCount);
            continue;
        }

        double refined = 0.0;
        if (!refineFrequencyPeak(
                reader, result.analysisChannel, stableSpectrum,
                picked.frequencyHz, refined,
                std::max(2.0 / std::max(stableDuration, 0.03), 0.5),
                5, &spectralError, cancel)) {
            if (spectralError.code == "cancelled") {
                setError(error, spectralError.code.c_str(), spectralError.message);
                return false;
            }
            relayProgress(progress, "Tracking stable piano partials",
                          midi, velocity, harmonic, kNativePartialCount,
                          spectralError.message);
            continue;
        }

        StablePartial& partial =
            result.partials[static_cast<std::size_t>(harmonic - 1)];
        partial.detected = true;
        partial.stableRatio = refined /
            (static_cast<double>(harmonic) * fundamentalHz);
        partial.frequencyCorrection = refined /
            std::max(picked.frequencyHz, 1e-12);
        partial.refinedFrequencyHz = refined;
        partial.amplitude = picked.amplitude / result.sampleRms;
        if (hasStereoProfiles) {
            analyzeStereoBalance(stableLeft, stableRight,
                                 picked.frequencyHz, partial.stereo);
        }

        const UnisonSpread unison = twoPeakSpread(
            stableSpectrum, refined, std::max(4.0, refined * 0.025));
        if (unison.found) {
            partial.unisonLevel = unison.secondaryRatio;
            const double secondaryHz =
                static_cast<double>(unison.secondaryBin) *
                stableSpectrum.frequencyResolution;
            double refinedSecondaryHz = secondaryHz;
            if (!refineFrequencyPeak(
                    reader, result.analysisChannel, stableSpectrum,
                    secondaryHz, refinedSecondaryHz,
                    std::max(2.0 / std::max(stableDuration, 0.03), 0.5),
                    5, &spectralError, cancel)) {
                if (spectralError.code == "cancelled") {
                    setError(error, spectralError.code.c_str(), spectralError.message);
                    return false;
                }
                refinedSecondaryHz = secondaryHz;
            }
            partial.beatCents = 1200.0 * std::log2(
                std::max(refinedSecondaryHz, 1e-6) /
                std::max(refined, 1e-6));
            const double secondaryPhase =
                stableSpectrum.phase[unison.secondaryBin] + 0.5 * kPi -
                2.0 * kPi * secondaryHz *
                    (stableSpectrum.startSeconds - result.onsetSeconds);
            partial.secondaryPhaseRadians = std::atan2(
                std::sin(secondaryPhase), std::cos(secondaryPhase));
        }
        ++result.detectedPartialCount;
        relayProgress(progress, "Tracking stable piano partials",
                      midi, velocity, harmonic, kNativePartialCount);
    }

    result.partialDetectionRatio =
        static_cast<double>(result.detectedPartialCount) /
        static_cast<double>(std::max<std::size_t>(
            result.searchablePartialCount, 1));
    result.stableAnalysisComplete = true;
    result.timeTrajectoryComplete = false;
    relayProgress(progress, "Stable spectral analysis complete",
                  midi, velocity, result.detectedPartialCount,
                  result.searchablePartialCount,
                  "Time-varying partial/noise/body analysis remains separate");
    return true;
}

} // namespace fmvst::measurement
