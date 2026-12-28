#include "src/measurement/SignalAnalysis.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <numeric>
#include <utility>

namespace fmvst::measurement {
namespace {

constexpr std::uint64_t kAudioReadBlockFrames = 65536;
constexpr double kSilenceFloor = 1e-30;

void setError(SignalAnalysisError& error, const char* code,
              std::string message) {
    error.code = code;
    error.message = std::move(message);
}

struct Accumulator {
    double sum = 0.0;
    double squares = 0.0;
    double peak = 0.0;

    void add(double value) noexcept {
        sum += value;
        squares += value * value;
        peak = std::max(peak, std::abs(value));
    }

    double mean(std::uint64_t count) const noexcept {
        return count ? sum / static_cast<double>(count) : 0.0;
    }

    double rms(std::uint64_t count) const noexcept {
        return count
            ? std::sqrt(std::max(0.0, squares / static_cast<double>(count)))
            : 0.0;
    }
};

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

bool rewindReader(AudioFileReader& reader, SignalAnalysisError& error) {
    AudioFileError audioError;
    if (reader.seekFrame(0, audioError))
        return true;
    setError(error, audioError.code.c_str(), audioError.message);
    return false;
}

bool rewindReader(AudioFileReader& reader, AudioFileError& error) {
    AudioFileError seekError;
    if (reader.seekFrame(0, seekError))
        return true;
    error = std::move(seekError);
    return false;
}

} // namespace

const char* analysisChannelName(AnalysisChannel channel) noexcept {
    switch (channel) {
    case AnalysisChannel::Mono: return "mono";
    case AnalysisChannel::Mid: return "mid";
    case AnalysisChannel::Left: return "left";
    case AnalysisChannel::Right: return "right";
    case AnalysisChannel::Side: return "side";
    default: return "unknown";
    }
}

bool summarizeAudio(AudioFileReader& reader, AudioSummary& summary,
                    SignalAnalysisError& error,
                    const std::atomic<bool>* cancel,
                    const SignalAnalysisProgressCallback& progress) {
    error = {};
    summary = {};
    const AudioFileInfo& info = reader.info();
    if (info.frames == 0 || (info.channels != 1 && info.channels != 2)) {
        setError(error, "unsupported-channel-layout",
            "Native acoustic analysis currently accepts mono or stereo recordings.");
        return false;
    }
    if (!rewindReader(reader, error))
        return false;

    Accumulator mono, mid, left, right, side;
    double crossSum = 0.0;
    std::uint64_t clippedSamples = 0;
    constexpr double clippingThreshold = 1.0 - (1.0 / 1048576.0);
    const std::uint32_t channels = info.channels;
    std::vector<double> block(
        static_cast<std::size_t>(kAudioReadBlockFrames) * channels);
    std::uint64_t processed = 0;
    AudioFileError audioError;

    if (progress)
        progress({"Summarizing audio", 0, info.frames});

    while (processed < info.frames) {
        if (cancel != nullptr && cancel->load(std::memory_order_relaxed)) {
            rewindReader(reader, audioError);
            setError(error, "cancelled", "Audio summary was cancelled.");
            return false;
        }
        const std::uint64_t request = std::min(
            kAudioReadBlockFrames, info.frames - processed);
        std::uint64_t received = 0;
        if (!reader.readFrames(block.data(), request, received, audioError)) {
            rewindReader(reader, audioError);
            setError(error, audioError.code.c_str(), audioError.message);
            return false;
        }
        if (received == 0) {
            rewindReader(reader, audioError);
            setError(error, "unexpected-audio-eof",
                "The audio file ended before its declared frame count.");
            return false;
        }

        for (std::uint64_t index = 0; index < received; ++index) {
            const double* frame = block.data() +
                static_cast<std::size_t>(index) * channels;
            const double l = frame[0];
            const double r = channels == 2 ? frame[1] : l;
            const double m = channels == 2 ? 0.5 * (l + r) : l;
            const double s = channels == 2 ? 0.5 * (l - r) : 0.0;
            mono.add(channels == 1 ? l : m);
            left.add(l);
            if (channels == 2) {
                right.add(r);
                mid.add(m);
                side.add(s);
                crossSum += l * r;
            } else {
                mid.add(l);
            }
            if (std::abs(l) >= clippingThreshold)
                ++clippedSamples;
            if (channels == 2 && std::abs(r) >= clippingThreshold)
                ++clippedSamples;
        }

        processed += received;
        if (progress)
            progress({"Summarizing audio", processed, info.frames});
    }

    summary.frames = info.frames;
    summary.channels = channels;
    summary.audioPeak = channels == 1
        ? left.peak : std::max(left.peak, right.peak);
    summary.clippingFraction = static_cast<double>(clippedSamples) /
        static_cast<double>(info.frames * channels);

    if (channels == 1) {
        summary.monoRms = left.rms(info.frames);
        summary.midRms = summary.monoRms;
        summary.leftRms = summary.monoRms;
        summary.rightRms = summary.monoRms;
        summary.monoMean = left.mean(info.frames);
        summary.midMean = summary.monoMean;
        summary.leftMean = summary.monoMean;
        summary.rightMean = summary.monoMean;
        summary.monoPeak = left.peak;
        summary.midPeak = left.peak;
        summary.leftPeak = left.peak;
        summary.rightPeak = left.peak;
        summary.stereoCorrelation = summary.monoRms > 1e-12 ? 1.0 : 0.0;
        summary.analysisChannel = AnalysisChannel::Mono;
        summary.sampleRms = summary.monoRms;
    } else {
        summary.monoRms = mid.rms(info.frames);
        summary.midRms = mid.rms(info.frames);
        summary.leftRms = left.rms(info.frames);
        summary.rightRms = right.rms(info.frames);
        summary.sideRms = side.rms(info.frames);
        summary.monoMean = mid.mean(info.frames);
        summary.midMean = mid.mean(info.frames);
        summary.leftMean = left.mean(info.frames);
        summary.rightMean = right.mean(info.frames);
        summary.sideMean = side.mean(info.frames);
        summary.monoPeak = mid.peak;
        summary.midPeak = mid.peak;
        summary.leftPeak = left.peak;
        summary.rightPeak = right.peak;
        summary.sidePeak = side.peak;

        const double leftMean = left.mean(info.frames);
        const double rightMean = right.mean(info.frames);
        const double leftVariance = std::max(
            left.squares / static_cast<double>(info.frames) -
                leftMean * leftMean, 0.0);
        const double rightVariance = std::max(
            right.squares / static_cast<double>(info.frames) -
                rightMean * rightMean, 0.0);
        const double covariance =
            crossSum / static_cast<double>(info.frames) -
            leftMean * rightMean;
        const double denominator =
            std::sqrt(leftVariance) * std::sqrt(rightVariance);
        summary.stereoCorrelation = denominator > 1e-12
            ? std::clamp(covariance / denominator, -1.0, 1.0) : 0.0;

        const std::array<std::pair<AnalysisChannel, double>, 4> candidates {{
            {AnalysisChannel::Mid, summary.midRms},
            {AnalysisChannel::Left, summary.leftRms},
            {AnalysisChannel::Right, summary.rightRms},
            {AnalysisChannel::Side, summary.sideRms}
        }};
        auto strongest = candidates.begin();
        for (auto it = candidates.begin() + 1; it != candidates.end(); ++it) {
            if (it->second > strongest->second)
                strongest = it;
        }
        summary.analysisChannel = strongest->first;
        summary.sampleRms = strongest->second;
    }

    if (!rewindReader(reader, error))
        return false;
    if (progress)
        progress({"Audio summary complete", info.frames, info.frames});
    if (!std::isfinite(summary.sampleRms) || summary.sampleRms <= 1e-7) {
        setError(error, "silent-source", "Audio source is silent or near-silent.");
        return false;
    }
    return true;
}

bool computeFrameRms(AudioFileReader& reader, AnalysisChannel channel,
                     FrameEnvelope& envelope, SignalAnalysisError& error,
                     double frameMilliseconds,
                     const std::atomic<bool>* cancel,
                     const SignalAnalysisProgressCallback& progress) {
    error = {};
    envelope = {};
    const AudioFileInfo& info = reader.info();
    if (info.frames == 0 || (info.channels != 1 && info.channels != 2) ||
        !std::isfinite(frameMilliseconds) || frameMilliseconds <= 0.0) {
        setError(error, "invalid-envelope-input",
            "Frame RMS requires non-empty mono/stereo audio and a positive frame duration.");
        return false;
    }

    const double exactFrameSamples =
        static_cast<double>(info.sampleRate) * frameMilliseconds / 1000.0;
    if (!std::isfinite(exactFrameSamples) ||
        exactFrameSamples > static_cast<double>(
            std::numeric_limits<std::uint32_t>::max())) {
        setError(error, "invalid-envelope-frame-size",
            "Requested RMS frame size is outside the supported range.");
        return false;
    }
    envelope.frameSamples = std::max<std::uint32_t>(
        1, static_cast<std::uint32_t>(std::llround(exactFrameSamples)));
    envelope.frameSeconds = static_cast<double>(envelope.frameSamples) /
        static_cast<double>(info.sampleRate);
    const std::uint64_t expectedFrames =
        (info.frames + envelope.frameSamples - 1) / envelope.frameSamples;
    if (expectedFrames > std::numeric_limits<std::size_t>::max()) {
        setError(error, "envelope-size-overflow",
            "The requested envelope would exceed addressable memory.");
        return false;
    }
    envelope.rms.reserve(static_cast<std::size_t>(expectedFrames));

    if (!rewindReader(reader, error))
        return false;

    const std::uint32_t channels = info.channels;
    std::vector<double> block(
        static_cast<std::size_t>(kAudioReadBlockFrames) * channels);
    std::uint64_t processed = 0;
    std::uint32_t samplesInFrame = 0;
    double squareSum = 0.0;
    AudioFileError audioError;
    if (progress)
        progress({"Computing frame RMS", 0, info.frames});

    while (processed < info.frames) {
        if (cancel != nullptr && cancel->load(std::memory_order_relaxed)) {
            rewindReader(reader, audioError);
            envelope = {};
            setError(error, "cancelled", "Frame RMS analysis was cancelled.");
            return false;
        }
        const std::uint64_t request = std::min(
            kAudioReadBlockFrames, info.frames - processed);
        std::uint64_t received = 0;
        if (!reader.readFrames(block.data(), request, received, audioError)) {
            rewindReader(reader, audioError);
            envelope = {};
            setError(error, audioError.code.c_str(), audioError.message);
            return false;
        }
        if (received == 0) {
            rewindReader(reader, audioError);
            envelope = {};
            setError(error, "unexpected-audio-eof",
                "The audio file ended before its declared frame count.");
            return false;
        }

        for (std::uint64_t index = 0; index < received; ++index) {
            const double* frame = block.data() +
                static_cast<std::size_t>(index) * channels;
            const double sample = selectSample(frame, channels, channel);
            squareSum += sample * sample;
            ++samplesInFrame;
            if (samplesInFrame == envelope.frameSamples) {
                envelope.rms.push_back(std::sqrt(
                    squareSum / envelope.frameSamples + kSilenceFloor));
                squareSum = 0.0;
                samplesInFrame = 0;
            }
        }

        processed += received;
        if (progress)
            progress({"Computing frame RMS", processed, info.frames});
    }

    // Match the reference analyzer: the final incomplete frame is zero-padded
    // and its RMS denominator remains the full frame length.
    if (samplesInFrame > 0) {
        envelope.rms.push_back(std::sqrt(
            squareSum / envelope.frameSamples + kSilenceFloor));
    }

    if (!rewindReader(reader, error)) {
        envelope = {};
        return false;
    }
    if (progress)
        progress({"Frame RMS complete", info.frames, info.frames});
    return true;
}

double onsetFromEnvelope(const FrameEnvelope& envelope) noexcept {
    if (envelope.rms.empty() || !std::isfinite(envelope.frameSeconds) ||
        envelope.frameSeconds <= 0.0)
        return 0.0;
    const double peak = *std::max_element(
        envelope.rms.begin(), envelope.rms.end());
    if (!std::isfinite(peak) || peak <= 1e-12)
        return 0.0;
    const double threshold = std::max(
        peak * std::pow(10.0, -55.0 / 20.0), 1e-8);
    const auto active = std::find_if(
        envelope.rms.begin(), envelope.rms.end(),
        [threshold](double value) { return value >= threshold; });
    if (active == envelope.rms.end())
        return 0.0;
    return static_cast<double>(active - envelope.rms.begin()) *
        envelope.frameSeconds;
}

std::vector<double> sampleEnvelopeCurve(
    const FrameEnvelope& envelope, double onsetSeconds,
    const std::vector<double>& relativeTimes) {
    std::vector<double> result(relativeTimes.size(), 0.0);
    if (envelope.rms.empty() || envelope.frameSeconds <= 0.0)
        return result;

    for (std::size_t i = 0; i < relativeTimes.size(); ++i) {
        const double position =
            (onsetSeconds + relativeTimes[i]) / envelope.frameSeconds - 0.5;
        if (!std::isfinite(position) || position < 0.0 ||
            position > static_cast<double>(envelope.rms.size() - 1))
            continue;
        const auto leftIndex = static_cast<std::size_t>(std::floor(position));
        const auto rightIndex = std::min(leftIndex + 1, envelope.rms.size() - 1);
        const double fraction = position - static_cast<double>(leftIndex);
        result[i] = std::max(0.0,
            envelope.rms[leftIndex] * (1.0 - fraction) +
            envelope.rms[rightIndex] * fraction);
    }
    return result;
}

double decayFitT20(const FrameEnvelope& envelope,
                   std::size_t peakIndex) noexcept {
    if (envelope.rms.size() < 5 || peakIndex >= envelope.rms.size() ||
        !std::isfinite(envelope.frameSeconds) || envelope.frameSeconds <= 0.0)
        return 3.0;

    const double peakLevel = 20.0 * std::log10(
        std::max(envelope.rms[peakIndex], 1e-12));
    const double startSeconds = static_cast<double>(peakIndex) *
        envelope.frameSeconds + 0.20;
    const double endSeconds = std::min(
        static_cast<double>(envelope.rms.size() - 1) *
            envelope.frameSeconds + 0.5 * envelope.frameSeconds,
        static_cast<double>(peakIndex) * envelope.frameSeconds + 3.0);

    double sumX = 0.0;
    double sumY = 0.0;
    double sumXX = 0.0;
    double sumXY = 0.0;
    std::size_t count = 0;
    for (std::size_t i = 0; i < envelope.rms.size(); ++i) {
        const double time =
            (static_cast<double>(i) + 0.5) * envelope.frameSeconds;
        if (time < startSeconds || time > endSeconds)
            continue;
        const double level = 20.0 * std::log10(
            std::max(envelope.rms[i], 1e-12));
        if (level < peakLevel - 55.0)
            continue;
        sumX += time;
        sumY += level;
        sumXX += time * time;
        sumXY += time * level;
        ++count;
    }
    if (count < 12)
        return 3.0;

    const double n = static_cast<double>(count);
    const double denominator = n * sumXX - sumX * sumX;
    if (std::abs(denominator) < 1e-18)
        return 3.0;
    const double slope = (n * sumXY - sumX * sumY) / denominator;
    if (!std::isfinite(slope) || slope >= -0.05)
        return 3.0;
    return std::clamp(-20.0 / slope, 0.15, 18.0);
}

} // namespace fmvst::measurement
