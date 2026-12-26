#include "src/measurement/PresetWriter.h"


#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <fstream>
#include <map>
#include <limits>
#include <numeric>
#include <string>
#include <system_error>
#include <utility>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace fmvst::measurement {
namespace {

constexpr std::uint32_t kPresetVersion = 3;
constexpr std::uint32_t kKeyCount = 88;
constexpr std::uint32_t kPartialCount = 128;
constexpr std::uint32_t kEnvelopePoints = 27;
constexpr std::uint32_t kPartialPoints = 22;
constexpr std::uint32_t kNoiseBands = 10;
constexpr std::uint32_t kBodyModes = 24;
constexpr double kMinPartialFrequencyRatio = 0.25;
constexpr double kMaxPartialFrequencyRatio = 65.0;

void setError(PresetWriteError& error, const char* code,
              std::string message) {
    error.code = code;
    error.message = std::move(message);
}

bool writeU32(std::ostream& stream, std::uint32_t value) {
    const unsigned char bytes[4] = {
        static_cast<unsigned char>(value & 0xffu),
        static_cast<unsigned char>((value >> 8) & 0xffu),
        static_cast<unsigned char>((value >> 16) & 0xffu),
        static_cast<unsigned char>((value >> 24) & 0xffu)
    };
    stream.write(reinterpret_cast<const char*>(bytes), sizeof(bytes));
    return stream.good();
}

bool writeFloat(std::ostream& stream, double input) {
    if (!std::isfinite(input))
        return false;
    const float value = static_cast<float>(input);
    if (!std::isfinite(value))
        return false;
    std::uint32_t bits = 0;
    static_assert(sizeof(bits) == sizeof(value), "float must be 32-bit IEEE-754");
    std::memcpy(&bits, &value, sizeof(bits));
    return writeU32(stream, bits);
}

template <typename Range>
bool writeFixedFloats(std::ostream& stream, const Range& values,
                      std::size_t expected) {
    if (values.size() != expected)
        return false;
    for (const auto& value : values) {
        if (!writeFloat(stream, static_cast<double>(value)))
            return false;
    }
    return true;
}

bool writeByteString(std::ostream& stream, const std::string& value,
                     std::size_t maximumBytes) {
    if (value.size() > maximumBytes ||
        value.size() > std::numeric_limits<std::uint32_t>::max())
        return false;
    if (!writeU32(stream, static_cast<std::uint32_t>(value.size())))
        return false;
    stream.write(value.data(), static_cast<std::streamsize>(value.size()));
    return stream.good();
}

bool replaceFile(const std::filesystem::path& temporary,
                 const std::filesystem::path& destination,
                 std::string& reason) {
#if defined(_WIN32)
    if (!MoveFileExW(temporary.c_str(), destination.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        reason = "Could not replace the destination preset (Windows error " +
            std::to_string(GetLastError()) + ").";
        return false;
    }
    return true;
#else
    std::error_code ec;
    std::filesystem::rename(temporary, destination, ec);
    if (ec) {
        reason = "Could not replace destination preset: " + ec.message();
        return false;
    }
    return true;
#endif
}

bool writePartial(std::ostream& stream, const StablePartial& partial,
                  double noteDecay) {
    if (!partial.detected) {
        const std::array<double, 5> scalar {{
            0.0, 0.0, 0.0, 0.0, 2.5
        }};
        const std::array<double, kNativePartialTrackPointCount> amplitudes {};
        std::array<double, kNativePartialTrackPointCount> ratios {};
        std::array<double, kNativePartialTrackPointCount> stereo {};
        ratios.fill(1.0);
        return writeFixedFloats(stream, scalar, scalar.size()) &&
            writeFixedFloats(stream, amplitudes, amplitudes.size()) &&
            writeFixedFloats(stream, ratios, ratios.size()) &&
            writeFixedFloats(stream, stereo, stereo.size()) &&
            writeU32(stream, 0);
    }

    const double decay = partial.trajectory.decayT20Seconds > 0.0
        ? partial.trajectory.decayT20Seconds : noteDecay;
    const std::array<double, 5> scalar {{
        partial.phaseRadians,
        partial.secondaryPhaseRadians,
        std::clamp(partial.beatCents, -12.0, 12.0),
        std::clamp(partial.unisonLevel, 0.0, 0.95),
        std::clamp(decay, 0.15, 18.0)
    }};
    std::array<double, kNativePartialTrackPointCount> amplitudes {};
    std::array<double, kNativePartialTrackPointCount> ratios {};
    std::array<double, kNativePartialTrackPointCount> stereo {};
    double energy = 0.0;
    for (std::size_t i = 0; i < kNativePartialTrackPointCount; ++i) {
        amplitudes[i] = std::clamp(
            partial.trajectory.amplitude[i], 0.0, 4.0);
        ratios[i] = std::clamp(
            partial.trajectory.frequencyRatio[i],
            kMinPartialFrequencyRatio,
            kMaxPartialFrequencyRatio);
        stereo[i] = std::clamp(
            partial.trajectory.stereo[i], -0.85, 0.85);
        energy += amplitudes[i] * amplitudes[i];
    }
    const bool hasEnergy = energy > 1e-10;
    return writeFixedFloats(stream, scalar, scalar.size()) &&
        writeFixedFloats(stream, amplitudes, amplitudes.size()) &&
        writeFixedFloats(stream, ratios, ratios.size()) &&
        writeFixedFloats(stream, stereo, stereo.size()) &&
        writeU32(stream, hasEnergy ? 1u : 0u);
}

bool writeNote(std::ostream& stream, const StableNoteAnalysis& note) {
    const std::array<double, 8> scalar {{
        note.pitchCents,
        note.inharmonicity,
        note.attackSeconds,
        note.decayT20Seconds,
        note.sampleRms,
        note.sustainGain,
        note.stereoCorrelation,
        note.stereoWidthDb
    }};
    if (!writeFixedFloats(stream, scalar, scalar.size()))
        return false;
    if (!writeFixedFloats(stream, note.envelope, kNativeEnvelopePointCount))
        return false;

    for (const auto& band : note.noise) {
        std::array<double, kNativePartialTrackPointCount> scaled {};
        for (std::size_t i = 0; i < scaled.size(); ++i) {
            scaled[i] = std::clamp(band[i] * 0.018, 0.0, 0.18);
        }
        if (!writeFixedFloats(stream, scaled, scaled.size()))
            return false;
    }
    for (const auto& band : note.noiseStereo) {
        std::array<double, kNativePartialTrackPointCount> values {};
        for (std::size_t i = 0; i < values.size(); ++i)
            values[i] = std::clamp(band[i], -0.85, 0.85);
        if (!writeFixedFloats(stream, values, values.size()))
            return false;
    }

    std::array<double, kNativeBodyModeCount> bodyAmplitude {};
    std::array<double, kNativeBodyModeCount> bodyPan {};
    for (std::size_t i = 0; i < kNativeBodyModeCount; ++i) {
        bodyAmplitude[i] = std::clamp(note.bodyModeAmplitude[i], 0.0, 0.30);
        bodyPan[i] = std::clamp(note.bodyModePan[i], -0.85, 0.85);
    }
    if (!writeFixedFloats(stream, bodyAmplitude, bodyAmplitude.size()) ||
        !writeFixedFloats(stream, bodyPan, bodyPan.size()))
        return false;

    for (const auto& partial : note.partials) {
        if (!writePartial(stream, partial, note.decayT20Seconds))
            return false;
    }
    return true;
}

} // namespace

bool writeMeasuredPreset(std::vector<StableNoteAnalysis>& measurements,
                         const PresetWriteOptions& options,
                         PresetWriteReport& report,
                         PresetWriteError& error) {
    error = {};
    report = {};
    if (measurements.empty()) {
        setError(error, "no-measurements",
            "No measured note profiles are available to save.");
        return false;
    }
    if (options.outputPath.empty()) {
        setError(error, "output-path-empty",
            "A destination path is required for the measured preset.");
        return false;
    }
    if (options.presetName.size() > 128) {
        setError(error, "preset-name-too-long",
            "Preset name exceeds 128 UTF-8 bytes.");
        return false;
    }

    std::map<std::pair<int, int>, std::size_t> profileCounts;
    for (const auto& item : measurements) {
        if (item.midi < 21 || item.midi > 108 ||
            item.velocity < 1 || item.velocity > 127) {
            setError(error, "profile-out-of-range",
                "A measured profile has a MIDI key or velocity outside the supported range.");
            return false;
        }
        if (!item.stableAnalysisComplete || !item.timeTrajectoryComplete ||
            !item.noiseAnalysisComplete) {
            setError(error, "profile-analysis-incomplete",
                "Every profile must complete stable, time-trajectory and noise analysis before saving.");
            return false;
        }
        if (!profileCounts.emplace(
                std::make_pair(item.midi, item.velocity), 1u).second) {
            setError(error, "duplicate-midi-velocity",
                "More than one recording maps to the same MIDI/velocity profile.");
            return false;
        }
    }

    std::array<std::uint32_t, kKeyCount> profilesPerKey {};
    std::uint32_t maximumProfilesPerKey = 0;
    std::array<bool, kKeyCount> coveredKeys {};
    for (const auto& entry : profileCounts) {
        const int midi = entry.first.first;
        const std::size_t index = static_cast<std::size_t>(midi - 21);
        ++profilesPerKey[index];
        coveredKeys[index] = true;
        maximumProfilesPerKey = std::max(
            maximumProfilesPerKey, profilesPerKey[index]);
    }
    if (maximumProfilesPerKey == 0 || maximumProfilesPerKey > 127 ||
        measurements.size() > static_cast<std::size_t>(kKeyCount) * 127) {
        setError(error, "profile-count-invalid",
            "Measured preset contains too many velocity profiles.");
        return false;
    }

    std::sort(measurements.begin(), measurements.end(),
        [](const StableNoteAnalysis& left, const StableNoteAnalysis& right) {
            return left.midi != right.midi
                ? left.midi < right.midi
                : left.velocity < right.velocity;
        });

    std::vector<double> rmsValues;
    rmsValues.reserve(measurements.size());
    for (const auto& item : measurements) {
        if (!std::isfinite(item.sampleRms) || item.sampleRms <= 0.0) {
            setError(error, "reference-rms-invalid",
                "A measured source has an invalid RMS level.");
            return false;
        }
        rmsValues.push_back(item.sampleRms);
    }
    std::sort(rmsValues.begin(), rmsValues.end());
    const std::size_t middle = rmsValues.size() / 2;
    report.referenceRms = (rmsValues.size() & 1u)
        ? rmsValues[middle]
        : 0.5 * (rmsValues[middle - 1] + rmsValues[middle]);
    report.profileCount = static_cast<std::uint32_t>(measurements.size());
    report.keyCount = static_cast<std::uint32_t>(
        std::count(coveredKeys.begin(), coveredKeys.end(), true));
    report.maximumProfilesPerKey = maximumProfilesPerKey;
    report.bodyModes = selectBodyModes(measurements);

    // Body excitation requires a common modal bank, so apply it only after all
    // profiles have contributed their residual spectra to mode selection.
    for (auto& item : measurements) {
        if (item.bodySpectrumComplete) {
            applyBodyModes(item, report.bodyModes);
        } else {
            item.bodyModeAmplitude.fill(0.0);
            item.bodyModePan.fill(0.0);
            item.bodyAnalysisComplete = true;
        }
    }

    std::filesystem::path temporary = options.outputPath;
    temporary += ".tmp";
    std::error_code filesystemError;
    if (!options.outputPath.parent_path().empty()) {
        std::filesystem::create_directories(
            options.outputPath.parent_path(), filesystemError);
        if (filesystemError) {
            setError(error, "output-folder-create-failed",
                "Could not create preset output folder: " + filesystemError.message());
            return false;
        }
    }

    std::ofstream stream(temporary, std::ios::binary | std::ios::trunc);
    if (!stream) {
        setError(error, "preset-temp-open-failed",
            "Could not create the temporary preset output file.");
        return false;
    }

    static constexpr char magic[8] = {
        'F', 'M', 'V', 'S', 'T', 'P', '3', '\0'
    };
    stream.write(magic, sizeof(magic));
    const std::array<std::uint32_t, 9> header {{
        kPresetVersion, kKeyCount, maximumProfilesPerKey,
        kPartialCount, kEnvelopePoints, kPartialPoints,
        kNoiseBands, kBodyModes, report.profileCount
    }};
    bool written = stream.good();
    for (std::uint32_t value : header)
        written = written && writeU32(stream, value);
    written = written &&
        writeU32(stream, static_cast<std::uint32_t>(options.presetName.size())) &&
        writeU32(stream, options.preserveFactoryBodyModes ? 1u : 0u);
    if (written && !options.presetName.empty()) {
        stream.write(options.presetName.data(),
                     static_cast<std::streamsize>(options.presetName.size()));
        written = stream.good();
    }
    written = written && writeFloat(stream, report.referenceRms);
    for (double frequency : report.bodyModes.frequenciesHz)
        written = written && writeFloat(stream, frequency);
    for (double decay : report.bodyModes.decaySeconds)
        written = written && writeFloat(stream, decay);

    for (const auto& item : measurements) {
        written = written &&
            writeU32(stream, static_cast<std::uint32_t>(item.midi)) &&
            writeU32(stream, static_cast<std::uint32_t>(item.velocity)) &&
            writeNote(stream, item);
        if (!written)
            break;
    }

    stream.flush();
    written = written && stream.good();
    stream.close();
    written = written && !stream.fail();
    if (!written) {
        std::filesystem::remove(temporary, filesystemError);
        setError(error, "preset-write-failed",
            "The measured preset could not be serialized; a field was invalid or the disk write failed.");
        return false;
    }

    std::string replaceError;
    if (!replaceFile(temporary, options.outputPath, replaceError)) {
        std::filesystem::remove(temporary, filesystemError);
        setError(error, "preset-replace-failed", std::move(replaceError));
        return false;
    }
    report.formatVersion = kPresetVersion;
    report.bytesWritten = std::filesystem::file_size(
        options.outputPath, filesystemError);
    if (filesystemError) {
        setError(error, "preset-stat-failed",
            "Preset was written but its final file size could not be determined.");
        return false;
    }
    return true;
}

} // namespace fmvst::measurement
