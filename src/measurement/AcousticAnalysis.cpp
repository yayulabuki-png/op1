#include "src/measurement/AcousticAnalysis.h"

#include "src/measurement/SignalAnalysis.h"
#include "src/measurement/SpectralAnalysis.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <numeric>
#include <utility>
#include <vector>

namespace fmvst::measurement {
namespace {

constexpr double kPi = 3.1415926535897932384626433832795;
constexpr std::size_t kEventEnvelopeCount = 24;
constexpr std::size_t kEventBandCount = 24;
constexpr std::size_t kEventModeCount = 12;
constexpr double kEventMaximumSeconds = 2.8;
constexpr double kMicrophoneMaximumSeconds = 2.8;
constexpr double kMinimumAnalysisRate = 22050.0;
constexpr double kMaximumAnalysisRate = 192000.0;

constexpr std::array<double, kEventEnvelopeCount> kEventEnvelopeTimes {{
    0.000, 0.001, 0.002, 0.003, 0.005, 0.008, 0.012, 0.018,
    0.025, 0.035, 0.050, 0.070, 0.100, 0.140, 0.200, 0.280,
    0.400, 0.550, 0.750, 1.000, 1.300, 1.700, 2.200, 2.800
}};

void setError(AcousticAnalysisError& error, const char* code,
              std::string message) {
    error.code = code;
    error.message = std::move(message);
}

bool validAudio(const AudioFileReader& reader,
                AcousticAnalysisError& error,
                const char* label) {
    const auto& info = reader.info();
    if (info.channels != 1 && info.channels != 2) {
        setError(error, "unsupported-channel-layout",
            std::string(label) + " must be mono or stereo.");
        return false;
    }
    if (info.frames < 64 || info.sampleRate < kMinimumAnalysisRate ||
        info.sampleRate > kMaximumAnalysisRate ||
        static_cast<double>(info.frames) / info.sampleRate > 300.0) {
        setError(error, "unsupported-audio-dimensions",
            std::string(label) +
            " must be 22.05-192 kHz, shorter than five minutes, and contain at least 64 frames.");
        return false;
    }
    return true;
}

bool readFrames(AudioFileReader& reader, std::uint64_t firstFrame,
                std::uint64_t frameCount, std::vector<double>& interleaved,
                AcousticAnalysisError& error,
                const std::atomic<bool>* cancel,
                const AcousticAnalysisProgressCallback& progress,
                const char* stage) {
    const auto& info = reader.info();
    if (frameCount == 0 || firstFrame > info.frames ||
        frameCount > info.frames - firstFrame ||
        frameCount > std::numeric_limits<std::size_t>::max() / info.channels) {
        setError(error, "invalid-analysis-window",
            "The requested acoustic analysis window is outside the audio file.");
        return false;
    }

    AudioFileError audioError;
    if (!reader.seekFrame(firstFrame, audioError)) {
        setError(error, audioError.code.c_str(), audioError.message);
        return false;
    }
    try {
        interleaved.resize(static_cast<std::size_t>(frameCount) * info.channels);
    } catch (...) {
        reader.seekFrame(0, audioError);
        setError(error, "analysis-memory-limit",
            "Not enough memory for the bounded acoustic analysis window.");
        return false;
    }

    std::uint64_t processed = 0;
    while (processed < frameCount) {
        if (cancel != nullptr && cancel->load(std::memory_order_relaxed)) {
            reader.seekFrame(0, audioError);
            interleaved.clear();
            setError(error, "cancelled", "Acoustic analysis was cancelled.");
            return false;
        }
        const auto request = std::min<std::uint64_t>(
            65536, frameCount - processed);
        std::uint64_t received = 0;
        double* destination = interleaved.data() +
            static_cast<std::size_t>(processed) * info.channels;
        if (!reader.readFrames(destination, request, received, audioError)) {
            reader.seekFrame(0, audioError);
            interleaved.clear();
            setError(error, audioError.code.c_str(), audioError.message);
            return false;
        }
        if (received == 0) {
            reader.seekFrame(0, audioError);
            interleaved.clear();
            setError(error, "unexpected-audio-eof",
                "The source ended before its declared frame count.");
            return false;
        }
        for (std::uint64_t i = 0; i < received * info.channels; ++i) {
            if (!std::isfinite(destination[i])) {
                reader.seekFrame(0, audioError);
                interleaved.clear();
                setError(error, "non-finite-audio",
                    "The source contains NaN or infinity samples.");
                return false;
            }
        }
        processed += received;
        if (progress)
            progress({stage, processed, frameCount});
    }

    if (!reader.seekFrame(0, audioError)) {
        interleaved.clear();
        setError(error, audioError.code.c_str(), audioError.message);
        return false;
    }
    return true;
}

double monoSample(const double* frame, std::uint32_t channels) noexcept {
    return channels == 1 ? frame[0] : 0.5 * (frame[0] + frame[1]);
}

double onsetSeconds(AudioFileReader& reader,
                    std::uint64_t& onsetFrame,
                    FrameEnvelope& envelope,
                    AcousticAnalysisError& error,
                    const std::atomic<bool>* cancel,
                    const AcousticAnalysisProgressCallback& progress) {
    SignalAnalysisError signalError;
    if (!computeFrameRms(reader, AnalysisChannel::Mid, envelope, signalError,
                         2.0, cancel)) {
        setError(error, signalError.code.c_str(), signalError.message);
        return -1.0;
    }
    if (envelope.rms.empty()) {
        setError(error, "event-onset-empty", "The recording has no analyzable RMS frames.");
        return -1.0;
    }
    const double peak = *std::max_element(envelope.rms.begin(), envelope.rms.end());
    if (!std::isfinite(peak) || peak < 1e-7) {
        setError(error, "event-silent", "The acoustic recording is silent or near-silent.");
        return -1.0;
    }

    auto percentile = envelope.rms;
    const std::size_t floorIndex = std::min(
        percentile.size() - 1, percentile.size() / 5);
    std::nth_element(percentile.begin(),
                     percentile.begin() + static_cast<std::ptrdiff_t>(floorIndex),
                     percentile.end());
    const double floor = percentile[floorIndex];
    const double threshold = std::max({floor * 3.5, peak * 0.025, 1e-7});
    const auto candidate = std::find_if(
        envelope.rms.begin(), envelope.rms.end(),
        [threshold](double value) { return value >= threshold; });
    if (candidate == envelope.rms.end()) {
        setError(error, "event-onset-not-found",
            "Could not detect a transient onset in the recording.");
        return -1.0;
    }

    const auto candidateFrame = static_cast<std::uint64_t>(
        candidate - envelope.rms.begin()) * envelope.frameSamples;
    const auto preRoll = static_cast<std::uint64_t>(
        std::llround(reader.info().sampleRate * 0.003));
    onsetFrame = candidateFrame > preRoll ? candidateFrame - preRoll : 0;
    if (progress)
        progress({"Event onset complete", onsetFrame, reader.info().frames});
    return static_cast<double>(onsetFrame) / reader.info().sampleRate;
}

double decayT20(const std::vector<double>& values, double frameSeconds,
                double peak) {
    if (peak <= 1e-12 || values.size() < 5)
        return 0.10;
    std::vector<double> x, y;
    x.reserve(values.size());
    y.reserve(values.size());
    for (std::size_t i = 0; i < values.size(); ++i) {
        const double value = values[i];
        if (value <= peak * 0.1 && value >= peak * 0.001) {
            x.push_back(static_cast<double>(i) * frameSeconds);
            y.push_back(20.0 * std::log10(std::max(value / peak, 1e-12)));
        }
    }
    if (x.size() < 3)
        return std::clamp(values.size() * frameSeconds, 0.015, 3.0);
    const double meanX = std::accumulate(x.begin(), x.end(), 0.0) / x.size();
    const double meanY = std::accumulate(y.begin(), y.end(), 0.0) / y.size();
    double covariance = 0.0, variance = 0.0;
    for (std::size_t i = 0; i < x.size(); ++i) {
        covariance += (x[i] - meanX) * (y[i] - meanY);
        variance += (x[i] - meanX) * (x[i] - meanX);
    }
    if (variance <= 1e-20)
        return 3.0;
    const double slope = covariance / variance;
    return slope < -1e-6
        ? std::clamp(-20.0 / slope, 0.015, 8.0) : 3.0;
}

std::array<double, kEventBandCount + 1> bandEdges(std::uint32_t sampleRate) {
    std::array<double, kEventBandCount + 1> edges {};
    const double lower = 35.0;
    const double upper = std::min(18000.0, sampleRate * 0.44);
    const double ratio = upper / lower;
    for (std::size_t i = 0; i < edges.size(); ++i)
        edges[i] = lower * std::pow(ratio,
            static_cast<double>(i) / kEventBandCount);
    return edges;
}

struct FilterState {
    double x1 = 0.0;
    double x2 = 0.0;
    double y1 = 0.0;
    double y2 = 0.0;
};

struct BandFilter {
    double b0 = 0.0;
    double b2 = 0.0;
    double a1 = 0.0;
    double a2 = 0.0;
    FilterState mid;
    FilterState left;
    FilterState right;
};

double filterSample(double input, FilterState& state,
                    const BandFilter& filter) noexcept {
    const double output = filter.b0 * input + filter.b2 * state.x2
        - filter.a1 * state.y1 - filter.a2 * state.y2;
    state.x2 = state.x1;
    state.x1 = input;
    state.y2 = state.y1;
    state.y1 = output;
    return output;
}

void configureBandFilter(BandFilter& filter, double centerHz,
                         double sampleRate) {
    const double omega = 2.0 * kPi * centerHz / sampleRate;
    const double sine = std::sin(omega);
    const double cosine = std::cos(omega);
    const double alpha = sine * 0.5; // Q = 1
    const double a0 = 1.0 + alpha;
    filter.b0 = alpha / a0;
    filter.b2 = -alpha / a0;
    filter.a1 = -2.0 * cosine / a0;
    filter.a2 = (1.0 - alpha) / a0;
}

bool buildBandTrajectories(const std::vector<double>& interleaved,
                           std::uint32_t channels,
                           std::uint32_t sampleRate,
                           std::array<std::vector<double>, kEventBandCount>& curves,
                           std::array<double, kEventBandCount>& leftEnergy,
                           std::array<double, kEventBandCount>& rightEnergy,
                           AcousticAnalysisError& error,
                           const std::atomic<bool>* cancel,
                           const AcousticAnalysisProgressCallback& progress) {
    const auto edges = bandEdges(sampleRate);
    std::array<BandFilter, kEventBandCount> filters {};
    std::array<double, kEventBandCount> sumSquares {};
    std::uint64_t samplesInHop = 0;
    const std::uint64_t hop = std::max<std::uint64_t>(
        64, static_cast<std::uint64_t>(std::llround(sampleRate * 0.010)));
    const std::uint64_t frameCount = interleaved.size() / channels;
    for (std::size_t band = 0; band < kEventBandCount; ++band) {
        const double center = std::sqrt(edges[band] * edges[band + 1]);
        configureBandFilter(filters[band], center, sampleRate);
        curves[band].reserve(static_cast<std::size_t>(
            (frameCount + hop - 1) / hop));
    }

    for (std::uint64_t frame = 0; frame < frameCount; ++frame) {
        if (cancel != nullptr && (frame % 65536u) == 0 &&
            cancel->load(std::memory_order_relaxed)) {
            setError(error, "cancelled", "Acoustic band analysis was cancelled.");
            return false;
        }
        const double* values = interleaved.data() +
            static_cast<std::size_t>(frame) * channels;
        const double left = values[0];
        const double right = channels == 1 ? left : values[1];
        const double mid = channels == 1 ? left : 0.5 * (left + right);
        for (std::size_t band = 0; band < kEventBandCount; ++band) {
            const double yMid = filterSample(mid, filters[band].mid, filters[band]);
            const double yLeft = filterSample(left, filters[band].left, filters[band]);
            const double yRight = filterSample(right, filters[band].right, filters[band]);
            sumSquares[band] += yMid * yMid;
            leftEnergy[band] += yLeft * yLeft;
            rightEnergy[band] += yRight * yRight;
        }
        ++samplesInHop;
        if (samplesInHop >= hop || frame + 1 == frameCount) {
            for (std::size_t band = 0; band < kEventBandCount; ++band) {
                curves[band].push_back(std::sqrt(
                    sumSquares[band] / static_cast<double>(samplesInHop) + 1e-30));
                sumSquares[band] = 0.0;
            }
            samplesInHop = 0;
        }
        if (progress && frame != 0 && (frame % 131072u) == 0)
            progress({"Event band trajectories", frame, frameCount});
    }
    return true;
}

bool computeSpectrumPair(AudioFileReader& reader, std::uint64_t firstFrame,
                         std::uint64_t frameCount, SpectralProfile& mid,
                         SpectralProfile& left, SpectralProfile& right,
                         AcousticAnalysisError& error,
                         const std::atomic<bool>* cancel) {
    const auto& info = reader.info();
    if (frameCount < static_cast<std::uint64_t>(info.sampleRate * 0.030)) {
        setError(error, "event-window-too-short",
            "Transient event requires at least 30 ms after onset.");
        return false;
    }
    const double start = static_cast<double>(firstFrame) / info.sampleRate;
    const double duration = static_cast<double>(frameCount) / info.sampleRate;
    const double center = start + 0.5 * duration;
    SignalAnalysisError signalError;
    if (!computeSpectrum(reader, AnalysisChannel::Mid, center, duration,
                         mid, signalError, cancel)) {
        setError(error, signalError.code.c_str(), signalError.message);
        return false;
    }
    if (!computeSpectrum(reader, AnalysisChannel::Left, center, duration,
                         left, signalError, cancel)) {
        setError(error, signalError.code.c_str(), signalError.message);
        return false;
    }
    if (!computeSpectrum(reader, AnalysisChannel::Right, center, duration,
                         right, signalError, cancel)) {
        setError(error, signalError.code.c_str(), signalError.message);
        return false;
    }
    return true;
}

double energyInBand(const SpectralProfile& spectrum, double lowHz,
                   double highHz) {
    if (spectrum.rawMagnitude.empty() || spectrum.frequencyResolution <= 0.0)
        return 0.0;
    const std::size_t first = std::min(
        spectrum.rawMagnitude.size() - 1,
        static_cast<std::size_t>(std::max(0.0,
            std::ceil(lowHz / spectrum.frequencyResolution))));
    const std::size_t last = std::min(
        spectrum.rawMagnitude.size(),
        static_cast<std::size_t>(std::max(0.0,
            std::floor(highHz / spectrum.frequencyResolution) + 1.0)));
    double sum = 0.0;
    for (std::size_t i = first; i < last; ++i)
        sum += spectrum.rawMagnitude[i] * spectrum.rawMagnitude[i];
    return std::sqrt(sum + 1e-30);
}

double onsetFrameSeconds(AudioFileReader& reader,
                         std::uint64_t& onsetFrame,
                         AcousticAnalysisError& error,
                         const std::atomic<bool>* cancel,
                         const AcousticAnalysisProgressCallback& progress) {
    FrameEnvelope envelope;
    const double onset = onsetSeconds(
        reader, onsetFrame, envelope, error, cancel, progress);
    return onset;
}

bool readMonoWindow(AudioFileReader& reader, std::uint64_t startFrame,
                    std::uint64_t frameCount, std::vector<double>& mono,
                    AcousticAnalysisError& error,
                    const std::atomic<bool>* cancel,
                    const AcousticAnalysisProgressCallback& progress,
                    const char* stage) {
    std::vector<double> interleaved;
    if (!readFrames(reader, startFrame, frameCount, interleaved,
                    error, cancel, progress, stage))
        return false;
    const auto channels = reader.info().channels;
    mono.resize(static_cast<std::size_t>(frameCount));
    for (std::size_t i = 0; i < mono.size(); ++i)
        mono[i] = monoSample(interleaved.data() + i * channels, channels);
    return true;
}

double rms(const std::vector<double>& values) {
    if (values.empty())
        return 0.0;
    double sum = 0.0;
    for (double value : values)
        sum += value * value;
    return std::sqrt(sum / values.size());
}

struct CorrelationResult {
    double correlation = 0.0;
    double delaySamples = 0.0;
};

CorrelationResult estimateDelay(const std::vector<double>& reference,
                                const std::vector<double>& target,
                                std::uint32_t sampleRate) {
    CorrelationResult result;
    const std::size_t stride = std::max<std::size_t>(1, sampleRate / 12000u);
    const std::size_t count = std::min(reference.size(), target.size()) / stride;
    if (count < 256)
        return result;

    std::vector<double> ref(count), dst(count);
    for (std::size_t i = 0; i < count; ++i) {
        ref[i] = reference[i * stride];
        dst[i] = target[i * stride];
    }
    const double meanRef = std::accumulate(ref.begin(), ref.end(), 0.0) / count;
    const double meanDst = std::accumulate(dst.begin(), dst.end(), 0.0) / count;
    for (double& value : ref) value -= meanRef;
    for (double& value : dst) value -= meanDst;

    const std::size_t maximumLag = std::min<std::size_t>(
        static_cast<std::size_t>(std::llround(0.050 * sampleRate / stride)),
        count / 4);
    if (maximumLag < 1)
        return result;
    std::vector<double> correlation(2 * maximumLag + 1, 0.0);
    for (std::int64_t lag = -static_cast<std::int64_t>(maximumLag);
         lag <= static_cast<std::int64_t>(maximumLag); ++lag) {
        const std::size_t refStart = lag < 0
            ? static_cast<std::size_t>(-lag) : 0;
        const std::size_t targetStart = lag > 0
            ? static_cast<std::size_t>(lag) : 0;
        const std::size_t overlap = count -
            std::max(refStart, targetStart);
        double sum = 0.0;
        for (std::size_t i = 0; i < overlap; ++i)
            sum += ref[refStart + i] * dst[targetStart + i];
        correlation[static_cast<std::size_t>(
            lag + static_cast<std::int64_t>(maximumLag))] = sum;
    }
    const auto peakIt = std::max_element(correlation.begin(), correlation.end());
    const auto peak = static_cast<std::size_t>(peakIt - correlation.begin());
    double lag = static_cast<double>(
        static_cast<std::int64_t>(peak) - static_cast<std::int64_t>(maximumLag));
    if (peak > 0 && peak + 1 < correlation.size()) {
        const double a = correlation[peak - 1];
        const double b = correlation[peak];
        const double c = correlation[peak + 1];
        const double denominator = a - 2.0 * b + c;
        if (std::abs(denominator) > 1e-20)
            lag += std::clamp(0.5 * (a - c) / denominator, -0.5, 0.5);
    }
    result.delaySamples = lag * stride;
    const double refEnergy = std::inner_product(
        ref.begin(), ref.end(), ref.begin(), 0.0);
    const double dstEnergy = std::inner_product(
        dst.begin(), dst.end(), dst.begin(), 0.0);
    if (refEnergy > 1e-20 && dstEnergy > 1e-20)
        result.correlation = std::clamp(*peakIt /
            std::sqrt(refEnergy * dstEnergy), -1.0, 1.0);
    return result;
}

} // namespace

bool analyzeAcousticEvent(AudioFileReader& reader,
                          AcousticEventModel& model,
                          AcousticAnalysisError& error,
                          const std::atomic<bool>* cancel,
                          const AcousticAnalysisProgressCallback& progress) {
    error = {};
    model = {};
    if (!validAudio(reader, error, "Acoustic event recording"))
        return false;
    AudioFileError integrityError;
    if (!reader.verifyIntegrity(integrityError, cancel)) {
        setError(error, integrityError.code.c_str(),
            "Acoustic event source integrity check failed: " + integrityError.message);
        return false;
    }

    const auto& info = reader.info();
    std::uint64_t onset = 0;
    FrameEnvelope wholeEnvelope;
    const double delay = onsetSeconds(
        reader, onset, wholeEnvelope, error, cancel, progress);
    if (delay < 0.0)
        return false;

    const std::uint64_t maximumFrames = static_cast<std::uint64_t>(
        std::llround(kEventMaximumSeconds * info.sampleRate));
    const std::uint64_t frameCount = std::min(
        info.frames - onset, maximumFrames);
    if (frameCount < static_cast<std::uint64_t>(info.sampleRate * 0.030)) {
        setError(error, "event-window-too-short",
            "Transient event has less than 30 ms of audio after onset.");
        return false;
    }

    std::vector<double> interleaved;
    if (!readFrames(reader, onset, frameCount, interleaved,
                    error, cancel, progress, "Reading event window"))
        return false;
    const std::size_t frameTotal = static_cast<std::size_t>(frameCount);
    std::vector<double> mid(frameTotal);
    for (std::size_t i = 0; i < frameTotal; ++i)
        mid[i] = monoSample(interleaved.data() + i * info.channels, info.channels);

    const std::uint64_t rmsFrame = std::max<std::uint64_t>(
        16, static_cast<std::uint64_t>(std::llround(info.sampleRate * 0.002)));
    std::vector<double> frameRms;
    frameRms.reserve(static_cast<std::size_t>((frameCount + rmsFrame - 1) / rmsFrame));
    for (std::uint64_t start = 0; start < frameCount; start += rmsFrame) {
        const auto count = std::min(rmsFrame, frameCount - start);
        double sum = 0.0;
        for (std::uint64_t i = 0; i < count; ++i) {
            const double value = mid[static_cast<std::size_t>(start + i)];
            sum += value * value;
        }
        frameRms.push_back(std::sqrt(sum / count + 1e-30));
    }
    const double peakRms = *std::max_element(frameRms.begin(), frameRms.end());
    if (peakRms < 1e-7) {
        setError(error, "event-silent", "Transient event is silent after onset.");
        return false;
    }

    model.masterGain = static_cast<float>(std::clamp(peakRms, 0.0, 4.0));
    model.onsetDelaySeconds = static_cast<float>(std::clamp(delay, 0.0, 3.0));
    model.durationSeconds = static_cast<float>(std::clamp(
        static_cast<double>(frameCount) / info.sampleRate, 0.001, 12.0));
    model.decayT20Seconds = static_cast<float>(decayT20(
        frameRms, static_cast<double>(rmsFrame) / info.sampleRate, peakRms));

    const std::size_t envelopeWindow = std::max<std::size_t>(
        16, static_cast<std::size_t>(std::llround(info.sampleRate * 0.004)));
    const std::size_t envelopeHalf = envelopeWindow / 2;
    std::array<double, kEventEnvelopeCount> rawEnvelope {};
    for (std::size_t point = 0; point < kEventEnvelopeCount; ++point) {
        const std::size_t center = static_cast<std::size_t>(
            std::llround(kEventEnvelopeTimes[point] * info.sampleRate));
        const std::size_t maximumStart = frameTotal > envelopeWindow
            ? frameTotal - envelopeWindow : 0;
        const std::size_t start = std::min(
            center > envelopeHalf ? center - envelopeHalf : 0,
            maximumStart);
        const std::size_t end = std::min(frameTotal, start + envelopeWindow);
        double sum = 0.0;
        for (std::size_t i = start; i < end; ++i)
            sum += mid[i] * mid[i];
        rawEnvelope[point] = end > start
            ? std::sqrt(sum / (end - start) + 1e-30) : 0.0;
    }
    const double envelopePeak = std::max(
        *std::max_element(rawEnvelope.begin(), rawEnvelope.end()), 1e-12);
    model.envelopeCount = static_cast<int>(kEventEnvelopeCount);
    for (std::size_t i = 0; i < kEventEnvelopeCount; ++i) {
        model.envelopeTimes[i] = static_cast<float>(kEventEnvelopeTimes[i]);
        model.envelope[i] = static_cast<float>(std::clamp(
            rawEnvelope[i] / envelopePeak, 0.0, 8.0));
    }

    std::array<std::vector<double>, kEventBandCount> bandCurves;
    std::array<double, kEventBandCount> leftEnergy {};
    std::array<double, kEventBandCount> rightEnergy {};
    if (!buildBandTrajectories(interleaved, info.channels, info.sampleRate,
                               bandCurves, leftEnergy, rightEnergy,
                               error, cancel, progress))
        return false;

    SpectralProfile midSpectrum, leftSpectrum, rightSpectrum;
    if (!computeSpectrumPair(reader, onset, frameCount,
                             midSpectrum, leftSpectrum, rightSpectrum,
                             error, cancel))
        return false;

    const auto edges = bandEdges(info.sampleRate);
    double totalEnergy = 0.0;
    for (std::size_t i = 1; i < midSpectrum.rawMagnitude.size(); ++i)
        totalEnergy += midSpectrum.rawMagnitude[i] * midSpectrum.rawMagnitude[i];
    const double totalLevel = std::sqrt(totalEnergy + 1e-30);
    model.bandCount = static_cast<int>(kEventBandCount);
    for (std::size_t band = 0; band < kEventBandCount; ++band) {
        auto& destination = model.bands[band];
        const double center = std::sqrt(edges[band] * edges[band + 1]);
        const double level = energyInBand(midSpectrum, edges[band], edges[band + 1]);
        const double leftLevel = std::sqrt(leftEnergy[band] + 1e-30);
        const double rightLevel = std::sqrt(rightEnergy[band] + 1e-30);
        const double pan = (rightLevel - leftLevel) /
            std::max(rightLevel + leftLevel, 1e-15);
        const double leftSpectral = energyInBand(
            leftSpectrum, edges[band], edges[band + 1]);
        const double rightSpectral = energyInBand(
            rightSpectrum, edges[band], edges[band + 1]);
        const double spectralPan = (rightSpectral - leftSpectral) /
            std::max(rightSpectral + leftSpectral, 1e-15);

        destination.centerHz = static_cast<float>(center);
        destination.gain = static_cast<float>(std::clamp(
            level / std::max(totalLevel, 1e-15), 0.0, 4.0));
        destination.decayT20Seconds = static_cast<float>(decayT20(
            bandCurves[band], 0.010, bandCurves[band].empty()
                ? 0.0 : *std::max_element(bandCurves[band].begin(),
                                          bandCurves[band].end())));
        destination.pan = static_cast<float>(std::clamp(
            std::isfinite(spectralPan) ? spectralPan : pan, -0.95, 0.95));
    }

    struct Peak {
        std::size_t index = 0;
        double magnitude = 0.0;
    };
    std::vector<Peak> peaks;
    const auto& magnitude = midSpectrum.rawMagnitude;
    if (magnitude.size() >= 3) {
        double maximum = 0.0;
        for (std::size_t i = 1; i + 1 < magnitude.size(); ++i) {
            if (magnitude[i] > maximum)
                maximum = magnitude[i];
            if (magnitude[i] > magnitude[i - 1] &&
                magnitude[i] >= magnitude[i + 1]) {
                const double frequency = i * midSpectrum.frequencyResolution;
                if (frequency >= 40.0 && frequency <= info.sampleRate * 0.44)
                    peaks.push_back({i, magnitude[i]});
            }
        }
        std::sort(peaks.begin(), peaks.end(),
            [](const Peak& a, const Peak& b) {
                return a.magnitude > b.magnitude;
            });
        model.modeCount = 0;
        for (const auto& peak : peaks) {
            if (model.modeCount >= static_cast<int>(kEventModeCount))
                break;
            const double relative = peak.magnitude / std::max(maximum, 1e-15);
            if (relative < 0.035)
                continue;
            const double halfPower = peak.magnitude * 0.7071067811865476;
            std::size_t left = peak.index, right = peak.index;
            while (left > 1 && magnitude[left] > halfPower)
                --left;
            while (right + 1 < magnitude.size() - 1 &&
                   magnitude[right] > halfPower)
                ++right;
            const double bandwidth = std::max(
                (right - left) * midSpectrum.frequencyResolution,
                midSpectrum.frequencyResolution);
            const double frequency = peak.index * midSpectrum.frequencyResolution;
            auto& mode = model.modes[model.modeCount++];
            mode.frequencyHz = static_cast<float>(frequency);
            mode.relativeAmplitude = static_cast<float>(std::clamp(relative, 0.0, 1.0));
            mode.q = static_cast<float>(std::clamp(frequency / bandwidth, 0.5, 120.0));
            const double leftValue = leftSpectrum.rawMagnitude[peak.index];
            const double rightValue = rightSpectrum.rawMagnitude[peak.index];
            mode.pan = static_cast<float>(std::clamp(
                (rightValue - leftValue) /
                std::max(rightValue + leftValue, 1e-15), -0.95, 0.95));
        }
    }

    if (progress)
        progress({"Acoustic event analysis complete", frameCount, frameCount});
    return true;
}

bool compareMicrophoneCaptures(AudioFileReader& reference,
                               AudioFileReader& target,
                               MicrophoneTransferModel& transfer,
                               AcousticAnalysisError& error,
                               const std::atomic<bool>* cancel,
                               const AcousticAnalysisProgressCallback& progress) {
    error = {};
    transfer = {};
    if (!validAudio(reference, error, "Reference microphone recording") ||
        !validAudio(target, error, "Target microphone recording"))
        return false;
    AudioFileError integrityError;
    if (!reference.verifyIntegrity(integrityError, cancel)) {
        setError(error, integrityError.code.c_str(),
            "Reference microphone source integrity check failed: " +
            integrityError.message);
        return false;
    }
    if (!target.verifyIntegrity(integrityError, cancel)) {
        setError(error, integrityError.code.c_str(),
            "Target microphone source integrity check failed: " +
            integrityError.message);
        return false;
    }
    if (reference.info().sampleRate != target.info().sampleRate) {
        setError(error, "microphone-sample-rate-mismatch",
            "Paired microphone recordings must use the same sample rate.");
        return false;
    }

    const auto rate = reference.info().sampleRate;
    std::uint64_t referenceOnset = 0, targetOnset = 0;
    FrameEnvelope referenceEnvelope, targetEnvelope;
    if (onsetSeconds(reference, referenceOnset, referenceEnvelope,
                     error, cancel, progress) < 0.0 ||
        onsetSeconds(target, targetOnset, targetEnvelope,
                     error, cancel, progress) < 0.0)
        return false;

    const std::uint64_t preRoll = static_cast<std::uint64_t>(
        std::llround(rate * 0.005));
    const std::uint64_t delayStart = std::min(referenceOnset, targetOnset) > preRoll
        ? std::min(referenceOnset, targetOnset) - preRoll : 0;
    const std::uint64_t quarterSecond = static_cast<std::uint64_t>(
        std::llround(rate * 0.25));
    const std::uint64_t delayCount = std::min({
        quarterSecond,
        reference.info().frames - delayStart,
        target.info().frames - delayStart
    });
    if (delayCount < 256) {
        setError(error, "microphone-overlap-too-short",
            "Paired microphone captures have less than 256 overlapping delay-estimation samples.");
        return false;
    }

    std::vector<double> referenceDelay, targetDelay;
    if (!readMonoWindow(reference, delayStart, delayCount, referenceDelay,
                        error, cancel, progress, "Reading reference microphone delay window") ||
        !readMonoWindow(target, delayStart, delayCount, targetDelay,
                        error, cancel, progress, "Reading target microphone delay window"))
        return false;
    const CorrelationResult delay = estimateDelay(
        referenceDelay, targetDelay, rate);

    const std::uint64_t commonStart = delayStart;
    const std::uint64_t maximumFrames = static_cast<std::uint64_t>(
        std::llround(kMicrophoneMaximumSeconds * rate));
    const std::uint64_t compareCount = std::min({
        maximumFrames,
        reference.info().frames - commonStart,
        target.info().frames - commonStart
    });
    if (compareCount < static_cast<std::uint64_t>(rate * 0.030)) {
        setError(error, "microphone-overlap-too-short",
            "Paired microphone captures overlap for less than 30 ms.");
        return false;
    }

    std::vector<double> referenceMono, targetMono;
    if (!readMonoWindow(reference, commonStart, compareCount, referenceMono,
                        error, cancel, progress, "Reading reference microphone spectrum window") ||
        !readMonoWindow(target, commonStart, compareCount, targetMono,
                        error, cancel, progress, "Reading target microphone spectrum window"))
        return false;

    const double referenceRms = rms(referenceMono);
    const double targetRms = rms(targetMono);
    if (referenceRms <= 1e-12 || targetRms <= 1e-12) {
        setError(error, "microphone-silent-pair",
            "Paired microphone capture is silent or near-silent.");
        return false;
    }
    transfer.relativeGainDb = static_cast<float>(
        20.0 * std::log10(targetRms / referenceRms));
    transfer.relativeDelayMs = static_cast<float>(
        delay.delaySamples * 1000.0 / rate);

    const double meanReference = std::accumulate(
        referenceMono.begin(), referenceMono.end(), 0.0) / referenceMono.size();
    const double meanTarget = std::accumulate(
        targetMono.begin(), targetMono.end(), 0.0) / targetMono.size();
    double refSquares = 0.0, targetSquares = 0.0, cross = 0.0;
    for (std::size_t i = 0; i < referenceMono.size(); ++i) {
        const double r = referenceMono[i] - meanReference;
        const double t = targetMono[i] - meanTarget;
        refSquares += r * r;
        targetSquares += t * t;
        cross += r * t;
    }
    const double correlationDenominator = std::sqrt(refSquares * targetSquares);
    if (correlationDenominator <= 1e-20) {
        setError(error, "microphone-correlation-invalid",
            "Paired microphone signals do not contain enough variance for correlation.");
        return false;
    }
    const double correlation = std::clamp(
        cross / correlationDenominator, -1.0, 1.0);

    SpectralProfile referenceSpectrum, targetSpectrum;
    SignalAnalysisError signalError;
    const double startSeconds = static_cast<double>(commonStart) / rate;
    const double durationSeconds = static_cast<double>(compareCount) / rate;
    const double centerSeconds = startSeconds + 0.5 * durationSeconds;
    if (!computeSpectrum(reference, AnalysisChannel::Mid, centerSeconds,
                         durationSeconds, referenceSpectrum, signalError, cancel) ||
        !computeSpectrum(target, AnalysisChannel::Mid, centerSeconds,
                         durationSeconds, targetSpectrum, signalError, cancel)) {
        setError(error, signalError.code.c_str(), signalError.message);
        return false;
    }

    const auto edges = bandEdges(rate);
    transfer.bandCount = static_cast<int>(kEventBandCount);
    for (std::size_t band = 0; band < kEventBandCount; ++band) {
        const double center = std::sqrt(edges[band] * edges[band + 1]);
        const double referenceLevel = energyInBand(
            referenceSpectrum, edges[band], edges[band + 1]);
        const double targetLevel = energyInBand(
            targetSpectrum, edges[band], edges[band + 1]);
        const double bandDb = 20.0 * std::log10(
            std::max(targetLevel, 1e-15) /
            std::max(referenceLevel, 1e-15));
        transfer.bandCenterHz[band] = static_cast<float>(center);
        transfer.bandGainDb[band] = static_cast<float>(std::clamp(
            bandDb - transfer.relativeGainDb, -36.0, 36.0));
    }

    if (progress)
        progress({"Microphone transfer analysis complete", compareCount, compareCount});
    (void)correlation; // Kept as an analysis diagnostic; V4 stores transfer parameters only.
    return true;
}

} // namespace fmvst::measurement
