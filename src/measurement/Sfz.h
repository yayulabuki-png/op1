#pragma once

#include "src/measurement/Profiles.h"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace fmvst::measurement {

struct SfzRegion {
    std::filesystem::path sample;
    std::string sampleName;
    int rootKey = 60;
    int lowKey = 21;
    int highKey = 108;
    int lowVelocity = 1;
    int highVelocity = 127;
    double tuneCents = 0.0;
    double transpose = 0.0;
    double volumeDb = 0.0;
    std::uint64_t offset = 0;
    std::size_t regionIndex = 0;
};

struct SfzMapResult {
    bool success = false;
    std::vector<SfzRegion> regions;
    std::vector<AudioProfile> profiles;
    std::vector<std::string> errors;
    std::uint64_t temporaryBytes = 0;
};

struct SfzMapOptions {
    std::filesystem::path sfzPath;
    std::filesystem::path sampleRoot;
    std::filesystem::path temporaryRoot;
    std::uint64_t maximumSourceBytes = 128ull * 1024 * 1024;
    std::uint64_t maximumProfileBytes = 256ull * 1024 * 1024;
    std::uint64_t maximumTemporaryBytes = 4ull * 1024 * 1024 * 1024;
    std::uint64_t maximumSourceFiles = 100000;
};

struct SfzMapProgress {
    std::string stage;
    std::string currentFile;
    std::uint64_t completedProfiles = 0;
    std::uint64_t totalProfiles = 0;
    std::uint64_t temporaryBytes = 0;
};

using SfzMapProgressCallback = std::function<void(const SfzMapProgress&)>;

// Parse and expand the same conservative static SFZ subset as the legacy
// importer, then render mapped samples to temporary float64 WAV files.
// Dynamic region selection and unsupported playback opcodes are rejected.
SfzMapResult prepareSfzProfiles(
    const SfzMapOptions& options,
    const SfzMapProgressCallback& progress = {},
    const std::atomic<bool>* cancel = nullptr);

// Shared bounded transform primitives used by static SFZ and the native
// Kontakt KSP zone-map importer.
void limitMeasurementResampleRatio(
    double ratio, std::uint32_t maximumDenominator,
    std::uint32_t& numerator, std::uint32_t& denominator);
bool resampleMeasurementAudio(
    const std::vector<double>& source, std::uint32_t channels,
    std::uint32_t up, std::uint32_t down, std::uint64_t maximumFrames,
    std::vector<double>& output, std::string& error,
    const std::atomic<bool>* cancel = nullptr);
bool writeMeasurementFloat64Wave(
    const std::filesystem::path& path, const std::vector<double>& samples,
    std::uint32_t sampleRate, std::uint32_t channels,
    std::uint64_t maximumBytes, std::uint64_t& bytesWritten,
    std::string& error);

} // namespace fmvst::measurement
