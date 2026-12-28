#include "src/measurement/SpectralAnalysis.h"

#include <algorithm>
#include <cmath>
#include <complex>
#include <cstdint>
#include <limits>
#include <numeric>
#include <utility>

namespace fmvst::measurement {
namespace {

constexpr double kPi = 3.1415926535897932384626433832795;
constexpr std::uint64_t kMaximumSpectralFrames = 192000 * 4;

void setError(SignalAnalysisError& error, const char* code,
              std::string message) {
    error.code = code;
    error.message = std::move(message);
}

double selectSample(const double* frame, std::uint32_t channels,
                    AnalysisChannel channel) noexcept {
    if (channels == 1)
        return frame[0];
    const double left = frame[0];
    const double right = frame[1];
    switch (channel) {
    case AnalysisChannel::Left: return left;
    case AnalysisChannel::Right: return right;
    case AnalysisChannel::Side: return 0.5 * (left - right);
    case AnalysisChannel::Mono:
    case AnalysisChannel::Mid:
    default: return 0.5 * (left + right);
    }
}

std::size_t nextPowerOfTwo(std::size_t value) {
    if (value <= 1)
        return 1;
    std::size_t result = 1;
    while (result < value) {
        if (result > std::numeric_limits<std::size_t>::max() / 2)
            return 0;
        result <<= 1;
    }
    return result;
}

void fft(std::vector<std::complex<double>>& values) {
    const std::size_t count = values.size();
    for (std::size_t i = 1, j = 0; i < count; ++i) {
        std::size_t bit = count >> 1;
        for (; (j & bit) != 0; bit >>= 1)
            j ^= bit;
        j ^= bit;
        if (i < j)
            std::swap(values[i], values[j]);
    }

    for (std::size_t length = 2; length <= count; length <<= 1) {
        const double angle = -2.0 * kPi / static_cast<double>(length);
        const std::complex<double> step(std::cos(angle), std::sin(angle));
        for (std::size_t start = 0; start < count; start += length) {
            std::complex<double> phase(1.0, 0.0);
            const std::size_t half = length >> 1;
            for (std::size_t offset = 0; offset < half; ++offset) {
                const auto even = values[start + offset];
                const auto odd = values[start + offset + half] * phase;
                values[start + offset] = even + odd;
                values[start + offset + half] = even - odd;
                phase *= step;
            }
        }
        if (length > count / 2)
            break;
    }
}

bool readSignalWindow(AudioFileReader& reader, AnalysisChannel channel,
                      std::uint64_t startFrame, std::uint64_t stopFrame,
                      std::vector<double>& signal, SignalAnalysisError& error,
                      const std::atomic<bool>* cancel,
                      const SignalAnalysisProgressCallback& progress,
                      const char* stage) {
    const auto& info = reader.info();
    if (info.channels != 1 && info.channels != 2) {
        setError(error, "unsupported-channel-layout",
            "Spectral analysis currently accepts mono or stereo recordings only.");
        return false;
    }
    if (startFrame >= stopFrame || stopFrame > info.frames) {
        setError(error, "invalid-spectral-window",
            "The requested spectral analysis window is outside the audio file.");
        return false;
    }
    const std::uint64_t frameCount = stopFrame - startFrame;
    if (frameCount > kMaximumSpectralFrames ||
        frameCount > std::numeric_limits<std::size_t>::max() / info.channels) {
        setError(error, "spectral-window-too-large",
            "The requested spectral analysis window exceeds the four-second safety limit.");
        return false;
    }
    if (frameCount < static_cast<std::uint64_t>(
            std::max<std::uint32_t>(32, info.sampleRate * 30 / 1000))) {
        setError(error, "spectral-window-too-short",
            "At least 30 ms of audio is required for spectral analysis.");
        return false;
    }

    AudioFileError audioError;
    if (!reader.seekFrame(startFrame, audioError)) {
        setError(error, audioError.code.c_str(), audioError.message);
        return false;
    }
    std::vector<double> interleaved(
        static_cast<std::size_t>(frameCount) * info.channels);
    signal.clear();
    signal.reserve(static_cast<std::size_t>(frameCount));
    std::uint64_t processed = 0;
    while (processed < frameCount) {
        if (cancel != nullptr && cancel->load(std::memory_order_relaxed)) {
            reader.seekFrame(0, audioError);
            setError(error, "cancelled", "Spectral analysis was cancelled.");
            return false;
        }
        const std::uint64_t request = std::min<std::uint64_t>(
            65536, frameCount - processed);
        std::uint64_t received = 0;
        double* destination = interleaved.data() +
            static_cast<std::size_t>(processed) * info.channels;
        if (!reader.readFrames(destination, request, received, audioError)) {
            reader.seekFrame(0, audioError);
            setError(error, audioError.code.c_str(), audioError.message);
            return false;
        }
        if (received == 0) {
            reader.seekFrame(0, audioError);
            setError(error, "unexpected-audio-eof",
                "The audio file ended during spectral window decoding.");
            return false;
        }
        for (std::uint64_t i = 0; i < received; ++i) {
            const double* frame = destination +
                static_cast<std::size_t>(i) * info.channels;
            signal.push_back(selectSample(frame, info.channels, channel));
        }
        processed += received;
        if (progress) {
            progress({stage, processed, frameCount});
        }
    }
    if (!reader.seekFrame(0, audioError)) {
        setError(error, audioError.code.c_str(), audioError.message);
        return false;
    }
    return true;
}

void removeMean(std::vector<double>& signal) {
    if (signal.empty())
        return;
    const double mean = std::accumulate(
        signal.begin(), signal.end(), 0.0) /
        static_cast<double>(signal.size());
    for (double& value : signal)
        value -= mean;
}

std::complex<double> directDft(
    const std::vector<double>& weighted,
    const std::vector<double>& centeredTimes,
    double frequencyHz,
    int derivativeOrder) {
    const double omega = 2.0 * kPi * frequencyHz;
    std::complex<double> sum(0.0, 0.0);
    for (std::size_t i = 0; i < weighted.size(); ++i) {
        const double time = centeredTimes[i];
        const double angle = -omega * time;
        const std::complex<double> phase(std::cos(angle), std::sin(angle));
        double factor = 1.0;
        if (derivativeOrder == 1) {
            factor = 0.0;
        } else if (derivativeOrder == 2) {
            factor = -(omega * omega);
        }
        if (derivativeOrder == 1) {
            sum += weighted[i] * phase *
                std::complex<double>(0.0, -2.0 * kPi * time);
        } else if (derivativeOrder == 2) {
            sum += weighted[i] * phase *
                (-(4.0 * kPi * kPi * time * time));
        } else {
            sum += weighted[i] * phase * factor;
        }
    }
    return sum;
}

double phaseWrap(double value) noexcept {
    return std::atan2(std::sin(value), std::cos(value));
}

} // namespace

bool computeSpectrum(AudioFileReader& reader, AnalysisChannel channel,
                     double centreSeconds, double durationSeconds,
                     SpectralProfile& spectrum, SignalAnalysisError& error,
                     const std::atomic<bool>* cancel,
                     const SignalAnalysisProgressCallback& progress) {
    error = {};
    spectrum = {};
    const auto& info = reader.info();
    if (info.sampleRate == 0 || !std::isfinite(centreSeconds) ||
        !std::isfinite(durationSeconds) || durationSeconds <= 0.0) {
        setError(error, "invalid-spectrum-parameters",
            "Spectral analysis requires a valid center time and positive duration.");
        return false;
    }
    const double fileDuration =
        static_cast<double>(info.frames) / info.sampleRate;
    const double half = 0.5 * durationSeconds;
    const double startSeconds = std::max(0.0, centreSeconds - half);
    const double stopSeconds = std::min(fileDuration, centreSeconds + half);
    if (stopSeconds - startSeconds < 0.030) {
        setError(error, "spectral-window-too-short",
            "At least 30 ms of audio is required for spectral analysis.");
        return false;
    }

    const std::uint64_t startFrame = std::min<std::uint64_t>(
        info.frames, static_cast<std::uint64_t>(startSeconds * info.sampleRate));
    const std::uint64_t stopFrame = std::min<std::uint64_t>(
        info.frames, static_cast<std::uint64_t>(stopSeconds * info.sampleRate));
    std::vector<double> signal;
    if (!readSignalWindow(reader, channel, startFrame, stopFrame, signal,
                          error, cancel, progress, "Reading spectral window"))
        return false;
    if (signal.size() < 2)
        return false;

    removeMean(signal);
    const std::size_t fftSize = std::max<std::size_t>(
        16384, nextPowerOfTwo(signal.size()));
    if (fftSize == 0) {
        setError(error, "spectrum-size-overflow",
            "FFT size overflowed the addressable range.");
        return false;
    }
    std::vector<std::complex<double>> work(fftSize);
    double windowSum = 0.0;
    const double denominator = static_cast<double>(signal.size() - 1);
    for (std::size_t i = 0; i < signal.size(); ++i) {
        const double window = 0.5 - 0.5 *
            std::cos(2.0 * kPi * static_cast<double>(i) / denominator);
        windowSum += window;
        work[i] = signal[i] * window;
    }
    fft(work);

    const std::size_t bins = fftSize / 2 + 1;
    spectrum.sampleRate = info.sampleRate;
    spectrum.startFrame = startFrame;
    spectrum.stopFrame = stopFrame;
    spectrum.startSeconds = static_cast<double>(startFrame) / info.sampleRate;
    spectrum.stopSeconds = static_cast<double>(stopFrame) / info.sampleRate;
    spectrum.windowSum = windowSum;
    spectrum.frequencyResolution =
        static_cast<double>(info.sampleRate) / static_cast<double>(fftSize);
    spectrum.amplitude.resize(bins);
    spectrum.rawMagnitude.resize(bins);
    spectrum.phase.resize(bins);
    const double scale = 2.0 / std::max(windowSum, 1e-15);
    for (std::size_t i = 0; i < bins; ++i) {
        const double magnitude = std::abs(work[i]);
        spectrum.rawMagnitude[i] = magnitude;
        spectrum.amplitude[i] = magnitude * scale;
        spectrum.phase[i] = std::arg(work[i]);
    }
    if (progress)
        progress({"Spectrum complete", signal.size(), signal.size()});
    return true;
}

bool peakInBand(const SpectralProfile& spectrum, double centreHz,
                double toleranceHz, SpectralPeak& peak) noexcept {
    peak = {};
    if (spectrum.amplitude.size() < 4 ||
        !std::isfinite(centreHz) || !std::isfinite(toleranceHz) ||
        centreHz < 0.0 || toleranceHz <= 0.0 ||
        !std::isfinite(spectrum.frequencyResolution) ||
        spectrum.frequencyResolution <= 0.0)
        return false;

    const double lowerHz = std::max(0.0, centreHz - toleranceHz);
    const double upperHz = centreHz + toleranceHz;
    const auto lower = static_cast<std::size_t>(std::max(
        1.0, std::ceil(lowerHz / spectrum.frequencyResolution)));
    const auto upper = static_cast<std::size_t>(std::min(
        static_cast<double>(spectrum.amplitude.size() - 1),
        std::floor(upperHz / spectrum.frequencyResolution) + 1.0));
    if (upper <= lower + 1)
        return false;

    std::size_t index = lower;
    for (std::size_t i = lower + 1; i < upper; ++i) {
        if (spectrum.amplitude[i] > spectrum.amplitude[index])
            index = i;
    }
    if (index == 0 || index + 1 >= spectrum.amplitude.size())
        return false;

    const double y0 = std::log(std::max(spectrum.amplitude[index - 1], 1e-30));
    const double y1 = std::log(std::max(spectrum.amplitude[index], 1e-30));
    const double y2 = std::log(std::max(spectrum.amplitude[index + 1], 1e-30));
    const double denominator = y0 - 2.0 * y1 + y2;
    const double offset = std::abs(denominator) < 1e-15
        ? 0.0 : std::clamp(0.5 * (y0 - y2) / denominator, -0.5, 0.5);

    peak.frequencyHz =
        (static_cast<double>(index) + offset) * spectrum.frequencyResolution;
    peak.amplitude = spectrum.amplitude[index];
    peak.bin = index;
    return true;
}

bool refineFrequencyPeak(AudioFileReader& reader, AnalysisChannel channel,
                         const SpectralProfile& spectrum,
                         double initialFrequencyHz, double& refinedFrequencyHz,
                         double searchHz, int iterations,
                         SignalAnalysisError* outputError,
                         const std::atomic<bool>* cancel) {
    SignalAnalysisError localError;
    SignalAnalysisError& error = outputError != nullptr ? *outputError : localError;
    error = {};
    refinedFrequencyHz = initialFrequencyHz;
    if (!std::isfinite(initialFrequencyHz) || initialFrequencyHz <= 0.0 ||
        spectrum.stopFrame <= spectrum.startFrame || spectrum.sampleRate == 0) {
        setError(error, "invalid-frequency-refinement",
            "Frequency refinement requires a valid initial frequency and source window.");
        return false;
    }
    std::vector<double> signal;
    if (!readSignalWindow(reader, channel, spectrum.startFrame,
                          spectrum.stopFrame, signal, error, cancel, {},
                          "Reading frequency-refinement window"))
        return false;
    removeMean(signal);
    const double duration = static_cast<double>(signal.size()) /
        static_cast<double>(spectrum.sampleRate);
    if (duration <= 0.0) {
        setError(error, "invalid-frequency-refinement",
            "Frequency refinement window is empty.");
        return false;
    }
    std::vector<double> weighted(signal.size());
    std::vector<double> centeredTimes(signal.size());
    const double denominator = static_cast<double>(signal.size() - 1);
    for (std::size_t i = 0; i < signal.size(); ++i) {
        const double window = 0.5 - 0.5 *
            std::cos(2.0 * kPi * static_cast<double>(i) / denominator);
        weighted[i] = signal[i] * window;
        centeredTimes[i] = (static_cast<double>(i) -
            0.5 * static_cast<double>(signal.size() - 1)) /
            static_cast<double>(spectrum.sampleRate);
    }

    const double span = std::isfinite(searchHz) && searchHz > 0.0
        ? searchHz : std::max(2.0 / duration, 0.5);
    const double lower = std::max(1e-6, initialFrequencyHz - span);
    const double upper = initialFrequencyHz + span;
    double frequency = std::clamp(initialFrequencyHz, lower, upper);
    const double maximumStep = 0.5 / duration;
    const int count = std::clamp(iterations, 1, 8);

    for (int iteration = 0; iteration < count; ++iteration) {
        if (cancel != nullptr && cancel->load(std::memory_order_relaxed)) {
            setError(error, "cancelled", "Frequency refinement was cancelled.");
            return false;
        }
        const auto value = directDft(weighted, centeredTimes, frequency, 0);
        const auto first = directDft(weighted, centeredTimes, frequency, 1);
        const auto second = directDft(weighted, centeredTimes, frequency, 2);
        const double gradient = 2.0 * std::real(std::conj(value) * first);
        const double curvature = 2.0 * std::real(
            std::conj(value) * second + std::conj(first) * first);
        if (!std::isfinite(gradient) || !std::isfinite(curvature) ||
            curvature >= -1e-24)
            break;

        const double step = std::clamp(
            gradient / curvature, -maximumStep, maximumStep);
        double candidate = std::clamp(frequency - step, lower, upper);
        const double currentPower = std::norm(value);
        bool accepted = false;
        for (int lineSearch = 0; lineSearch < 6; ++lineSearch) {
            const auto phasePower = directDft(
                weighted, centeredTimes, candidate, 0);
            const double candidatePower = std::norm(phasePower);
            const double tolerance = std::max(currentPower * 1e-14, 1e-30);
            if (candidatePower + tolerance >= currentPower) {
                accepted = true;
                break;
            }
            candidate = 0.5 * (candidate + frequency);
        }
        if (!accepted)
            break;
        const double change = std::abs(candidate - frequency);
        frequency = candidate;
        if (change < 1e-10)
            break;
    }

    refinedFrequencyHz = frequency;
    return true;
}

bool phaseAtFrequency(AudioFileReader& reader, AnalysisChannel channel,
                      double startSeconds, double stopSeconds,
                      double frequencyHz, double referenceTimeSeconds,
                      double& phaseRadians, SignalAnalysisError& error,
                      const std::atomic<bool>* cancel) {
    error = {};
    phaseRadians = 0.0;
    if (!std::isfinite(startSeconds) || !std::isfinite(stopSeconds) ||
        stopSeconds <= startSeconds || !std::isfinite(frequencyHz) ||
        frequencyHz <= 0.0 || !std::isfinite(referenceTimeSeconds)) {
        setError(error, "invalid-phase-parameters",
            "Phase estimation requires valid time bounds, frequency and reference time.");
        return false;
    }
    const auto& info = reader.info();
    const std::uint64_t startFrame = std::min<std::uint64_t>(
        info.frames, static_cast<std::uint64_t>(startSeconds * info.sampleRate));
    const std::uint64_t stopFrame = std::min<std::uint64_t>(
        info.frames, static_cast<std::uint64_t>(stopSeconds * info.sampleRate));
    std::vector<double> signal;
    if (!readSignalWindow(reader, channel, startFrame, stopFrame,
                          signal, error, cancel, {}, "Reading phase window"))
        return false;
    removeMean(signal);
    std::complex<double> phasor(0.0, 0.0);
    const double omega = 2.0 * kPi * frequencyHz /
        static_cast<double>(info.sampleRate);
    const double windowDenominator = static_cast<double>(signal.size() - 1);
    for (std::size_t i = 0; i < signal.size(); ++i) {
        if (cancel != nullptr && (i & 4095u) == 0u &&
            cancel->load(std::memory_order_relaxed)) {
            setError(error, "cancelled", "Phase estimation was cancelled.");
            return false;
        }
        const double window = 0.5 - 0.5 *
            std::cos(2.0 * kPi * static_cast<double>(i) / windowDenominator);
        const double angle = -omega * static_cast<double>(i);
        phasor += signal[i] * window *
            std::complex<double>(std::cos(angle), std::sin(angle));
    }
    const double actualStartSeconds =
        static_cast<double>(startFrame) / info.sampleRate;
    const double phase = std::arg(phasor) + 0.5 * kPi -
        2.0 * kPi * frequencyHz *
            (actualStartSeconds - referenceTimeSeconds);
    phaseRadians = phaseWrap(phase);
    return true;
}

UnisonSpread twoPeakSpread(const SpectralProfile& spectrum,
                           double centreHz, double toleranceHz) noexcept {
    UnisonSpread result;
    SpectralPeak mainPeak;
    if (!peakInBand(spectrum, centreHz, toleranceHz, mainPeak))
        return result;

    const auto& amplitude = spectrum.amplitude;
    const std::size_t lower = std::max<std::size_t>(2,
        static_cast<std::size_t>(std::max(
            0.0, std::ceil((centreHz - toleranceHz) /
                            spectrum.frequencyResolution))));
    const std::size_t upper = std::min(
        amplitude.size() > 2 ? amplitude.size() - 2 : 0,
        static_cast<std::size_t>(std::max(
            0.0, std::floor((centreHz + toleranceHz) /
                           spectrum.frequencyResolution) + 1.0)));
    if (upper <= lower)
        return result;

    std::size_t secondary = amplitude.size();
    double secondaryStrength = 0.0;
    for (std::size_t index = lower + 1; index < upper; ++index) {
        if (index + 1 >= amplitude.size() ||
            (index > mainPeak.bin ? index - mainPeak.bin : mainPeak.bin - index) < 2 ||
            amplitude[index] < mainPeak.amplitude * 0.08)
            continue;
        if (amplitude[index] >= amplitude[index - 1] &&
            amplitude[index] > amplitude[index + 1] &&
            amplitude[index] > secondaryStrength) {
            secondary = index;
            secondaryStrength = amplitude[index];
        }
    }
    if (secondary == amplitude.size())
        return result;

    const double ratio = secondaryStrength /
        std::max(mainPeak.amplitude, 1e-15);
    if (ratio < 0.12)
        return result;

    const double secondaryHz =
        static_cast<double>(secondary) * spectrum.frequencyResolution;
    const double cents = 1200.0 * std::log2(
        secondaryHz / std::max(mainPeak.frequencyHz, 1e-6));
    if (!std::isfinite(cents))
        return result;
    result.found = true;
    result.cents = std::clamp(cents, -12.0, 12.0);
    result.secondaryRatio = std::clamp(ratio, 0.0, 0.9);
    result.secondaryBin = secondary;
    return result;
}

} // namespace fmvst::measurement
