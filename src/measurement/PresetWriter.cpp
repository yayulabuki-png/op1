#include "src/measurement/PresetWriter.h"
#include "src/measurement/Sha256.h"
#include "src/measurement/SignalAnalysis.h"


#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <map>
#include <limits>
#include <numeric>
#include <set>
#include <sstream>
#include <string>
#include <system_error>
#include <tuple>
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

bool writeAcousticExtension(std::ostream& stream,
                            const PresetWriteOptions& options,
                            PresetWriteError& error) {
    if (options.acousticEvents.size() > 65536 ||
        options.microphones.size() > 64) {
        setError(error, "acoustic-count-invalid",
            "The acoustic extension exceeds 65,536 events or 64 microphones.");
        return false;
    }

    std::set<std::tuple<std::uint32_t, std::uint32_t,
                        std::uint32_t, std::uint32_t>> eventKeys;
    for (const auto& record : options.acousticEvents) {
        if (record.eventId > fmvst::kAcousticRelease ||
            (record.midi != 0 && (record.midi < 21 || record.midi > 108)) ||
            (record.velocity != 0 &&
             (record.velocity < 1 || record.velocity > 127)) ||
            record.variant > 65535) {
            setError(error, "acoustic-event-identity-invalid",
                "An acoustic event has an unsupported type, MIDI, velocity, or variant.");
            return false;
        }
        if (!eventKeys.emplace(record.eventId, record.midi,
                               record.velocity, record.variant).second) {
            setError(error, "acoustic-event-duplicate",
                "Acoustic event type/MIDI/velocity/variant identities must be unique.");
            return false;
        }

        const auto& model = record.model;
        if (model.envelopeCount < 0 ||
            model.envelopeCount > fmvst::kAcousticEnvelopePoints ||
            model.bandCount < 0 || model.bandCount > fmvst::kAcousticBands ||
            model.modeCount < 0 || model.modeCount > fmvst::kAcousticModes) {
            setError(error, "acoustic-event-dimensions-invalid",
                "An acoustic event envelope, band, or mode count is outside the V4 limits.");
            return false;
        }
        if (!writeU32(stream, record.eventId) ||
            !writeU32(stream, record.midi) ||
            !writeU32(stream, record.velocity) ||
            !writeU32(stream, record.variant) ||
            !writeFloat(stream, std::clamp(double(model.masterGain), 0.0, 4.0)) ||
            !writeFloat(stream, std::clamp(double(model.onsetDelaySeconds), 0.0, 3.0)) ||
            !writeFloat(stream, std::clamp(double(model.durationSeconds), 0.001, 12.0)) ||
            !writeFloat(stream, std::clamp(double(model.decayT20Seconds), 0.01, 8.0)) ||
            !writeU32(stream, static_cast<std::uint32_t>(model.envelopeCount))) {
            setError(error, "acoustic-event-write-failed",
                "Could not serialize an acoustic event header.");
            return false;
        }

        float previousTime = -1.0f;
        for (int i = 0; i < model.envelopeCount; ++i) {
            const float time = model.envelopeTimes[i];
            if (!std::isfinite(time) || time < 0.0f || time <= previousTime ||
                !writeFloat(stream, time)) {
                setError(error, "acoustic-envelope-invalid",
                    "Acoustic event envelope times must be finite, nonnegative, and strictly increasing.");
                return false;
            }
            previousTime = time;
        }
        for (int i = 0; i < model.envelopeCount; ++i) {
            if (!writeFloat(stream, std::clamp(double(model.envelope[i]), 0.0, 8.0))) {
                setError(error, "acoustic-envelope-write-failed",
                    "Could not serialize an acoustic event envelope value.");
                return false;
            }
        }

        if (!writeU32(stream, static_cast<std::uint32_t>(model.bandCount))) {
            setError(error, "acoustic-band-write-failed",
                "Could not serialize an acoustic event band count.");
            return false;
        }
        for (int i = 0; i < model.bandCount; ++i) {
            const auto& band = model.bands[i];
            if (!writeFloat(stream, std::clamp(double(band.centerHz), 20.0, 86000.0)) ||
                !writeFloat(stream, std::clamp(double(band.gain), 0.0, 4.0)) ||
                !writeFloat(stream, std::clamp(double(band.decayT20Seconds), 0.01, 8.0)) ||
                !writeFloat(stream, std::clamp(double(band.pan), -0.95, 0.95))) {
                setError(error, "acoustic-band-write-failed",
                    "An acoustic event band contains a non-finite value.");
                return false;
            }
        }

        if (!writeU32(stream, static_cast<std::uint32_t>(model.modeCount))) {
            setError(error, "acoustic-mode-write-failed",
                "Could not serialize an acoustic event mode count.");
            return false;
        }
        for (int i = 0; i < model.modeCount; ++i) {
            const auto& mode = model.modes[i];
            if (!writeFloat(stream, std::clamp(double(mode.frequencyHz), 20.0, 86000.0)) ||
                !writeFloat(stream, std::clamp(double(mode.relativeAmplitude), 0.0, 1.0)) ||
                !writeFloat(stream, std::clamp(double(mode.q), 0.5, 120.0)) ||
                !writeFloat(stream, std::clamp(double(mode.pan), -0.95, 0.95))) {
                setError(error, "acoustic-mode-write-failed",
                    "An acoustic event mode contains a non-finite value.");
                return false;
            }
        }
    }

    std::set<std::string> microphoneIds;
    std::size_t referenceCount = 0;
    for (const auto& microphone : options.microphones) {
        if (microphone.id.empty() || microphone.id.size() > 64 ||
            microphone.type.size() > 64 || microphone.model.size() > 128 ||
            microphone.directivity.size() > 64 ||
            microphone.position.size() > 128 ||
            !microphoneIds.insert(microphone.id).second ||
            microphone.transfer.bandCount < 0 ||
            microphone.transfer.bandCount > fmvst::kAcousticBands) {
            setError(error, "microphone-profile-invalid",
                "A microphone profile has an empty/duplicate ID or exceeds a V4 field limit.");
            return false;
        }
        referenceCount += microphone.reference ? 1u : 0u;
    }
    if (!options.microphones.empty() && referenceCount != 1) {
        setError(error, "microphone-reference-invalid",
            "A V4 microphone bank must declare exactly one reference microphone.");
        return false;
    }

    for (const auto& microphone : options.microphones) {
        const auto& transfer = microphone.transfer;
        if (!writeByteString(stream, microphone.id, 64) ||
            !writeByteString(stream, microphone.type, 64) ||
            !writeByteString(stream, microphone.model, 128) ||
            !writeByteString(stream, microphone.directivity, 64) ||
            !writeByteString(stream, microphone.position, 128) ||
            !writeFloat(stream, std::clamp(double(microphone.distanceM), 0.0, 1000.0)) ||
            !writeFloat(stream, std::clamp(double(microphone.azimuthDeg), -360.0, 360.0)) ||
            !writeFloat(stream, std::clamp(double(microphone.elevationDeg), -90.0, 90.0)) ||
            !writeU32(stream, microphone.reference ? 1u : 0u) ||
            !writeFloat(stream, std::clamp(double(transfer.relativeGainDb), -48.0, 24.0)) ||
            !writeFloat(stream, std::clamp(double(transfer.relativeDelayMs), -1000.0, 1000.0)) ||
            !writeU32(stream, static_cast<std::uint32_t>(transfer.bandCount))) {
            setError(error, "microphone-profile-write-failed",
                "Could not serialize a microphone profile header.");
            return false;
        }
        for (int i = 0; i < transfer.bandCount; ++i) {
            if (!writeFloat(stream, std::clamp(double(transfer.bandCenterHz[i]), 20.0, 86000.0)) ||
                !writeFloat(stream, std::clamp(double(transfer.bandGainDb[i]), -36.0, 36.0))) {
                setError(error, "microphone-transfer-write-failed",
                    "A microphone transfer curve contains a non-finite value.");
                return false;
            }
        }
    }
    if (!stream.good()) {
        setError(error, "acoustic-extension-write-failed",
            "The V4 acoustic extension could not be written to disk.");
        return false;
    }
    return true;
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


std::string jsonEscaped(const std::string& value) {
    std::ostringstream output;
    for (unsigned char c : value) {
        switch (c) {
        case '"': output << "\\\""; break;
        case '\\': output << "\\\\"; break;
        case '\b': output << "\\b"; break;
        case '\f': output << "\\f"; break;
        case '\n': output << "\\n"; break;
        case '\r': output << "\\r"; break;
        case '\t': output << "\\t"; break;
        default:
            if (c < 0x20u)
                output << "\\u00" << std::hex << std::setw(2)
                       << std::setfill('0') << static_cast<unsigned>(c)
                       << std::dec;
            else
                output << static_cast<char>(c);
            break;
        }
    }
    return output.str();
}

void jsonString(std::ostream& stream, const std::string& value) {
    stream << '"' << jsonEscaped(value) << '"';
}

void jsonNumber(std::ostream& stream, double value) {
    if (!std::isfinite(value))
        stream << '0';
    else
        stream << std::setprecision(10) << value;
}

double median(std::vector<double> values) {
    if (values.empty())
        return 0.0;
    std::sort(values.begin(), values.end());
    const std::size_t middle = values.size() / 2;
    return values.size() & 1u
        ? values[middle]
        : 0.5 * (values[middle - 1] + values[middle]);
}

bool writeAuditSidecar(const std::vector<StableNoteAnalysis>& measurements,
                       const PresetWriteOptions& options,
                       PresetWriteReport& report,
                       std::string& error) {
    error.clear();
    if (measurements.empty()) {
        error = "Cannot write an audit report without measured profiles.";
        return false;
    }

    std::map<std::string, std::string> sourceHashes;
    std::set<std::string> sourceNames;
    for (const auto& sourcePath : options.sourceFiles) {
        std::string name = sourcePath.filename().u8string();
        if (name.empty())
            name = sourcePath.u8string();
        std::string key = name;
        std::size_t suffix = 2;
        while (sourceHashes.find(key) != sourceHashes.end())
            key = name + " (" + std::to_string(suffix++) + ")";
        std::string digest;
        std::string hashError;
        if (!sha256File(sourcePath, digest, hashError)) {
            error = hashError;
            return false;
        }
        sourceHashes.emplace(key, std::move(digest));
        sourceNames.insert(key);
    }

    std::map<int, std::uint32_t> profilesPerKey;
    std::set<int> velocityValues;
    std::set<int> midiValues;
    std::map<std::string, std::uint32_t> analysisChannelCounts;
    std::vector<double> detectionRatios;
    std::vector<double> decayFitRatios;
    std::vector<std::vector<double>> corrections;
    std::vector<std::vector<double>> ratios;
    std::vector<std::uint32_t> sampleRates;
    std::vector<std::uint32_t> clippedMidi;
    std::vector<std::uint32_t> stereoCancellationMidi;
    std::vector<double> profilePeakDbfs;
    std::vector<double> profileDcOffsets;
    std::vector<double> profileDcOffsetToRms;
    std::vector<double> profileCentroids;
    std::vector<double> profileFlatness;
    std::vector<double> profileMidSideCancellation;
    std::vector<double> profileDecayFit;
    std::vector<std::size_t> detectedCounts;
    std::vector<std::size_t> searchableCounts;
    std::vector<std::size_t> ratioOutOfRange;
    for (const auto& item : measurements) {
        ++profilesPerKey[item.midi];
        midiValues.insert(item.midi);
        velocityValues.insert(item.velocity);
        sampleRates.push_back(item.sampleRate);
        const std::string channel = analysisChannelName(item.analysisChannel);
        ++analysisChannelCounts[channel];

        detectionRatios.push_back(std::clamp(item.partialDetectionRatio, 0.0, 1.0));
        std::vector<double> profileCorrections;
        std::vector<double> profileRatios;
        std::size_t decayFitted = 0;
        std::size_t detected = 0;
        std::size_t outside = 0;
        for (const auto& partial : item.partials) {
            if (!partial.detected)
                continue;
            ++detected;
            profileRatios.push_back(partial.stableRatio);
            if (std::isfinite(partial.frequencyCorrection) &&
                partial.frequencyCorrection > 0.0) {
                profileCorrections.push_back(
                    1200.0 * std::log2(std::max(partial.frequencyCorrection, 1e-12)));
            }
            if (partial.trajectory.decayT20Fitted)
                ++decayFitted;
            if (partial.stableRatio < 0.90 || partial.stableRatio > 1.10)
                ++outside;
        }
        const double fitRatio = detected == 0
            ? 0.0 : static_cast<double>(decayFitted) / detected;
        decayFitRatios.push_back(fitRatio);
        corrections.push_back(std::move(profileCorrections));
        ratios.push_back(std::move(profileRatios));
        detectedCounts.push_back(item.detectedPartialCount);
        searchableCounts.push_back(item.searchablePartialCount);
        ratioOutOfRange.push_back(outside);
        profileDecayFit.push_back(fitRatio);
        const double peak = std::max(item.audioPeak, 1e-12);
        const double peakDbfs = 20.0 * std::log10(peak);
        profilePeakDbfs.push_back(peakDbfs);
        profileDcOffsets.push_back(item.dcOffset);
        profileDcOffsetToRms.push_back(item.dcOffsetToRms);
        profileCentroids.push_back(item.spectralCentroidHz);
        profileFlatness.push_back(item.spectralFlatness);
        profileMidSideCancellation.push_back(item.midSideCancellationDb);
        if (item.clippingFraction > 1e-5)
            clippedMidi.push_back(static_cast<std::uint32_t>(item.midi));
        if (item.channels == 2 && item.midSideCancellationDb < -12.0)
            stereoCancellationMidi.push_back(static_cast<std::uint32_t>(item.midi));
    }

    const std::uint32_t minProfiles = std::min_element(
        profilesPerKey.begin(), profilesPerKey.end(),
        [](const auto& left, const auto& right) {
            return left.second < right.second;
        })->second;
    const std::uint32_t maxProfiles = report.maximumProfilesPerKey;
    const auto minRate = sampleRates.empty()
        ? 0u : *std::min_element(sampleRates.begin(), sampleRates.end());
    const auto maxRate = sampleRates.empty()
        ? 0u : *std::max_element(sampleRates.begin(), sampleRates.end());
    const int minMidi = *midiValues.begin();
    const int maxMidi = *midiValues.rbegin();

    std::vector<std::string> recommendations;
    if (!clippedMidi.empty())
        recommendations.emplace_back(
            "One or more source recordings contain near-full-scale clipping; re-record or lower the input gain before measurement.");
    if (std::any_of(profileDcOffsetToRms.begin(), profileDcOffsetToRms.end(),
        [](double value) { return value > 0.01; }))
        recommendations.emplace_back(
            "Review source DC offsets; remove hardware or interface bias before capturing precision measurements.");
    if (!stereoCancellationMidi.empty())
        recommendations.emplace_back(
            "Some stereo sources have strong anti-correlation; inspect microphone polarity and phase alignment.");
    if (std::any_of(measurements.begin(), measurements.end(),
        [](const StableNoteAnalysis& item) { return item.durationSeconds < 1.0; }))
        recommendations.emplace_back(
            "Some notes are shorter than one second; longer natural tails improve decay and resonance estimation.");
    if (report.keyCount < 44)
        recommendations.emplace_back(
            "Measure more keys across the keyboard, especially bass, middle, and treble registers.");
    if (minProfiles < 10)
        recommendations.emplace_back(
            "This library contains fewer than 10 measured velocity profiles on at least one key; capture more velocity levels for finer dynamic timbre transitions.");
    if (std::any_of(ratioOutOfRange.begin(), ratioOutOfRange.end(),
        [](std::size_t value) { return value != 0; }))
        recommendations.emplace_back(
            "Some samples contain strongly inharmonic partials; check that their high-order resonances are intentional and that the note mapping is correct.");
    if (!detectionRatios.empty() &&
        *std::min_element(detectionRatios.begin(), detectionRatios.end()) < 0.35)
        recommendations.emplace_back(
            "Review low partial-detection profiles for noise, reverb, short duration, or incorrect key mapping.");
    if (!decayFitRatios.empty() &&
        *std::min_element(decayFitRatios.begin(), decayFitRatios.end()) < 0.25)
        recommendations.emplace_back(
            "Capture longer note tails so more partial decay curves can be measured.");

    std::filesystem::path sidecarPath = options.outputPath;
    sidecarPath += ".json";
    std::filesystem::path temporary = sidecarPath;
    temporary += ".tmp";
    std::ofstream stream(temporary, std::ios::binary | std::ios::trunc);
    if (!stream) {
        error = "Could not create temporary audit report: " + sidecarPath.u8string();
        return false;
    }

    stream << "{\n"
           << "  \"format\": \"PURE PIANO measured tone preset\",\n"
           << "  \"format_version\": " << report.formatVersion << ",\n"
           << "  \"acoustic_event_count\": " << options.acousticEvents.size() << ",\n"
           << "  \"microphone_profile_count\": " << options.microphones.size() << ",\n"
           << "  \"preset_name\": ";
    jsonString(stream, options.presetName);
    stream << ",\n"
           << "  \"factory_body_modes\": "
           << (options.preserveFactoryBodyModes ? "true" : "false") << ",\n";
    if (options.detailedAnalysis)
        stream << "  \"detailed_analysis_schema_version\": 1,\n";
    stream

           << "  \"source_audio_profiles\": " << report.profileCount << ",\n"
           << "  \"key_coverage_count\": " << report.keyCount << ",\n"
           << "  \"key_coverage_percent\": ";
    jsonNumber(stream, 100.0 * report.keyCount / 88.0);
    stream << ",\n"
           << "  \"profile_coverage_percent\": ";
    jsonNumber(stream, 100.0 * report.profileCount /
        (88.0 * std::max<std::uint32_t>(maxProfiles, 1)));
    stream << ",\n"
           << "  \"max_velocity_profiles_per_key\": " << maxProfiles << ",\n"
           << "  \"min_velocity_profiles_per_key\": " << minProfiles << ",\n"
           << "  \"velocity_profiles_per_key\": {";
    bool first = true;
    for (const auto& item : profilesPerKey) {
        stream << (first ? "\n" : ",\n") << "    \"" << item.first
               << "\": " << item.second;
        first = false;
    }
    if (!first)
        stream << '\n';
    stream << "  },\n"
           << "  \"velocity_values_covered\": [";
    first = true;
    for (int velocity : velocityValues) {
        stream << (first ? "" : ", ") << velocity;
        first = false;
    }
    stream << "],\n"
           << "  \"velocity_layers_covered\": " << velocityValues.size() << ",\n"
           << "  \"covered_midi_range\": [" << minMidi << ", " << maxMidi << "],\n"
           << "  \"measurement_quality\": {\n"
           << "    \"median_partial_detection_ratio\": ";
    jsonNumber(stream, median(detectionRatios));
    stream << ",\n"
           << "    \"median_decay_fit_ratio\": ";
    jsonNumber(stream, median(decayFitRatios));
    stream << ",\n"
           << "    \"sample_rate_range_hz\": [" << minRate << ", " << maxRate << "],\n"
           << "    \"analysis_channel_counts\": {";
    first = true;
    for (const auto& item : analysisChannelCounts) {
        stream << (first ? "\n" : ",\n") << "      ";
        jsonString(stream, item.first);
        stream << ": " << item.second;
        first = false;
    }
    if (!first)
        stream << '\n';
    stream << "    },\n"
           << "    \"clipped_profile_count\": " << clippedMidi.size() << ",\n"
           << "    \"stereo_cancellation_profile_count\": "
           << stereoCancellationMidi.size() << ",\n"
           << "    \"profiles\": [\n";
    for (std::size_t index = 0; index < measurements.size(); ++index) {
        const auto& item = measurements[index];
        const double peakDbfs = profilePeakDbfs[index];
        std::vector<double> profileCorrections = corrections[index];
        const double medianCorrection = median(profileCorrections);
        double maximumCorrection = 0.0;
        for (double value : profileCorrections)
            maximumCorrection = std::max(maximumCorrection, std::abs(value));
        double minimumRatio = 1.0, maximumRatio = 1.0;
        if (!ratios[index].empty()) {
            minimumRatio = *std::min_element(ratios[index].begin(), ratios[index].end());
            maximumRatio = *std::max_element(ratios[index].begin(), ratios[index].end());
        }
        stream << "      {\n"
               << "        \"midi\": " << item.midi << ",\n"
               << "        \"velocity\": " << item.velocity << ",\n"
               << "        \"sample_rate_hz\": " << item.sampleRate << ",\n"
               << "        \"sample_subtype\": ";
        jsonString(stream, audioEncodingName(item.encoding));
        stream << ",\n"
               << "        \"container\": ";
        jsonString(stream, audioContainerName(item.container));
        stream << ",\n"
               << "        \"channels\": " << item.channels << ",\n"
               << "        \"analysis_channel\": ";
        jsonString(stream, analysisChannelName(item.analysisChannel));
        stream << ",\n"
               << "        \"peak_dbfs\": ";
        jsonNumber(stream, peakDbfs);
        stream << ",\n"
               << "        \"clipping_fraction\": ";
        jsonNumber(stream, item.clippingFraction);
        stream << ",\n"
               << "        \"stereo_correlation\": ";
        jsonNumber(stream, item.stereoCorrelation);
        stream << ",\n"
               << "        \"dc_offset\": ";
        jsonNumber(stream, profileDcOffsets[index]);
        stream << ",\n"
               << "        \"dc_offset_to_rms\": ";
        jsonNumber(stream, profileDcOffsetToRms[index]);
        stream << ",\n"
               << "        \"spectral_centroid_hz\": ";
        jsonNumber(stream, profileCentroids[index]);
        stream << ",\n"
               << "        \"spectral_flatness\": ";
        jsonNumber(stream, profileFlatness[index]);
        stream << ",\n"
               << "        \"mid_side_cancellation_db\": ";
        jsonNumber(stream, profileMidSideCancellation[index]);
        stream << ",\n"
               << "        \"frequency_bin_spacing_hz\": ";
        jsonNumber(stream, item.frequencyBinSpacingHz);
        stream << ",\n"
               << "        \"stable_fft_window_seconds\": ";
        jsonNumber(stream, item.stableWindowSeconds);
        stream << ",\n"
               << "        \"median_frequency_refinement_cents\": ";
        jsonNumber(stream, medianCorrection);
        stream << ",\n"
               << "        \"max_abs_frequency_refinement_cents\": ";
        jsonNumber(stream, maximumCorrection);
        stream << ",\n"
               << "        \"partial_detection_ratio\": ";
        jsonNumber(stream, item.partialDetectionRatio);
        stream << ",\n"
               << "        \"partial_detected_count\": " << detectedCounts[index] << ",\n"
               << "        \"partial_searchable_count\": " << searchableCounts[index] << ",\n"
               << "        \"decay_fit_ratio\": ";
        jsonNumber(stream, profileDecayFit[index]);
        stream << ",\n"
               << "        \"pitch_cents\": ";
        jsonNumber(stream, item.pitchCents);
        stream << ",\n"
               << "        \"inharmonicity\": ";
        jsonNumber(stream, item.inharmonicity);
        stream << ",\n"
               << "        \"partial_frequency_ratio_min\": ";
        jsonNumber(stream, minimumRatio);
        stream << ",\n"
               << "        \"partial_frequency_ratio_max\": ";
        jsonNumber(stream, maximumRatio);
        stream << ",\n"
               << "        \"partial_frequency_ratios_outside_0_90_1_10\": "
               << ratioOutOfRange[index] << ",\n"
               << "        \"duration_seconds\": ";
        jsonNumber(stream, item.durationSeconds);

        if (options.detailedAnalysis) {
            stream << ",\n        \"sample_rms\": ";
            jsonNumber(stream, item.sampleRms);
            stream << ",\n        \"sustain_gain\": ";
            jsonNumber(stream, item.sustainGain);
            stream << ",\n        \"onset_seconds\": ";
            jsonNumber(stream, item.onsetSeconds);
            stream << ",\n        \"attack_seconds\": ";
            jsonNumber(stream, item.attackSeconds);
            stream << ",\n        \"decay_t20_seconds\": ";
            jsonNumber(stream, item.decayT20Seconds);
            stream << ",\n        \"stereo_width_db\": ";
            jsonNumber(stream, item.stereoWidthDb);
            stream << ",\n        \"stable_fft_window_seconds\": ";
            jsonNumber(stream, item.stableWindowSeconds);
            stream << ",\n        \"partial_amplitude_window_seconds\": ";
            jsonNumber(stream, item.partialWindowSeconds);
            stream << ",\n        \"frequency_tracking_window_seconds\": ";
            jsonNumber(stream, item.frequencyWindowSeconds);

            stream << ",\n        \"envelope_rms_relative_to_sample_rms\": [";
            for (std::size_t point = 0; point < item.envelope.size(); ++point) {
                if (point != 0)
                    stream << ", ";
                jsonNumber(stream, item.envelope[point]);
            }
            stream << "],\n        \"partials\": [";
            for (std::size_t partialIndex = 0;
                 partialIndex < item.partials.size(); ++partialIndex) {
                if (partialIndex != 0)
                    stream << ",";
                const auto& partial = item.partials[partialIndex];
                stream << "{\"detected\": "
                       << (partial.detected ? "true" : "false")
                       << ", \"stable_ratio\": ";
                jsonNumber(stream, partial.stableRatio);
                stream << ", \"frequency_correction\": ";
                jsonNumber(stream, partial.frequencyCorrection);
                stream << ", \"stable_stereo\": ";
                jsonNumber(stream, partial.stereo);
                stream << ", \"phase\": ";
                jsonNumber(stream, partial.phaseRadians);
                stream << ", \"secondary_phase\": ";
                jsonNumber(stream, partial.secondaryPhaseRadians);
                stream << ", \"beat\": ";
                jsonNumber(stream, partial.beatCents);
                stream << ", \"unison_level\": ";
                jsonNumber(stream, partial.unisonLevel);

                const auto writeTrack = [&stream](const char* name, const auto& values) {
                    stream << ", \"" << name << "\": [";
                    for (std::size_t point = 0; point < values.size(); ++point) {
                        if (point != 0)
                            stream << ", ";
                        jsonNumber(stream, values[point]);
                    }
                    stream << "]";
                };
                writeTrack("amplitude", partial.trajectory.amplitude);
                writeTrack("ratio", partial.trajectory.frequencyRatio);
                writeTrack("stereo", partial.trajectory.stereo);
                stream << ", \"decay_t20\": ";
                jsonNumber(stream, partial.trajectory.decayT20Seconds);
                stream << ", \"decay_fit_points\": "
                       << partial.trajectory.decayFitPoints
                       << ", \"decay_t20_fitted\": "
                       << (partial.trajectory.decayT20Fitted ? "true" : "false")
                       << "}";
            }
            stream << "],\n        \"noise_band_rms_relative_to_sample_rms\": [";
            for (std::size_t band = 0; band < item.noise.size(); ++band) {
                if (band != 0)
                    stream << ", ";
                stream << "[";
                for (std::size_t point = 0; point < item.noise[band].size(); ++point) {
                    if (point != 0)
                        stream << ", ";
                    jsonNumber(stream, item.noise[band][point]);
                }
                stream << "]";
            }
            stream << "],\n        \"noise_band_stereo_balance\": [";
            for (std::size_t band = 0; band < item.noiseStereo.size(); ++band) {
                if (band != 0)
                    stream << ", ";
                stream << "[";
                for (std::size_t point = 0; point < item.noiseStereo[band].size(); ++point) {
                    if (point != 0)
                        stream << ", ";
                    jsonNumber(stream, item.noiseStereo[band][point]);
                }
                stream << "]";
            }
            stream << "],\n        \"body_mode_excitation\": [";
            for (std::size_t mode = 0; mode < item.bodyModeAmplitude.size(); ++mode) {
                if (mode != 0)
                    stream << ", ";
                jsonNumber(stream, item.bodyModeAmplitude[mode]);
            }
            stream << "],\n        \"body_mode_stereo_balance\": [";
            for (std::size_t mode = 0; mode < item.bodyModePan.size(); ++mode) {
                if (mode != 0)
                    stream << ", ";
                jsonNumber(stream, item.bodyModePan[mode]);
            }
            stream << "]";
        }
        stream << "\n      }";
        if (index + 1 != measurements.size())
            stream << ',';
        stream << '\n';
    }
    stream << "    ],\n"
           << "    \"recommendations\": [";
    for (std::size_t i = 0; i < recommendations.size(); ++i) {
        if (i != 0)
            stream << ", ";
        jsonString(stream, recommendations[i]);
    }
    stream << "]\n"
           << "  },\n"
           << "  \"source_files\": [";
    for (std::size_t i = 0; i < sourceNames.size(); ++i) {
        if (i != 0)
            stream << ", ";
        auto it = sourceNames.begin();
        std::advance(it, static_cast<std::ptrdiff_t>(i));
        jsonString(stream, *it);
    }
    stream << "],\n"
           << "  \"source_sha256\": {";
    first = true;
    for (const auto& item : sourceHashes) {
        stream << (first ? "\n" : ",\n") << "    ";
        jsonString(stream, item.first);
        stream << ": ";
        jsonString(stream, item.second);
        first = false;
    }
    if (!first)
        stream << '\n';
    stream << "  },\n"
           << "  \"body_mode_hz\": [";
    for (std::size_t i = 0; i < report.bodyModes.frequenciesHz.size(); ++i) {
        if (i != 0) stream << ", ";
        jsonNumber(stream, report.bodyModes.frequenciesHz[i]);
    }
    stream << "],\n"
           << "  \"body_mode_tau_s\": [";
    for (std::size_t i = 0; i < report.bodyModes.decaySeconds.size(); ++i) {
        if (i != 0) stream << ", ";
        jsonNumber(stream, report.bodyModes.decaySeconds[i]);
    }
    stream << "],\n"
           << "  \"reference_rms\": ";
    jsonNumber(stream, report.referenceRms);
    stream << ",\n  \"preset_file\": ";
    jsonString(stream, options.outputPath.filename().u8string());
    stream << ",\n  \"preset_bytes\": " << report.bytesWritten
           << ",\n  \"sha256\": ";
    jsonString(stream, report.sha256);
    stream << ",\n  \"contains_pcm_audio\": false,\n"
           << "  \"input_folder_name\": ";
    jsonString(stream, options.inputFolderName);
    stream << ",\n  \"mapping_file\": ";
    if (options.mappingFile.empty())
        stream << "null";
    else
        jsonString(stream, options.mappingFile);
    const double elapsed = std::max(options.elapsedSeconds, 1e-9);
    stream << ",\n  \"measurement_runtime\": {\n"
           << "    \"elapsed_seconds\": ";
    jsonNumber(stream, options.elapsedSeconds);
    stream << ",\n    \"profiles_per_second\": ";
    jsonNumber(stream, measurements.size() / elapsed);
    stream << ",\n    \"worker_processes\": 1,\n"
           << "    \"parallel_strategy\": \"serial\",\n"
           << "    \"in_flight_task_limit\": 1,\n"
           << "    \"source_audio_retained_in_memory\": false\n"
           << "  }\n}\n";
    stream.flush();
    bool ok = stream.good();
    stream.close();
    ok = ok && !stream.fail();
    if (!ok) {
        std::error_code ec;
        std::filesystem::remove(temporary, ec);
        error = "Could not serialize the JSON audit report.";
        return false;
    }
    std::string replaceError;
    if (!replaceFile(temporary, sidecarPath, replaceError)) {
        std::error_code ec;
        std::filesystem::remove(temporary, ec);
        error = std::move(replaceError);
        return false;
    }
    report.auditPath = sidecarPath;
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

    const bool hasAcousticExtension =
        !options.acousticEvents.empty() || !options.microphones.empty();
    report.formatVersion = hasAcousticExtension ? 4u : kPresetVersion;
    static constexpr char magicV3[8] = {
        'F', 'M', 'V', 'S', 'T', 'P', '3', '\0'
    };
    static constexpr char magicV4[8] = {
        'F', 'M', 'V', 'S', 'T', 'P', '4', '\0'
    };
    const char* magic = hasAcousticExtension ? magicV4 : magicV3;
    stream.write(magic, 8);
    const std::array<std::uint32_t, 9> header {{
        report.formatVersion, kKeyCount, maximumProfilesPerKey,
        kPartialCount, kEnvelopePoints, kPartialPoints,
        kNoiseBands, kBodyModes, report.profileCount
    }};
    bool written = stream.good();
    for (std::uint32_t value : header)
        written = written && writeU32(stream, value);
    if (written && hasAcousticExtension) {
        written = writeU32(stream, static_cast<std::uint32_t>(options.acousticEvents.size())) &&
            writeU32(stream, static_cast<std::uint32_t>(options.microphones.size()));
    }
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
    if (written && hasAcousticExtension)
        written = writeAcousticExtension(stream, options, error);

    stream.flush();
    written = written && stream.good();
    stream.close();
    written = written && !stream.fail();
    if (!written) {
        std::filesystem::remove(temporary, filesystemError);
        if (error.code.empty()) {
            setError(error, "preset-write-failed",
                "The measured preset could not be serialized; a field was invalid or the disk write failed.");
        }
        return false;
    }

    std::string replaceError;
    if (!replaceFile(temporary, options.outputPath, replaceError)) {
        std::filesystem::remove(temporary, filesystemError);
        setError(error, "preset-replace-failed", std::move(replaceError));
        return false;
    }
    report.bytesWritten = std::filesystem::file_size(
        options.outputPath, filesystemError);
    if (filesystemError) {
        setError(error, "preset-stat-failed",
            "Preset was written but its final file size could not be determined.");
        return false;
    }
    std::string hashError;
    if (!sha256File(options.outputPath, report.sha256, hashError)) {
        setError(error, "preset-hash-failed",
            "Preset was written but its SHA-256 could not be calculated: " + hashError);
        return false;
    }
    std::string auditError;
    if (!writeAuditSidecar(measurements, options, report, auditError)) {
        setError(error, "preset-audit-write-failed",
            "Preset was written but its JSON audit report could not be saved: " +
                auditError);
        return false;
    }
    return true;
}

} // namespace fmvst::measurement
