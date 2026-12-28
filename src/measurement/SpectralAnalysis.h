#pragma once

#include "src/measurement/AudioFile.h"
#include "src/measurement/SignalAnalysis.h"

#include <atomic>
#include <cstddef>
#include <limits>
#include <vector>

namespace fmvst::measurement {

struct SpectralProfile {
    std::uint32_t sampleRate = 0;
    std::uint64_t startFrame = 0;
    std::uint64_t stopFrame = 0;
    double startSeconds = 0.0;
    double stopSeconds = 0.0;
    double windowSum = 0.0;
    double frequencyResolution = 0.0;
    std::vector<double> amplitude;
    std::vector<double> rawMagnitude;
    std::vector<double> phase;
};

struct SpectralPeak {
    double frequencyHz = 0.0;
    double amplitude = 0.0;
    std::size_t bin = 0;
};

struct UnisonSpread {
    bool found = false;
    double cents = 0.0;
    double secondaryRatio = 0.0;
    std::size_t secondaryBin = 0;
};

bool computeSpectrum(AudioFileReader& reader, AnalysisChannel channel,
                     double centreSeconds, double durationSeconds,
                     SpectralProfile& spectrum, SignalAnalysisError& error,
                     const std::atomic<bool>* cancel = nullptr,
                     const SignalAnalysisProgressCallback& progress = {});

bool peakInBand(const SpectralProfile& spectrum, double centreHz,
                double toleranceHz, SpectralPeak& peak) noexcept;

bool refineFrequencyPeak(AudioFileReader& reader, AnalysisChannel channel,
                         const SpectralProfile& spectrum,
                         double initialFrequencyHz, double& refinedFrequencyHz,
                         double searchHz = -1.0, int iterations = 5,
                         SignalAnalysisError* error = nullptr,
                         const std::atomic<bool>* cancel = nullptr);

bool phaseAtFrequency(AudioFileReader& reader, AnalysisChannel channel,
                      double startSeconds, double stopSeconds,
                      double frequencyHz, double referenceTimeSeconds,
                      double& phaseRadians, SignalAnalysisError& error,
                      const std::atomic<bool>* cancel = nullptr);

UnisonSpread twoPeakSpread(const SpectralProfile& spectrum,
                           double centreHz, double toleranceHz) noexcept;

} // namespace fmvst::measurement
