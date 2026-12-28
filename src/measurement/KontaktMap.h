#pragma once

#include "src/measurement/Profiles.h"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace fmvst::measurement {

// Metadata exported by kontakt/PURE_PIANO_KONTAKT_ZONE_EXPORTER.ksp.
// This format contains zone metadata only; no protected Kontakt container is
// opened or decoded by the native measurement worker.
struct KontaktLoop {
    std::uint32_t mode = 0;
    std::uint32_t start = 0;
    std::uint32_t length = 0;
    std::uint32_t crossfadeUs = 0;
    std::uint32_t count = 0;
    double tuningCents = 0.0;
};

struct KontaktZone {
    std::uint32_t zoneIndex = 0;
    std::uint32_t zoneId = 0;
    std::string samplePath;
    std::string sampleExtension;
    std::uint32_t lowKey = 0;
    std::uint32_t highKey = 127;
    std::uint32_t rootKey = 60;
    std::uint32_t lowVelocity = 1;
    std::uint32_t highVelocity = 127;
    std::uint32_t fadeLowKey = 0;
    std::uint32_t fadeHighKey = 0;
    std::uint32_t fadeLowVelocity = 0;
    std::uint32_t fadeHighVelocity = 0;
    std::int32_t tuneRaw = 0;
    std::int32_t volumeRaw = 0;
    std::int32_t panRaw = 0;
    std::uint32_t groupIndex = 0;
    std::uint32_t sampleStart = 0;
    std::uint32_t sampleEnd = 0;
    std::uint32_t sampleModRange = 0;
    std::uint32_t sampleRate = 0;
    std::uint32_t roundRobinClass = 0;
    std::uint32_t roundRobinPosition = 0;
    std::vector<KontaktLoop> loops;
    std::filesystem::path resolvedSample;
};

struct KontaktMapOptions {
    std::filesystem::path mapPath;
    std::filesystem::path sampleRoot;
    std::filesystem::path temporaryRoot;
    std::uint64_t maximumMapBytes = 16ull * 1024 * 1024;
    std::uint64_t maximumProfiles = 262144;
    std::uint64_t maximumSourceBytes = 128ull * 1024 * 1024;
    std::uint64_t maximumProfileBytes = 256ull * 1024 * 1024;
    std::uint64_t maximumTemporaryBytes = 4ull * 1024 * 1024 * 1024;
    std::uint64_t maximumSampleFrames = 100000000;
    std::uint64_t maximumTotalPlaybackFrames = 200000000;
    std::uint64_t maximumPlaybackPcmBytes = 900ull * 1024 * 1024;
};

struct KontaktMapProgress {
    std::string stage;
    std::string currentFile;
    std::uint64_t completedProfiles = 0;
    std::uint64_t totalProfiles = 0;
    std::uint64_t temporaryBytes = 0;
};

using KontaktMapProgressCallback =
    std::function<void(const KontaktMapProgress&)>;

struct KontaktMapResult {
    bool success = false;
    std::vector<KontaktZone> zones;
    std::vector<AudioProfile> profiles;
    std::vector<std::string> errors;
    std::uint64_t temporaryBytes = 0;
};

// Parse the documented KSP-exported pipe-delimited zone map, resolve only
// accessible lossless audio contained by the selected folder, and create
// bounded float64 WAV analysis copies for every mapped key. The companion
// .kontaktbank is written atomically after the measured preset succeeds.
KontaktMapResult prepareKontaktProfiles(
    const KontaktMapOptions& options,
    const KontaktMapProgressCallback& progress = {},
    const std::atomic<bool>* cancel = nullptr);

bool writeKontaktPlaybackBank(
    const KontaktMapResult& mapping,
    const std::filesystem::path& presetPath,
    const KontaktMapOptions& options,
    std::string& error);

} // namespace fmvst::measurement
