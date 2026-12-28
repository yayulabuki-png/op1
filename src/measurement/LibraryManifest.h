#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace fmvst::measurement {

enum class LibraryRecordingKind {
    Note,
    Event
};

struct LibraryMicrophone {
    std::string id;
    std::string type;
    std::string model;
    std::string directivity;
    std::string position;
    double distanceM = 0.0;
    double azimuthDeg = 0.0;
    double elevationDeg = 0.0;
    bool reference = false;
};

struct LibraryRecording {
    std::filesystem::path sourcePath;
    std::string relativePath;
    LibraryRecordingKind kind = LibraryRecordingKind::Note;
    int midi = 0;
    int velocity = 0;
    std::uint32_t eventId = 0;
    std::string eventType;
    std::string microphoneId;
    std::string takeId;
    std::string sha256;
};

struct LibraryManifest {
    std::filesystem::path root;
    std::filesystem::path manifestPath;
    std::string referenceMicrophone;
    std::vector<LibraryMicrophone> microphones;
    std::vector<LibraryRecording> recordings;
};

struct LibraryManifestError {
    std::string code;
    std::string message;
};

struct LibraryManifestOptions {
    std::uint64_t maximumRecordings = 250000;
    std::uint64_t maximumManifestBytes = 8u * 1024u * 1024u;
};

// Loads and validates schema_version=1 manifests. Every source path is
// canonicalized (including symlinks) and must remain inside the library root.
// Source files are hashed incrementally; decoded PCM is never preloaded.
bool loadLibraryManifest(const std::filesystem::path& libraryRoot,
                         const std::filesystem::path& manifestPath,
                         LibraryManifest& manifest,
                         LibraryManifestError& error,
                         const LibraryManifestOptions& options = {});

bool libraryEventTypeId(const std::string& eventType,
                        std::uint32_t& eventId) noexcept;

} // namespace fmvst::measurement
