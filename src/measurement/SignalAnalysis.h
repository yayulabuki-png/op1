#pragma once

#include "src/measurement/AudioFile.h"

#include <atomic>
#include <cstddef>
#include <functional>
#include <cstdint>
#include <string>
#include <vector>

namespace fmvst::measurement {

enum class AnalysisChannel { Mono, Mid, Left, Right, Side };

struct AudioSummary {
    std::uint64_t frames = 0;
    std::uint32_t channels = 0;
    double monoRms = 0.0;
    double midRms = 0.0;
    double leftRms = 0.0;
    double rightRms = 0.0;
    double sideRms = 0.0;
    double monoMean = 0.0;
    double midMean = 0.0;
    double leftMean = 0.0;
    double rightMean = 0.0;
    double sideMean = 0.0;
    double monoPeak = 0.0;
    double midPeak = 0.0;
    double leftPeak = 0.0;
    double rightPeak = 0.0;
    double sidePeak = 0.0;
    double stereoCorrelation = 0.0;
    double clippingFraction = 0.0;
    double audioPeak = 0.0;
    double sampleRms = 0.0;
    AnalysisChannel analysisChannel = AnalysisChannel::Mono;
};

struct FrameEnvelope {
    std::vector<double> rms;
    std::uint32_t frameSamples = 0;
    double frameSeconds = 0.0;
};

struct SignalAnalysisError {
    std::string code;
    std::string message;
};

struct SignalAnalysisProgress {
    std::string stage;
    std::uint64_t processedFrames = 0;
    std::uint64_t totalFrames = 0;
};

using SignalAnalysisProgressCallback =
    std::function<void(const SignalAnalysisProgress&)>;

// These routines read in fixed-size blocks. They never materialize the complete
// decoded recording in memory and always rewind the reader before returning.
bool summarizeAudio(AudioFileReader& reader, AudioSummary& summary,
                    SignalAnalysisError& error,
                    const std::atomic<bool>* cancel = nullptr,
                    const SignalAnalysisProgressCallback& progress = {});

bool computeFrameRms(AudioFileReader& reader, AnalysisChannel channel,
                     FrameEnvelope& envelope, SignalAnalysisError& error,
                     double frameMilliseconds = 2.5,
                     const std::atomic<bool>* cancel = nullptr,
                     const SignalAnalysisProgressCallback& progress = {});

double onsetFromEnvelope(const FrameEnvelope& envelope) noexcept;
std::vector<double> sampleEnvelopeCurve(const FrameEnvelope& envelope,
                                        double onsetSeconds,
                                        const std::vector<double>& relativeTimes);
double decayFitT20(const FrameEnvelope& envelope, std::size_t peakIndex) noexcept;
const char* analysisChannelName(AnalysisChannel channel) noexcept;

} // namespace fmvst::measurement
