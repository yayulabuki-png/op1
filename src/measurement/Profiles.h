#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace fmvst::measurement {

struct AudioProfile {
    std::filesystem::path sourcePath;
    std::string relativePath;
    int midi = -1;
    int velocity = -1;
};

struct ProfileScanOptions {
    std::filesystem::path inputFolder;
    std::optional<std::filesystem::path> mappingCsv;
    std::uint64_t maximumAudioFiles = 250000;
};

struct ProfileScanProgress {
    std::string stage;
    std::string currentFile;
    std::uint64_t completedFiles = 0;
    std::uint64_t totalFiles = 0;
    std::uint64_t mappedProfiles = 0;
    std::uint64_t failedFiles = 0;
};

struct ProfileScanResult {
    bool success = false;
    bool cancelled = false;
    std::vector<AudioProfile> profiles;
    std::vector<std::string> errors;
};

using ProfileScanCallback = std::function<void(const ProfileScanProgress&)>;

// Discover and map isolated note recordings using the existing PURE PIANO
// filename conventions or an optional CSV (file,midi,velocity/layer).
// SFZ/NKA mapping is deliberately handled by the next native migration step.
ProfileScanResult discoverAudioProfiles(
    const ProfileScanOptions& options,
    const ProfileScanCallback& progress = {},
    const std::atomic<bool>* cancel = nullptr);

int normalizeMeasurementVelocity(int value);
int measurementVelocityFromLayer(int value);
int parseMeasurementNoteToken(const std::string& token);

} // namespace fmvst::measurement
