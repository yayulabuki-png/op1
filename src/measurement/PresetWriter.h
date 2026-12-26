#pragma once

#include "src/measurement/NoteAnalysis.h"

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace fmvst::measurement {

struct PresetWriteOptions {
    std::filesystem::path outputPath;
    std::string presetName;
    bool preserveFactoryBodyModes = false;
};

struct PresetWriteReport {
    std::uint32_t formatVersion = 3;
    std::uint32_t profileCount = 0;
    std::uint32_t keyCount = 0;
    std::uint32_t maximumProfilesPerKey = 0;
    std::uint64_t bytesWritten = 0;
    double referenceRms = 0.0;
    BodyModeBank bodyModes;
};

struct PresetWriteError {
    std::string code;
    std::string message;
};

// Writes the existing FMVSTP3 binary layout without PCM audio or sample
// payloads. Input measurements are sorted/validated and their common body-mode
// bank plus per-note body excitation are applied before serialization.
bool writeMeasuredPreset(std::vector<StableNoteAnalysis>& measurements,
                         const PresetWriteOptions& options,
                         PresetWriteReport& report,
                         PresetWriteError& error);

} // namespace fmvst::measurement
