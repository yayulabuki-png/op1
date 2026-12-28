#pragma once

#include "src/measurement/SpectralAnalysis.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace fmvst::measurement {

inline constexpr std::size_t kNativePartialCount = 128;
inline constexpr std::size_t kNativeEnvelopePointCount = 27;
inline constexpr std::size_t kNativePartialTrackPointCount = 22;
inline constexpr std::size_t kNativeNoiseBandCount = 10;
inline constexpr std::size_t kNativeBodyModeCount = 24;

struct PartialTrajectory {
    std::array<double, kNativePartialTrackPointCount> amplitude {};
    std::array<double, kNativePartialTrackPointCount> frequencyRatio {};
    std::array<double, kNativePartialTrackPointCount> stereo {};
    double decayT20Seconds = 3.0;
    std::size_t decayFitPoints = 0;
    bool decayT20Fitted = false;
};

struct StablePartial {
    bool detected = false;
    double stableRatio = 1.0;
    double frequencyCorrection = 1.0;
    double amplitude = 0.0;
    double stereo = 0.0;
    double beatCents = 0.0;
    double unisonLevel = 0.0;
    double secondaryPhaseRadians = 0.0;
    double phaseRadians = 0.0;
    double refinedFrequencyHz = 0.0;
    PartialTrajectory trajectory;
};

struct StableNoteAnalysis {
    int midi = -1;
    int velocity = -1;
    std::uint32_t sampleRate = 0;
    std::uint32_t channels = 0;
    std::uint64_t frames = 0;
    AudioContainer container = AudioContainer::Unknown;
    AudioEncoding encoding = AudioEncoding::Unknown;
    AnalysisChannel analysisChannel = AnalysisChannel::Mono;
    double durationSeconds = 0.0;
    double sampleRms = 0.0;
    double sustainGain = 1.0;
    double signalPeak = 0.0;
    double audioPeak = 0.0;
    double clippingFraction = 0.0;
    double stereoCorrelation = 0.0;
    double stereoWidthDb = 0.0;
    double frequencyBinSpacingHz = 0.0;
    double dcOffset = 0.0;
    double dcOffsetToRms = 0.0;
    double midSideCancellationDb = 0.0;
    double spectralCentroidHz = 0.0;
    double spectralFlatness = 0.0;
    double onsetSeconds = 0.0;
    double attackSeconds = 0.028;
    double decayT20Seconds = 3.0;
    double pitchCents = 0.0;
    double inharmonicity = 0.0002;
    double stableWindowSeconds = 0.0;
    double partialWindowSeconds = 0.0;
    double frequencyWindowSeconds = 0.0;
    std::size_t detectedPartialCount = 0;
    std::size_t searchablePartialCount = 0;
    double partialDetectionRatio = 0.0;
    std::array<double, kNativeEnvelopePointCount> envelope {};
    std::array<StablePartial, kNativePartialCount> partials {};
    std::array<std::array<double, kNativePartialTrackPointCount>,
               kNativeNoiseBandCount> noise {};
    std::array<std::array<double, kNativePartialTrackPointCount>,
               kNativeNoiseBandCount> noiseStereo {};
    std::vector<float> bodyFrequenciesHz;
    std::vector<float> bodyResidual;
    std::vector<float> bodyResidualLeft;
    std::vector<float> bodyResidualRight;
    std::array<double, kNativeBodyModeCount> bodyModeAmplitude {};
    std::array<double, kNativeBodyModeCount> bodyModePan {};
    bool stableAnalysisComplete = false;
    bool timeTrajectoryComplete = false;
    bool noiseAnalysisComplete = false;
    bool bodySpectrumComplete = false;
    bool bodyAnalysisComplete = false;
};

struct BodyModeBank {
    std::array<double, kNativeBodyModeCount> frequenciesHz {};
    std::array<double, kNativeBodyModeCount> decaySeconds {};
    bool selectedFromMeasurements = false;
};

struct NoteAnalysisError;

// Collapses same-key/velocity recordings into one measured profile using
// scalar/trajectory medians and circular phase averaging. Incomplete takes
// are rejected; PCM and source-file ownership remain with the caller.
bool aggregateNoteTakes(const std::vector<StableNoteAnalysis>& takes,
                        StableNoteAnalysis& result,
                        NoteAnalysisError& error);

BodyModeBank selectBodyModes(
    const std::vector<StableNoteAnalysis>& measurements);
void applyBodyModes(StableNoteAnalysis& measurement,
                    const BodyModeBank& bank) noexcept;

struct NoteAnalysisError {
    std::string code;
    std::string message;
};

struct NoteAnalysisProgress {
    std::string stage;
    int midi = -1;
    int velocity = -1;
    std::uint64_t processedUnits = 0;
    std::uint64_t totalUnits = 0;
    std::string detail;
};

using NoteAnalysisProgressCallback =
    std::function<void(const NoteAnalysisProgress&)>;

// Performs the first (stable spectral) stage of the native piano analyzer:
// onset/envelope, tuning, stiff-string inharmonicity, and up to 128 stable
// partial profiles and time-varying partial/noise tracks. Body-mode extraction remains a later stage.
bool analyzeStablePianoNote(AudioFileReader& reader, int midi, int velocity,
                            StableNoteAnalysis& result,
                            NoteAnalysisError& error,
                            const std::atomic<bool>* cancel = nullptr,
                            const NoteAnalysisProgressCallback& progress = {});

double expectedPianoFrequency(int midi) noexcept;
double predictedPianoPartialFrequency(int harmonic, double fundamentalHz,
                                     double inharmonicity) noexcept;

} // namespace fmvst::measurement
