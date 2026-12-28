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

constexpr std::array<double, kNativePartialTrackPointCount> kPartialTimes {{
    0.025, 0.045, 0.070, 0.100, 0.140, 0.200, 0.280, 0.380,
    0.520, 0.700, 0.920, 1.200, 1.550, 2.000, 2.600, 3.300,
    4.200, 5.300, 6.700, 8.400, 10.500, 13.000
}};

constexpr std::array<double, kNativeNoiseBandCount + 1> kNoiseEdges {{
    25.0, 60.0, 120.0, 240.0, 480.0, 960.0,
    1920.0, 3840.0, 7680.0, 14000.0, 22000.0
}};

double interpolateEnvelope(
    const std::array<double, kNativeEnvelopePointCount>& values,
    double timeSeconds) noexcept {
    if (!std::isfinite(timeSeconds) || timeSeconds < kEnvelopeTimes.front() ||
        timeSeconds > kEnvelopeTimes.back())
        return 0.0;
    const auto upper = std::upper_bound(
        kEnvelopeTimes.begin(), kEnvelopeTimes.end(), timeSeconds);
    if (upper == kEnvelopeTimes.begin())
        return values.front();
    if (upper == kEnvelopeTimes.end())
        return values.back();
    const std::size_t right = static_cast<std::size_t>(
        upper - kEnvelopeTimes.begin());
    const std::size_t left = right - 1;
    const double span = kEnvelopeTimes[right] - kEnvelopeTimes[left];
    const double fraction = span > 0.0
        ? (timeSeconds - kEnvelopeTimes[left]) / span : 0.0;
    return values[left] * (1.0 - fraction) + values[right] * fraction;
}

double interpolatePartialAmplitude(
    const std::array<double, kNativePartialTrackPointCount>& values,
    double timeSeconds) noexcept {
    if (!std::isfinite(timeSeconds) ||
        timeSeconds < kPartialTimes.front() ||
        timeSeconds > kPartialTimes.back())
        return 0.0;
    const auto upper = std::upper_bound(
        kPartialTimes.begin(), kPartialTimes.end(), timeSeconds);
    if (upper == kPartialTimes.begin())
        return values.front();
    if (upper == kPartialTimes.end())
        return values.back();
    const std::size_t right = static_cast<std::size_t>(
        upper - kPartialTimes.begin());
    const std::size_t left = right - 1;
    const double span = kPartialTimes[right] - kPartialTimes[left];
    const double fraction = span > 0.0
        ? (timeSeconds - kPartialTimes[left]) / span : 0.0;
    return values[left] * (1.0 - fraction) + values[right] * fraction;
}

bool analyzePartialTrajectories(
    AudioFileReader& reader, StableNoteAnalysis& result,
    double fundamentalHz, const std::atomic<bool>* cancel,
    const NoteAnalysisProgressCallback& progress,
    NoteAnalysisError& error) {
    std::array<std::array<double, kNativePartialTrackPointCount>,
               kNativePartialCount> amplitudes {};
    std::array<std::array<double, kNativePartialTrackPointCount>,
               kNativePartialCount> ratios {};
    std::array<std::array<double, kNativePartialTrackPointCount>,
               kNativePartialCount> stereo {};
    std::array<double, kNativeEnvelopePointCount> envelope = result.envelope;
    const bool hasStereo = result.channels == 2;

    relayProgress(progress, "Tracking partial time trajectories",
                  result.midi, result.velocity, 0,
                  kNativePartialTrackPointCount);

    for (std::size_t timeIndex = 0;
         timeIndex < kNativePartialTrackPointCount; ++timeIndex) {
        if (checkCancelled(cancel)) {
            setError(error, "cancelled",
                "Partial time-trajectory analysis was cancelled.");
            return false;
        }

        const double relativeTime = kPartialTimes[timeIndex];
        const double partialCentre = std::max(
            relativeTime, 0.5 * result.partialWindowSeconds);
        const double frequencyCentre = std::max(
            relativeTime, 0.5 * result.frequencyWindowSeconds);

        SpectralProfile partialSpectrum;
        SignalAnalysisError spectralError;
        const bool hasPartialSpectrum = computeSpectrum(
            reader, result.analysisChannel,
            result.onsetSeconds + partialCentre,
            result.partialWindowSeconds,
            partialSpectrum, spectralError, cancel);
        if (!hasPartialSpectrum) {
            if (spectralError.code == "cancelled") {
                setError(error, spectralError.code.c_str(), spectralError.message);
                return false;
            }
            if (spectralError.code != "spectral-window-too-short") {
                setError(error, spectralError.code.c_str(),
                    "Could not compute partial trajectory spectrum: " +
                    spectralError.message);
                return false;
            }
            for (std::size_t h = 0; h < kNativePartialCount; ++h) {
                const auto& partial = result.partials[h];
                amplitudes[h][timeIndex] = 0.0;
                ratios[h][timeIndex] = partial.detected
                    ? partial.stableRatio : 1.0;
                stereo[h][timeIndex] = partial.detected
                    ? partial.stereo : 0.0;
            }
            relayProgress(progress, "Tracking partial time trajectories",
                          result.midi, result.velocity,
                          timeIndex + 1, kNativePartialTrackPointCount,
                          "Insufficient audio near end of recording");
            continue;
        }

        SpectralProfile frequencySpectrum;
        const bool hasFrequencySpectrum = computeSpectrum(
            reader, result.analysisChannel,
            result.onsetSeconds + frequencyCentre,
            result.frequencyWindowSeconds,
            frequencySpectrum, spectralError, cancel);
        if (!hasFrequencySpectrum &&
            spectralError.code == "cancelled") {
            setError(error, spectralError.code.c_str(), spectralError.message);
            return false;
        }

        SpectralProfile leftSpectrum;
        SpectralProfile rightSpectrum;
        bool hasLeftRight = false;
        if (hasStereo) {
            const bool leftOk = computeSpectrum(
                reader, AnalysisChannel::Left,
                result.onsetSeconds + partialCentre,
                result.partialWindowSeconds,
                leftSpectrum, spectralError, cancel);
            if (!leftOk && spectralError.code == "cancelled") {
                setError(error, spectralError.code.c_str(), spectralError.message);
                return false;
            }
            const bool rightOk = computeSpectrum(
                reader, AnalysisChannel::Right,
                result.onsetSeconds + partialCentre,
                result.partialWindowSeconds,
                rightSpectrum, spectralError, cancel);
            if (!rightOk && spectralError.code == "cancelled") {
                setError(error, spectralError.code.c_str(), spectralError.message);
                return false;
            }
            hasLeftRight = leftOk && rightOk;
        }

        std::vector<double> residual = partialSpectrum.amplitude;
        std::vector<double> residualLeft;
        std::vector<double> residualRight;
        if (hasLeftRight) {
            residualLeft = leftSpectrum.amplitude;
            residualRight = rightSpectrum.amplitude;
        }
        const double envelopeAtTime = interpolateEnvelope(envelope, relativeTime);
        for (std::size_t h = 0; h < kNativePartialCount; ++h) {
            const StablePartial& stable = result.partials[h];
            if (!stable.detected) {
                amplitudes[h][timeIndex] = 0.0;
                ratios[h][timeIndex] = 1.0;
                stereo[h][timeIndex] = 0.0;
                continue;
            }

            const int harmonic = static_cast<int>(h + 1);
            const double expectedHz = harmonic * fundamentalHz *
                stable.stableRatio;
            SpectralPeak picked;
            if (!peakInBand(partialSpectrum, expectedHz,
                            std::max(4.0, expectedHz * 0.025), picked) ||
                picked.amplitude < result.sampleRms * 0.00004) {
                amplitudes[h][timeIndex] = 0.0;
                ratios[h][timeIndex] = stable.stableRatio;
                stereo[h][timeIndex] = stable.stereo;
                continue;
            }

            amplitudes[h][timeIndex] = picked.amplitude /
                std::max(result.sampleRms * envelopeAtTime, 1e-12);

            double measuredFrequency = picked.frequencyHz;
            if (hasFrequencySpectrum) {
                SpectralPeak highResolutionPeak;
                if (peakInBand(frequencySpectrum, expectedHz,
                               std::max(4.0, expectedHz * 0.025),
                               highResolutionPeak))
                    measuredFrequency = highResolutionPeak.frequencyHz;
            }
            ratios[h][timeIndex] = measuredFrequency /
                (static_cast<double>(harmonic) * fundamentalHz) *
                stable.frequencyCorrection;

            if (hasLeftRight) {
                analyzeStereoBalance(leftSpectrum, rightSpectrum,
                                     picked.frequencyHz, stereo[h][timeIndex]);
                SpectralPeak leftPeak;
                SpectralPeak rightPeak;
                const double tolerance = std::max(4.0, picked.frequencyHz * 0.025);
                if (peakInBand(leftSpectrum, picked.frequencyHz,
                               tolerance, leftPeak)) {
                    const double radius = std::max(5.0, leftPeak.frequencyHz * 0.007);
                    for (std::size_t bin = 0; bin < residualLeft.size(); ++bin) {
                        const double frequency =
                            static_cast<double>(bin) *
                            leftSpectrum.frequencyResolution;
                        if (std::abs(frequency - leftPeak.frequencyHz) <= radius)
                            residualLeft[bin] = 0.0;
                    }
                }
                if (peakInBand(rightSpectrum, picked.frequencyHz,
                               tolerance, rightPeak)) {
                    const double radius = std::max(5.0, rightPeak.frequencyHz * 0.007);
                    for (std::size_t bin = 0; bin < residualRight.size(); ++bin) {
                        const double frequency =
                            static_cast<double>(bin) *
                            rightSpectrum.frequencyResolution;
                        if (std::abs(frequency - rightPeak.frequencyHz) <= radius)
                            residualRight[bin] = 0.0;
                    }
                }
            } else {
                stereo[h][timeIndex] = stable.stereo;
            }

            const double radius = std::max(5.0, picked.frequencyHz * 0.007);
            for (std::size_t bin = 0; bin < residual.size(); ++bin) {
                const double frequency = static_cast<double>(bin) *
                    partialSpectrum.frequencyResolution;
                if (std::abs(frequency - picked.frequencyHz) <= radius)
                    residual[bin] = 0.0;
            }

            if (timeIndex == 0) {
                // Match the reference analyzer: refine the first-trajectory
                // peak against this exact time window before estimating its
                // onset-referenced phase. Using the raw FFT-bin frequency here
                // accumulates phase error proportional to the window offset,
                // most noticeably on upper partials in long bass windows.
                double phaseFrequency = picked.frequencyHz;
                SignalAnalysisError phaseError;
                const double phaseWindowSeconds =
                    partialSpectrum.stopSeconds - partialSpectrum.startSeconds;
                if (!refineFrequencyPeak(
                        reader, result.analysisChannel, partialSpectrum,
                        picked.frequencyHz, phaseFrequency,
                        std::max(2.0 / std::max(phaseWindowSeconds, 0.03), 0.5),
                        5, &phaseError, cancel) &&
                    phaseError.code == "cancelled") {
                    setError(error, phaseError.code.c_str(), phaseError.message);
                    return false;
                }

                double measuredPhase = 0.0;
                if (phaseAtFrequency(
                        reader, result.analysisChannel,
                        partialSpectrum.startSeconds,
                        partialSpectrum.stopSeconds,
                        phaseFrequency, result.onsetSeconds,
                        measuredPhase, phaseError, cancel)) {
                    result.partials[h].phaseRadians = measuredPhase;
                } else if (phaseError.code == "cancelled") {
                    setError(error, phaseError.code.c_str(), phaseError.message);
                    return false;
                }
            }
        }

        const double nyquist = static_cast<double>(result.sampleRate) * 0.5;
        for (std::size_t band = 0; band < kNativeNoiseBandCount; ++band) {
            const double low = kNoiseEdges[band];
            const double high = std::min(kNoiseEdges[band + 1], nyquist);
            if (high <= low)
                continue;
            double residualPower = 0.0;
            std::size_t bins = 0;
            double leftPower = 0.0;
            double rightPower = 0.0;
            std::size_t leftBins = 0;
            std::size_t rightBins = 0;
            for (std::size_t bin = 0; bin < residual.size(); ++bin) {
                const double frequency = static_cast<double>(bin) *
                    partialSpectrum.frequencyResolution;
                if (frequency >= low && frequency < high) {
                    residualPower += residual[bin] * residual[bin];
                    ++bins;
                }
            }
            const double bandRms = bins
                ? std::sqrt(residualPower * 2.0 / static_cast<double>(bins))
                : 0.0;
            result.noise[band][timeIndex] = clamp(
                bandRms / std::max(
                    result.sampleRms * envelopeAtTime, 1e-12),
                0.0, 8.0);

            if (hasLeftRight) {
                for (std::size_t bin = 0; bin < residualLeft.size(); ++bin) {
                    const double frequency = static_cast<double>(bin) *
                        leftSpectrum.frequencyResolution;
                    if (frequency >= low && frequency < high) {
                        leftPower += residualLeft[bin] * residualLeft[bin];
                        ++leftBins;
                        rightPower += residualRight[bin] * residualRight[bin];
                        ++rightBins;
                    }
                }
                const double leftRms = leftBins
                    ? std::sqrt(leftPower * 2.0 / static_cast<double>(leftBins))
                    : 0.0;
                const double rightRms = rightBins
                    ? std::sqrt(rightPower * 2.0 / static_cast<double>(rightBins))
                    : 0.0;
                result.noiseStereo[band][timeIndex] = clamp(
                    (rightRms - leftRms) /
                    std::max(rightRms + leftRms, 1e-15), -0.85, 0.85);
            }
        }

        if (timeIndex == 10) {
            result.bodyFrequenciesHz.resize(residual.size());
            result.bodyResidual.resize(residual.size());
            result.bodyResidualLeft.resize(residual.size());
            result.bodyResidualRight.resize(residual.size());
            for (std::size_t bin = 0; bin < residual.size(); ++bin) {
                result.bodyFrequenciesHz[bin] = static_cast<float>(
                    static_cast<double>(bin) * partialSpectrum.frequencyResolution);
                result.bodyResidual[bin] = static_cast<float>(residual[bin]);
                result.bodyResidualLeft[bin] = static_cast<float>(
                    hasLeftRight ? residualLeft[bin] : residual[bin]);
                result.bodyResidualRight[bin] = static_cast<float>(
                    hasLeftRight ? residualRight[bin] : residual[bin]);
            }
            result.bodySpectrumComplete = true;
        }

        relayProgress(progress, "Tracking partial time trajectories",
                      result.midi, result.velocity,
                      timeIndex + 1, kNativePartialTrackPointCount);
    }

    for (std::size_t h = 0; h < kNativePartialCount; ++h) {
        StablePartial& partial = result.partials[h];
        if (!partial.detected)
            continue;
        auto& trajectory = partial.trajectory;
        trajectory.amplitude = amplitudes[h];
        trajectory.frequencyRatio = ratios[h];
        trajectory.stereo = stereo[h];

        std::vector<std::size_t> valid;
        valid.reserve(kNativePartialTrackPointCount);
        for (std::size_t i = 0; i < kNativePartialTrackPointCount; ++i) {
            if (amplitudes[h][i] > 1e-6)
                valid.push_back(i);
        }
        if (!valid.empty()) {
            for (std::size_t i = 0; i < kNativePartialTrackPointCount; ++i) {
                if (amplitudes[h][i] > 1e-6)
                    continue;
                const auto upper = std::lower_bound(valid.begin(), valid.end(), i);
                if (upper == valid.begin()) {
                    trajectory.frequencyRatio[i] = ratios[h][*upper];
                } else if (upper == valid.end()) {
                    trajectory.frequencyRatio[i] = ratios[h][valid.back()];
                } else {
                    const std::size_t right = *upper;
                    const std::size_t left = *(upper - 1);
                    const double fraction = static_cast<double>(i - left) /
                        static_cast<double>(right - left);
                    trajectory.frequencyRatio[i] =
                        ratios[h][left] * (1.0 - fraction) +
                        ratios[h][right] * fraction;
                }
            }
        }
        const double low = partial.stableRatio * 0.985;
        const double high = partial.stableRatio * 1.015;
        for (std::size_t i = 0; i < kNativePartialTrackPointCount; ++i) {
            trajectory.amplitude[i] = clamp(trajectory.amplitude[i], 0.0, 8.0);
            trajectory.frequencyRatio[i] = clamp(
                trajectory.frequencyRatio[i], low, high);
            trajectory.stereo[i] = clamp(trajectory.stereo[i], -0.85, 0.85);
        }

        double peakAbsolute = 0.0;
        std::array<double, kNativePartialTrackPointCount> absolute {};
        for (std::size_t i = 0; i < kNativePartialTrackPointCount; ++i) {
            absolute[i] = trajectory.amplitude[i] *
                interpolateEnvelope(envelope, kPartialTimes[i]);
            peakAbsolute = std::max(peakAbsolute, absolute[i]);
        }
        double sumX = 0.0;
        double sumY = 0.0;
        double sumXX = 0.0;
        double sumXY = 0.0;
        std::size_t fitPoints = 0;
        const double floor = std::max(peakAbsolute * 0.015, 1e-7);
        for (std::size_t i = 0; i < kNativePartialTrackPointCount; ++i) {
            if (kPartialTimes[i] < 0.20 || kPartialTimes[i] > 10.5 ||
                absolute[i] < floor)
                continue;
            const double level = 20.0 * std::log10(
                std::max(absolute[i], 1e-12));
            const double time = kPartialTimes[i];
            sumX += time;
            sumY += level;
            sumXX += time * time;
            sumXY += time * level;
            ++fitPoints;
        }
        trajectory.decayFitPoints = fitPoints;
        trajectory.decayT20Seconds = result.decayT20Seconds;
        trajectory.decayT20Fitted = false;
        if (fitPoints >= 4) {
            const double n = static_cast<double>(fitPoints);
            const double denominator = n * sumXX - sumX * sumX;
            if (std::abs(denominator) > 1e-18) {
                const double slope = (n * sumXY - sumX * sumY) / denominator;
                if (std::isfinite(slope) && slope < -0.05) {
                    trajectory.decayT20Seconds = clamp(
                        -20.0 / slope, 0.15, 18.0);
                    trajectory.decayT20Fitted = true;
                }
            }
        }
    }

    result.timeTrajectoryComplete = true;
    result.noiseAnalysisComplete = true;
    result.bodyAnalysisComplete = false;

    // Match the reference generator's additive partial-bank calibration at
    // 330 ms after note onset. The factor of 0.5 is the power-to-RMS convention
    // used by the synthesis engine when summing real sinusoidal partials.
    double partialPower = 0.0;
    for (const auto& partial : result.partials) {
        if (!partial.detected)
            continue;
        const double amplitude = interpolatePartialAmplitude(
            partial.trajectory.amplitude, 0.33);
        partialPower += amplitude * amplitude;
    }
    const double partialRmsFraction =
        std::sqrt(std::max(0.5 * partialPower, 1e-12));
    result.sustainGain = clamp(1.0 / partialRmsFraction, 0.5, 2.0);

    relayProgress(progress, "Partial and noise trajectories complete",
                  result.midi, result.velocity,
                  kNativePartialTrackPointCount,
                  kNativePartialTrackPointCount);
    return true;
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
    result.container = info.container;
    result.encoding = info.encoding;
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
    result.dcOffset = selectedChannelMean(summary, summary.analysisChannel);
    result.dcOffsetToRms = std::abs(result.dcOffset) /
        std::max(result.sampleRms, 1e-15);
    result.midSideCancellationDb = info.channels == 2
        ? db(summary.midRms / std::max(summary.sideRms, 1e-15))
        : 0.0;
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
    // Keep the requested pitch-dependent window for stereo balance too.
    // result.stableWindowSeconds is replaced below with the actual mono
    // spectrum duration, which may be shorter at the end of a recording.
    const double stableStereoWindow = result.stableWindowSeconds;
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
    result.stableWindowSeconds =
        stableSpectrum.stopSeconds - stableSpectrum.startSeconds;
    result.frequencyBinSpacingHz = stableSpectrum.frequencyResolution;

    double magnitudeSum = 0.0;
    double weightedFrequency = 0.0;
    double logMagnitudeSum = 0.0;
    std::size_t spectralBinCount = 0;
    for (std::size_t bin = 1; bin < stableSpectrum.amplitude.size(); ++bin) {
        const double magnitude = std::max(stableSpectrum.amplitude[bin], 1e-30);
        const double frequency =
            static_cast<double>(bin) * stableSpectrum.frequencyResolution;
        magnitudeSum += magnitude;
        weightedFrequency += frequency * magnitude;
        logMagnitudeSum += std::log(magnitude);
        ++spectralBinCount;
    }
    if (magnitudeSum > 0.0 && spectralBinCount != 0) {
        result.spectralCentroidHz = weightedFrequency / magnitudeSum;
        const double arithmeticMean =
            magnitudeSum / static_cast<double>(spectralBinCount);
        const double geometricMean = std::exp(
            logMagnitudeSum / static_cast<double>(spectralBinCount));
        result.spectralFlatness = clamp(
            geometricMean / std::max(arithmeticMean, 1e-30), 0.0, 1.0);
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
        computeSpectrum(reader, AnalysisChannel::Left, stableCentre,
                        stableStereoWindow, stableLeft, spectralError, cancel) &&
        computeSpectrum(reader, AnalysisChannel::Right, stableCentre,
                        stableStereoWindow, stableRight, spectralError, cancel);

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
    relayProgress(progress, "Stable spectral analysis complete",
                  midi, velocity, result.detectedPartialCount,
                  result.searchablePartialCount);

    if (!analyzePartialTrajectories(
            reader, result, fundamentalHz, cancel, progress, error))
        return false;
    if (info.container == AudioContainer::Flac) {
        relayProgress(progress, "Verifying FLAC checksum",
                      midi, velocity, 0, info.frames);
        AudioFileError integrityError;
        if (!reader.verifyIntegrity(
                integrityError, cancel,
                [&progress, midi, velocity](std::uint64_t processed,
                                             std::uint64_t total) {
                    relayProgress(progress, "Verifying FLAC checksum",
                        midi, velocity, processed, total);
                })) {
            setError(error, integrityError.code.c_str(),
                "FLAC whole-stream integrity validation failed: " +
                    integrityError.message);
            return false;
        }
    }
    return true;
}

bool aggregateNoteTakes(
    const std::vector<StableNoteAnalysis>& takes,
    StableNoteAnalysis& result,
    NoteAnalysisError& error) {
    error = {};
    if (takes.empty()) {
        setError(error, "no-note-takes",
            "Cannot aggregate an empty set of note recordings.");
        return false;
    }
    const auto& first = takes.front();
    for (const auto& take : takes) {
        if (take.midi != first.midi || take.velocity != first.velocity) {
            setError(error, "note-take-identity-mismatch",
                "All note takes in an aggregation group must use the same MIDI key and velocity.");
            return false;
        }
        if (!take.stableAnalysisComplete ||
            !take.timeTrajectoryComplete ||
            !take.noiseAnalysisComplete) {
            setError(error, "note-take-analysis-incomplete",
                "Every note take must complete stable, trajectory, and noise analysis before aggregation.");
            return false;
        }
    }

    try {
        result = first;
    } catch (...) {
        setError(error, "note-take-allocation-failed",
            "Not enough memory to create an aggregated note profile.");
        return false;
    }
    // Most libraries have one take per MIDI/velocity. Avoid allocating and
    // sorting many small temporary median vectors for unchanged profiles.
    if (takes.size() == 1)
        return true;

    const auto median = [](std::vector<double>& values) {
        values.erase(std::remove_if(values.begin(), values.end(),
            [](double value) { return !std::isfinite(value); }), values.end());
        if (values.empty())
            return 0.0;
        std::sort(values.begin(), values.end());
        const std::size_t middle = values.size() / 2;
        return (values.size() & 1u)
            ? values[middle]
            : 0.5 * (values[middle - 1] + values[middle]);
    };
    const auto medianField = [&takes, &median](double StableNoteAnalysis::*field) {
        std::vector<double> values;
        values.reserve(takes.size());
        for (const auto& take : takes) {
            const double value = take.*field;
            if (std::isfinite(value))
                values.push_back(value);
        }
        return median(values);
    };
    const auto medianCount = [&takes, &median](std::size_t StableNoteAnalysis::*field) {
        std::vector<double> values;
        values.reserve(takes.size());
        for (const auto& take : takes)
            values.push_back(static_cast<double>(take.*field));
        return static_cast<std::size_t>(std::max(0.0, std::floor(median(values) + 0.5)));
    };
    const auto circularMean = [&takes](double StablePartial::*field,
                                        std::size_t partialIndex) {
        double sine = 0.0, cosine = 0.0;
        std::size_t count = 0;
        for (const auto& take : takes) {
            const auto& partial = take.partials[partialIndex];
            const double value = partial.*field;
            if (!partial.detected || !std::isfinite(value))
                continue;
            sine += std::sin(value);
            cosine += std::cos(value);
            ++count;
        }
        if (count == 0 || std::hypot(sine, cosine) < 1e-12)
            return 0.0;
        return std::atan2(sine, cosine);
    };
    const auto medianPartialField = [&takes, &median](
        std::size_t partialIndex, double StablePartial::*field) {
        std::vector<double> values;
        values.reserve(takes.size());
        for (const auto& take : takes) {
            const auto& partial = take.partials[partialIndex];
            const double value = partial.*field;
            if (partial.detected && std::isfinite(value))
                values.push_back(value);
        }
        return median(values);
    };
    const auto medianTrajectoryField = [&takes, &median](
        std::size_t partialIndex, double PartialTrajectory::*field) {
        std::vector<double> values;
        values.reserve(takes.size());
        for (const auto& take : takes) {
            const auto& partial = take.partials[partialIndex];
            const double value = partial.trajectory.*field;
            if (partial.detected && std::isfinite(value))
                values.push_back(value);
        }
        return median(values);
    };

    result.durationSeconds = medianField(&StableNoteAnalysis::durationSeconds);
    result.sampleRms = medianField(&StableNoteAnalysis::sampleRms);
    result.sustainGain = medianField(&StableNoteAnalysis::sustainGain);
    result.signalPeak = medianField(&StableNoteAnalysis::signalPeak);
    result.audioPeak = medianField(&StableNoteAnalysis::audioPeak);
    result.clippingFraction = medianField(&StableNoteAnalysis::clippingFraction);
    result.stereoCorrelation = medianField(&StableNoteAnalysis::stereoCorrelation);
    result.stereoWidthDb = medianField(&StableNoteAnalysis::stereoWidthDb);
    result.frequencyBinSpacingHz = medianField(&StableNoteAnalysis::frequencyBinSpacingHz);
    result.dcOffset = medianField(&StableNoteAnalysis::dcOffset);
    result.dcOffsetToRms = medianField(&StableNoteAnalysis::dcOffsetToRms);
    result.midSideCancellationDb = medianField(&StableNoteAnalysis::midSideCancellationDb);
    result.spectralCentroidHz = medianField(&StableNoteAnalysis::spectralCentroidHz);
    result.spectralFlatness = medianField(&StableNoteAnalysis::spectralFlatness);
    result.onsetSeconds = medianField(&StableNoteAnalysis::onsetSeconds);
    result.attackSeconds = medianField(&StableNoteAnalysis::attackSeconds);
    result.decayT20Seconds = medianField(&StableNoteAnalysis::decayT20Seconds);
    result.pitchCents = medianField(&StableNoteAnalysis::pitchCents);
    result.inharmonicity = medianField(&StableNoteAnalysis::inharmonicity);
    result.stableWindowSeconds = medianField(&StableNoteAnalysis::stableWindowSeconds);
    result.partialWindowSeconds = medianField(&StableNoteAnalysis::partialWindowSeconds);
    result.frequencyWindowSeconds = medianField(&StableNoteAnalysis::frequencyWindowSeconds);
    result.searchablePartialCount = medianCount(&StableNoteAnalysis::searchablePartialCount);

    for (std::size_t point = 0; point < kNativeEnvelopePointCount; ++point) {
        std::vector<double> values;
        values.reserve(takes.size());
        for (const auto& take : takes)
            values.push_back(take.envelope[point]);
        result.envelope[point] = median(values);
    }
    for (std::size_t band = 0; band < kNativeNoiseBandCount; ++band) {
        for (std::size_t point = 0; point < kNativePartialTrackPointCount; ++point) {
            std::vector<double> noiseValues, stereoValues;
            noiseValues.reserve(takes.size());
            stereoValues.reserve(takes.size());
            for (const auto& take : takes) {
                noiseValues.push_back(take.noise[band][point]);
                stereoValues.push_back(take.noiseStereo[band][point]);
            }
            result.noise[band][point] = median(noiseValues);
            result.noiseStereo[band][point] = median(stereoValues);
        }
    }

    for (std::size_t index = 0; index < kNativePartialCount; ++index) {
        std::size_t detectedTakes = 0;
        for (const auto& take : takes)
            detectedTakes += take.partials[index].detected ? 1u : 0u;
        if (detectedTakes == 0) {
            result.partials[index] = StablePartial{};
            continue;
        }
        auto& output = result.partials[index];
        output.detected = true;
        output.stableRatio = medianPartialField(
            index, &StablePartial::stableRatio);
        output.frequencyCorrection = medianPartialField(
            index, &StablePartial::frequencyCorrection);
        output.amplitude = medianPartialField(
            index, &StablePartial::amplitude);
        output.stereo = medianPartialField(
            index, &StablePartial::stereo);
        output.beatCents = medianPartialField(
            index, &StablePartial::beatCents);
        output.unisonLevel = medianPartialField(
            index, &StablePartial::unisonLevel);
        output.phaseRadians = circularMean(
            &StablePartial::phaseRadians, index);
        output.secondaryPhaseRadians = circularMean(
            &StablePartial::secondaryPhaseRadians, index);
        output.refinedFrequencyHz = medianPartialField(
            index, &StablePartial::refinedFrequencyHz);
        output.trajectory.decayT20Seconds = medianTrajectoryField(
            index, &PartialTrajectory::decayT20Seconds);

        std::vector<double> fitPoints;
        std::size_t fittedTakes = 0;
        for (const auto& take : takes) {
            const auto& partial = take.partials[index];
            if (!partial.detected)
                continue;
            fitPoints.push_back(static_cast<double>(
                partial.trajectory.decayFitPoints));
            fittedTakes += partial.trajectory.decayT20Fitted ? 1u : 0u;
        }
        output.trajectory.decayFitPoints = static_cast<std::size_t>(
            std::max(0.0, std::floor(median(fitPoints) + 0.5)));
        output.trajectory.decayT20Fitted =
            fittedTakes * 2 >= detectedTakes;

        for (std::size_t point = 0; point < kNativePartialTrackPointCount; ++point) {
            std::vector<double> amplitudes, ratios, stereo;
            amplitudes.reserve(detectedTakes);
            ratios.reserve(detectedTakes);
            stereo.reserve(detectedTakes);
            for (const auto& take : takes) {
                const auto& partial = take.partials[index];
                if (!partial.detected)
                    continue;
                amplitudes.push_back(partial.trajectory.amplitude[point]);
                ratios.push_back(partial.trajectory.frequencyRatio[point]);
                stereo.push_back(partial.trajectory.stereo[point]);
            }
            output.trajectory.amplitude[point] = median(amplitudes);
            output.trajectory.frequencyRatio[point] = median(ratios);
            output.trajectory.stereo[point] = median(stereo);
        }
    }

    // Residual spectra are only sample-wise comparable when every take has
    // the same bin layout and frequency axis. Otherwise preserve the first
    // take as a valid fallback rather than averaging energy from unlike bins.
    const std::size_t bodyBins = first.bodyFrequenciesHz.size();
    const bool bodyDimensionsMatch = bodyBins != 0 &&
        std::all_of(takes.begin(), takes.end(), [bodyBins](const auto& take) {
            return take.bodyFrequenciesHz.size() == bodyBins &&
                take.bodyResidual.size() == bodyBins &&
                take.bodyResidualLeft.size() == bodyBins &&
                take.bodyResidualRight.size() == bodyBins;
        });
    const bool bodyFrequencyAxesMatch = bodyDimensionsMatch &&
        std::all_of(takes.begin(), takes.end(), [&first, bodyBins](const auto& take) {
            for (std::size_t bin = 0; bin < bodyBins; ++bin) {
                const double referenceHz = first.bodyFrequenciesHz[bin];
                const double takeHz = take.bodyFrequenciesHz[bin];
                if (!std::isfinite(referenceHz) || !std::isfinite(takeHz) ||
                    std::abs(referenceHz - takeHz) > 1e-3)
                    return false;
            }
            return true;
        });
    if (bodyFrequencyAxesMatch) {
        for (std::size_t bin = 0; bin < bodyBins; ++bin) {
            std::vector<double> residual, left, right;
            residual.reserve(takes.size());
            left.reserve(takes.size());
            right.reserve(takes.size());
            for (const auto& take : takes) {
                residual.push_back(take.bodyResidual[bin]);
                left.push_back(take.bodyResidualLeft[bin]);
                right.push_back(take.bodyResidualRight[bin]);
            }
            result.bodyResidual[bin] = static_cast<float>(median(residual));
            result.bodyResidualLeft[bin] = static_cast<float>(median(left));
            result.bodyResidualRight[bin] = static_cast<float>(median(right));
        }
    }

    result.detectedPartialCount = static_cast<std::size_t>(std::count_if(
        result.partials.begin(), result.partials.end(),
        [](const StablePartial& partial) { return partial.detected; }));
    result.searchablePartialCount = std::max(
        result.searchablePartialCount, result.detectedPartialCount);
    result.partialDetectionRatio =
        static_cast<double>(result.detectedPartialCount) /
        static_cast<double>(std::max<std::size_t>(
            result.searchablePartialCount, 1));

    result.bodyModeAmplitude.fill(0.0);
    result.bodyModePan.fill(0.0);
    result.bodyAnalysisComplete = false;
    result.stableAnalysisComplete = true;
    result.timeTrajectoryComplete = true;
    result.noiseAnalysisComplete = true;
    return true;
}

BodyModeBank selectBodyModes(
    const std::vector<StableNoteAnalysis>& measurements) {
    constexpr std::array<double, kNativeBodyModeCount> fallback {{
        45.0, 138.6956522, 232.3913043, 326.0869565, 419.7826087,
        513.4782609, 607.1739130, 700.8695652, 794.5652174,
        888.2608696, 981.9565217, 1075.652174, 1169.347826,
        1263.043478, 1356.739130, 1450.434783, 1544.130435,
        1637.826087, 1731.521739, 1825.217391, 1918.913043,
        2012.608696, 2106.304348, 2200.0
    }};
    BodyModeBank bank;
    bank.frequenciesHz = fallback;

    // The fallback path is also used for notes without residual-body spectra.
    // Initialize valid decay constants before any early return so the writer
    // never serializes zero-length mode decays into an FMVSTP3 preset.
    constexpr double fallbackOverallDecay = 3.0;
    for (std::size_t i = 0; i < kNativeBodyModeCount; ++i) {
        bank.decaySeconds[i] = clamp(
            fallbackOverallDecay * (0.16 - 0.0035 * static_cast<double>(i)),
            0.08, 0.65);
    }

    std::vector<const StableNoteAnalysis*> preferred;
    std::vector<const StableNoteAnalysis*> middleRegister;
    for (const auto& item : measurements) {
        if (!item.bodySpectrumComplete ||
            item.bodyFrequenciesHz.size() < 5 ||
            item.bodyResidual.size() != item.bodyFrequenciesHz.size())
            continue;
        if (item.midi >= 48 && item.midi <= 84) {
            middleRegister.push_back(&item);
            if (item.velocity == 48 || item.velocity == 80 || item.velocity == 112)
                preferred.push_back(&item);
        }
    }
    std::vector<const StableNoteAnalysis*> profiles =
        !preferred.empty() ? preferred : middleRegister;
    if (profiles.empty()) {
        for (const auto& item : measurements) {
            if (item.bodySpectrumComplete &&
                item.bodyFrequenciesHz.size() >= 5 &&
                item.bodyResidual.size() == item.bodyFrequenciesHz.size())
                profiles.push_back(&item);
        }
    }
    if (profiles.empty())
        return bank;

    const auto* reference = profiles.front();
    const std::size_t bins = reference->bodyFrequenciesHz.size();
    std::vector<std::vector<float>> normalizedSpectra;
    normalizedSpectra.reserve(profiles.size());
    for (const auto* item : profiles) {
        if (item->bodyFrequenciesHz.size() != bins ||
            item->bodyResidual.size() != bins)
            continue;
        bool aligned = true;
        for (std::size_t i = 0; i < bins; ++i) {
            if (std::abs(item->bodyFrequenciesHz[i] -
                         reference->bodyFrequenciesHz[i]) > 1e-3f) {
                aligned = false;
                break;
            }
        }
        if (!aligned)
            continue;
        const float maximum = *std::max_element(
            item->bodyResidual.begin(), item->bodyResidual.end());
        const float divisor = std::max(maximum, 1e-12f);
        std::vector<float> normalized(bins);
        for (std::size_t i = 0; i < bins; ++i)
            normalized[i] = item->bodyResidual[i] / divisor;
        normalizedSpectra.push_back(std::move(normalized));
    }
    if (normalizedSpectra.empty())
        return bank;

    std::vector<double> aggregate(bins, 0.0);
    std::vector<float> column;
    column.reserve(normalizedSpectra.size());
    for (std::size_t bin = 0; bin < bins; ++bin) {
        column.clear();
        for (const auto& spectrum : normalizedSpectra)
            column.push_back(spectrum[bin]);
        const auto middle = column.begin() +
            static_cast<std::ptrdiff_t>(column.size() / 2);
        std::nth_element(column.begin(), middle, column.end());
        double median = *middle;
        if ((column.size() & 1u) == 0u) {
            const auto lower = std::max_element(column.begin(), middle);
            median = 0.5 * (median + *lower);
        }
        aggregate[bin] = median;
    }

    const auto& frequencies = reference->bodyFrequenciesHz;
    std::vector<std::size_t> candidates;
    for (std::size_t i = 2; i + 1 < bins; ++i) {
        if (frequencies[i] < 45.0f || frequencies[i] >= 2200.0f)
            continue;
        if (aggregate[i] >= aggregate[i - 1] &&
            aggregate[i] > aggregate[i + 1])
            candidates.push_back(i);
    }
    std::sort(candidates.begin(), candidates.end(),
        [&aggregate](std::size_t left, std::size_t right) {
            return aggregate[left] > aggregate[right];
        });

    std::vector<double> selected;
    selected.reserve(kNativeBodyModeCount);
    for (const std::size_t index : candidates) {
        const double frequency = frequencies[index];
        const bool separated = std::all_of(
            selected.begin(), selected.end(),
            [frequency](double old) {
                return std::abs(frequency - old) >=
                    std::max(22.0, old * 0.035);
            });
        if (separated)
            selected.push_back(frequency);
        if (selected.size() == kNativeBodyModeCount)
            break;
    }
    for (const double frequency : fallback) {
        if (selected.size() == kNativeBodyModeCount)
            break;
        const bool separated = std::all_of(
            selected.begin(), selected.end(),
            [frequency](double old) {
                return std::abs(frequency - old) >= 22.0;
            });
        if (separated)
            selected.push_back(frequency);
    }
    std::sort(selected.begin(), selected.end());
    for (std::size_t i = 0; i < kNativeBodyModeCount; ++i)
        bank.frequenciesHz[i] = selected[i];

    std::vector<double> decays;
    decays.reserve(measurements.size());
    for (const auto& item : measurements) {
        if (std::isfinite(item.decayT20Seconds) &&
            item.decayT20Seconds > 0.0)
            decays.push_back(item.decayT20Seconds);
    }
    double overallDecay = 3.0;
    if (!decays.empty()) {
        std::sort(decays.begin(), decays.end());
        const std::size_t middle = decays.size() / 2;
        overallDecay = (decays.size() & 1u)
            ? decays[middle]
            : 0.5 * (decays[middle - 1] + decays[middle]);
    }
    for (std::size_t i = 0; i < kNativeBodyModeCount; ++i) {
        bank.decaySeconds[i] = clamp(
            overallDecay * (0.16 - 0.0035 * static_cast<double>(i)),
            0.08, 0.65);
    }
    bank.selectedFromMeasurements = !candidates.empty();
    return bank;
}

void applyBodyModes(StableNoteAnalysis& measurement,
                    const BodyModeBank& bank) noexcept {
    measurement.bodyModeAmplitude.fill(0.0);
    measurement.bodyModePan.fill(0.0);
    if (!measurement.bodySpectrumComplete ||
        measurement.bodyFrequenciesHz.empty() ||
        measurement.bodyResidual.size() != measurement.bodyFrequenciesHz.size() ||
        measurement.bodyResidualLeft.size() != measurement.bodyFrequenciesHz.size() ||
        measurement.bodyResidualRight.size() != measurement.bodyFrequenciesHz.size()) {
        measurement.bodyAnalysisComplete = false;
        return;
    }

    const double envelopeAtMeasureTime = interpolateEnvelope(
        measurement.envelope, kPartialTimes[10]);
    const double denominator = std::max(
        measurement.sampleRms * envelopeAtMeasureTime, 1e-12);
    const auto& frequencies = measurement.bodyFrequenciesHz;
    for (std::size_t mode = 0; mode < kNativeBodyModeCount; ++mode) {
        const double centre = bank.frequenciesHz[mode];
        if (!std::isfinite(centre) || centre <= 0.0)
            continue;
        const double radius = std::max(8.0, centre * 0.025);
        double power = 0.0;
        double leftPower = 0.0;
        double rightPower = 0.0;
        std::size_t count = 0;
        for (std::size_t i = 0; i < frequencies.size(); ++i) {
            if (std::abs(static_cast<double>(frequencies[i]) - centre) > radius)
                continue;
            const double mono = measurement.bodyResidual[i];
            power += mono * mono;
            const double left = measurement.bodyResidualLeft[i];
            const double right = measurement.bodyResidualRight[i];
            leftPower += left * left;
            rightPower += right * right;
            ++count;
        }
        if (count == 0)
            continue;
        const double modeRms = std::sqrt(power / static_cast<double>(count));
        const double normalized = modeRms / denominator;
        measurement.bodyModeAmplitude[mode] =
            std::min(0.30, normalized * 0.025);
        const double leftLevel = std::sqrt(
            leftPower / static_cast<double>(count));
        const double rightLevel = std::sqrt(
            rightPower / static_cast<double>(count));
        measurement.bodyModePan[mode] = clamp(
            (rightLevel - leftLevel) /
            std::max(rightLevel + leftLevel, 1e-15),
            -0.85, 0.85);
    }
    measurement.bodyAnalysisComplete = true;
}

} // namespace fmvst::measurement
