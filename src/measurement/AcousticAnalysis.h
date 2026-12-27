#pragma once

#include "src/engine/ParametricAcoustics.h"
#include "src/measurement/AudioFile.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>

namespace fmvst::measurement {

struct AcousticAnalysisError {
    std::string code;
    std::string message;
};

struct AcousticAnalysisProgress {
    std::string stage;
    std::uint64_t processedFrames = 0;
    std::uint64_t totalFrames = 0;
};

using AcousticAnalysisProgressCallback =
    std::function<void(const AcousticAnalysisProgress&)>;

// Analyses one bounded transient window and returns scalar model data only.
// The source is never retained in the returned structure or copied to output.
bool analyzeAcousticEvent(
    AudioFileReader& reader,
    AcousticEventModel& model,
    AcousticAnalysisError& error,
    const std::atomic<bool>* cancel = nullptr,
    const AcousticAnalysisProgressCallback& progress = {});

// Compares synchronized microphone captures. Both inputs must use the same
// sample rate and mono/stereo channel layout. No PCM samples are retained.
bool compareMicrophoneCaptures(
    AudioFileReader& reference,
    AudioFileReader& target,
    MicrophoneTransferModel& transfer,
    AcousticAnalysisError& error,
    const std::atomic<bool>* cancel = nullptr,
    const AcousticAnalysisProgressCallback& progress = {});

} // namespace fmvst::measurement
