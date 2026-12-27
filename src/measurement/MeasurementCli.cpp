#include "src/measurement/NoteAnalysis.h"
#include "src/measurement/AcousticAnalysis.h"
#include "src/measurement/KontaktMap.h"
#include "src/measurement/PresetWriter.h"
#include "src/measurement/Profiles.h"
#include "src/measurement/LibraryManifest.h"
#include "src/measurement/Sfz.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>
#include <map>
#include <sstream>
#include <set>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace {

using Clock = std::chrono::steady_clock;
using namespace fmvst::measurement;

std::string jsonEscape(const std::string& value) {
    std::string result;
    result.reserve(value.size() + 8);
    for (unsigned char c : value) {
        switch (c) {
        case '"': result += "\\\""; break;
        case '\\': result += "\\\\"; break;
        case '\n': result += "\\n"; break;
        case '\r': result += "\\r"; break;
        case '\t': result += "\\t"; break;
        default:
            if (c < 0x20) {
                constexpr char digits[] = "0123456789abcdef";
                result += "\\u00";
                result.push_back(digits[(c >> 4) & 0xf]);
                result.push_back(digits[c & 0xf]);
            } else {
                result.push_back(static_cast<char>(c));
            }
        }
    }
    return result;
}

std::string pathToUtf8(const std::filesystem::path& path) {
    const auto value = path.u8string();
    return std::string(value.begin(), value.end());
}

std::string wideToUtf8(const std::wstring& value) {
#if defined(_WIN32)
    if (value.empty())
        return {};
    const int count = WideCharToMultiByte(
        CP_UTF8, WC_ERR_INVALID_CHARS, value.data(),
        static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
    if (count <= 0)
        return {};
    std::string result(static_cast<std::size_t>(count), '\0');
    WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(),
        static_cast<int>(value.size()), result.data(), count, nullptr, nullptr);
    return result;
#else
    return std::string(value.begin(), value.end());
#endif
}

bool replaceProgressFile(const std::filesystem::path& temporary,
                         const std::filesystem::path& destination) {
#if defined(_WIN32)
    return MoveFileExW(temporary.c_str(), destination.c_str(),
        MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
#else
    std::error_code ec;
    std::filesystem::rename(temporary, destination, ec);
    return !ec;
#endif
}

class ProgressWriter {
public:
    explicit ProgressWriter(std::filesystem::path path)
        : path_(std::move(path)), started_(Clock::now()) {}

    void update(const std::string& stage, const std::string& currentFile,
                const std::string& message, int completed, int total,
                int successes, int failures, int midi, int velocity,
                bool terminal = false, bool failed = false,
                bool cancelled = false) {
        const double elapsed = std::chrono::duration<double>(
            Clock::now() - started_).count();
        double remaining = -1.0;
        if (completed > 0 && total > completed) {
            remaining = elapsed * static_cast<double>(total - completed) /
                static_cast<double>(completed);
        } else if (completed >= total && total > 0) {
            remaining = 0.0;
        }

        std::ostringstream json;
        json << std::setprecision(8)
             << "{\n"
             << "  \"stage\": \"" << jsonEscape(stage) << "\",\n"
             << "  \"current_file\": \"" << jsonEscape(currentFile) << "\",\n"
             << "  \"message\": \"" << jsonEscape(message) << "\",\n"
             << "  \"completed\": " << std::max(0, completed) << ",\n"
             << "  \"total\": " << std::max(0, total) << ",\n"
             << "  \"successes\": " << std::max(0, successes) << ",\n"
             << "  \"failures\": " << std::max(0, failures) << ",\n"
             << "  \"midi\": " << midi << ",\n"
             << "  \"velocity\": " << velocity << ",\n"
             << "  \"elapsed_seconds\": " << elapsed << ",\n"
             << "  \"remaining_seconds\": " << remaining << ",\n"
             << "  \"terminal\": " << (terminal ? "true" : "false") << ",\n"
             << "  \"failed\": " << (failed ? "true" : "false") << ",\n"
             << "  \"cancelled\": " << (cancelled ? "true" : "false") << "\n"
             << "}\n";

        const auto temporary = std::filesystem::path(path_.wstring() + L".tmp");
        {
            std::ofstream stream(temporary, std::ios::binary | std::ios::trunc);
            if (!stream)
                return;
            const std::string content = json.str();
            stream.write(content.data(),
                         static_cast<std::streamsize>(content.size()));
            stream.flush();
            if (!stream.good())
                return;
        }
        replaceProgressFile(temporary, path_);
    }

private:
    std::filesystem::path path_;
    Clock::time_point started_;
};

class CancellationWatcher {
public:
    explicit CancellationWatcher(std::filesystem::path progressPath)
        : markerPath_(std::move(progressPath)) {
        markerPath_ += L".cancel";
        // A user can press Cancel after the host starts the process but
        // before this watcher thread gets scheduled. Preserve that signal and
        // check it synchronously before starting the polling thread.
        std::error_code startupError;
        if (std::filesystem::exists(markerPath_, startupError) && !startupError)
            cancelled_.store(true, std::memory_order_release);
        watcher_ = std::thread([this] {
            while (!stopping_.load(std::memory_order_acquire)) {
                std::error_code existsError;
                if (std::filesystem::exists(markerPath_, existsError) &&
                    !existsError) {
                    cancelled_.store(true, std::memory_order_release);
                    return;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(40));
            }
        });
    }

    ~CancellationWatcher() {
        stopping_.store(true, std::memory_order_release);
        if (watcher_.joinable())
            watcher_.join();
        std::error_code ec;
        std::filesystem::remove(markerPath_, ec);
    }

    const std::atomic<bool>& token() const noexcept { return cancelled_; }
    bool cancelled() const noexcept {
        return cancelled_.load(std::memory_order_acquire);
    }

private:
    std::filesystem::path markerPath_;
    std::atomic<bool> cancelled_ {false};
    std::atomic<bool> stopping_ {false};
    std::thread watcher_;
};

class ScopedDirectory {
public:
    explicit ScopedDirectory(std::filesystem::path path)
        : path_(std::move(path)) {
        std::error_code ec;
        std::filesystem::create_directories(path_, ec);
        valid_ = !ec && std::filesystem::is_directory(path_, ec) && !ec;
    }
    ~ScopedDirectory() {
        if (valid_) {
            std::error_code ec;
            std::filesystem::remove_all(path_, ec);
        }
    }
    ScopedDirectory(const ScopedDirectory&) = delete;
    ScopedDirectory& operator=(const ScopedDirectory&) = delete;
    bool valid() const noexcept { return valid_; }
    const std::filesystem::path& path() const noexcept { return path_; }
private:
    std::filesystem::path path_;
    bool valid_ = false;
};

struct Arguments {
    std::filesystem::path input;
    std::filesystem::path output;
    std::filesystem::path mappingCsv;
    std::filesystem::path sfzMap;
    std::filesystem::path kontaktMap;
    std::filesystem::path manifest;
    std::filesystem::path progressFile;
    std::string presetName = "Measured Tone";
    bool detailedAudit = false;
};

void printUsage() {
    std::cout
        << "PURE PIANO native measurement worker\n"
        << "Usage: pure_piano_measurement_cli --input <folder> --output <file.fmpreset> "
           "[--name <preset name>] [--mapping-csv <file.csv> | --sfz-map <file.sfz> | --kontakt-map <file.nka> | --manifest <file.json>] [--progress <file.json>] [--detailed-audit]\n"
        << "Supported audio: lossless PCM/IEEE-float WAV, RF64, Wave64, AIFF, AU and CAF; "
           "native FLAC PCM16/PCM24/PCM32; validated standalone NCW subset. "
           "Mapping: MIDI/velocity filenames, CSV, static SFZ, KSP-exported Kontakt zones, "
           "or multi-microphone note/event manifests.\n";
}

bool parseArguments(int argc, wchar_t** argv, Arguments& args) {
    for (int i = 1; i < argc; ++i) {
        const std::wstring option = argv[i];
        if (option == L"--help" || option == L"-h") {
            printUsage();
            return false;
        }
        if (option == L"--detailed-audit") {
            args.detailedAudit = true;
            continue;
        }
        if (i + 1 >= argc)
            return false;
        const std::wstring value = argv[++i];
        if (option == L"--input")
            args.input = value;
        else if (option == L"--output")
            args.output = value;
        else if (option == L"--mapping-csv")
            args.mappingCsv = value;
        else if (option == L"--sfz-map")
            args.sfzMap = value;
        else if (option == L"--kontakt-map")
            args.kontaktMap = value;
        else if (option == L"--manifest")
            args.manifest = value;
        else if (option == L"--progress")
            args.progressFile = value;
        else if (option == L"--name")
            args.presetName = wideToUtf8(value);
        else
            return false;
    }
    if (args.input.empty() || args.output.empty() ||
        (static_cast<int>(!args.mappingCsv.empty()) +
         static_cast<int>(!args.sfzMap.empty()) +
         static_cast<int>(!args.kontaktMap.empty()) +
         static_cast<int>(!args.manifest.empty()) > 1))
        return false;
    if (args.progressFile.empty()) {
        args.progressFile = args.output;
        args.progressFile += L".progress.json";
    }
    return true;
}

bool parseArguments(int argc, char** argv, Arguments& args) {
    for (int i = 1; i < argc; ++i) {
        const std::string option = argv[i];
        if (option == "--help" || option == "-h") {
            printUsage();
            return false;
        }
        if (option == "--detailed-audit") {
            args.detailedAudit = true;
            continue;
        }
        if (i + 1 >= argc)
            return false;
        const std::string value = argv[++i];
        if (option == "--input")
            args.input = std::filesystem::u8path(value);
        else if (option == "--output")
            args.output = std::filesystem::u8path(value);
        else if (option == "--mapping-csv")
            args.mappingCsv = std::filesystem::u8path(value);
        else if (option == "--sfz-map")
            args.sfzMap = std::filesystem::u8path(value);
        else if (option == "--kontakt-map")
            args.kontaktMap = std::filesystem::u8path(value);
        else if (option == "--manifest")
            args.manifest = std::filesystem::u8path(value);
        else if (option == "--progress")
            args.progressFile = std::filesystem::u8path(value);
        else if (option == "--name")
            args.presetName = value;
        else
            return false;
    }
    if (args.input.empty() || args.output.empty() ||
        (static_cast<int>(!args.mappingCsv.empty()) +
         static_cast<int>(!args.sfzMap.empty()) +
         static_cast<int>(!args.kontaktMap.empty()) +
         static_cast<int>(!args.manifest.empty()) > 1))
        return false;
    if (args.progressFile.empty()) {
        args.progressFile = args.output;
        args.progressFile += ".progress.json";
    }
    return true;
}

int runMeasurement(const Arguments& args) {
    const auto measurementStarted = Clock::now();
    ProgressWriter progress(args.progressFile);
    CancellationWatcher cancellation(args.progressFile);
    const auto& cancel = cancellation.token();
    progress.update("Preparing native measurement", "", "Scanning the selected audio library.",
                    0, 0, 0, 0, -1, -1);

    std::vector<AudioProfile> profiles;
    std::vector<std::filesystem::path> auditSourceFiles;
    std::unique_ptr<ScopedDirectory> sfzTemporary;
    std::unique_ptr<ScopedDirectory> kontaktTemporary;
    KontaktMapResult kontaktMapped;
    KontaktMapOptions kontaktOptions;
    LibraryManifest libraryManifest;
    std::vector<fmvst::AcousticEventRecord> libraryEvents;
    std::vector<fmvst::AcousticMicrophoneProfile> libraryMicrophones;
    if (!args.manifest.empty()) {
        progress.update("Validating library manifest", pathToUtf8(args.manifest.filename()),
            "Checking schema, source paths, note/event assignments, and source hashes.",
            0, 0, 0, 0, -1, -1);
        LibraryManifestError manifestError;
        if (!loadLibraryManifest(args.input, args.manifest,
                                 libraryManifest, manifestError)) {
            const std::string message = "Library manifest validation failed: " +
                manifestError.message;
            progress.update("Measurement failed", pathToUtf8(args.manifest),
                message, 0, 0, 0, 1, -1, -1, true, true);
            std::cerr << message << '\n';
            return 2;
        }
        for (const auto& recording : libraryManifest.recordings)
            auditSourceFiles.push_back(recording.sourcePath);

        for (const auto& recording : libraryManifest.recordings) {
            if (recording.kind != LibraryRecordingKind::Note ||
                recording.microphoneId != libraryManifest.referenceMicrophone)
                continue;
            AudioProfile profile;
            profile.sourcePath = recording.sourcePath;
            profile.relativePath = recording.relativePath;
            profile.midi = recording.midi;
            profile.velocity = recording.velocity;
            profiles.push_back(std::move(profile));
        }
        if (profiles.empty()) {
            const std::string message =
                "The reference microphone has no note recordings to measure.";
            progress.update("Measurement failed", pathToUtf8(args.manifest),
                message, 0, 0, 0, 1, -1, -1, true, true);
            std::cerr << message << '\n';
            return 2;
        }

        using EventIdentity = std::tuple<std::uint32_t, int, int>;
        std::map<EventIdentity, std::uint32_t> eventVariants;
        for (const auto& recording : libraryManifest.recordings) {
            if (recording.kind != LibraryRecordingKind::Event ||
                recording.microphoneId != libraryManifest.referenceMicrophone)
                continue;
            if (cancellation.cancelled()) {
                progress.update("Measurement cancelled", recording.relativePath,
                    "Event analysis was cancelled before the preset was written.",
                    0, static_cast<int>(profiles.size()), 0, 0,
                    recording.midi, recording.velocity, true, false, true);
                return 5;
            }
            progress.update("Analyzing acoustic event", recording.relativePath,
                "Measuring transient envelope, spectral bands, resonances, and stereo pan.",
                0, static_cast<int>(profiles.size()), 0, 0,
                recording.midi, recording.velocity);
            AudioFileError audioError;
            auto reader = AudioFileReader::open(recording.sourcePath, audioError);
            if (!reader) {
                const std::string message =
                    recording.relativePath + ": " + audioError.message;
                progress.update("Measurement failed", recording.relativePath,
                    message, 0, static_cast<int>(profiles.size()), 0, 1,
                    recording.midi, recording.velocity, true, true);
                std::cerr << message << '\n';
                return 2;
            }
            fmvst::AcousticEventModel model;
            AcousticAnalysisError analysisError;
            if (!analyzeAcousticEvent(
                    *reader, model, analysisError, &cancel,
                    [&progress, &recording, &profiles](const AcousticAnalysisProgress& update) {
                        progress.update(update.stage, recording.relativePath,
                            "Analyzing mechanical/acoustic event.",
                            0, static_cast<int>(profiles.size()), 0, 0,
                            recording.midi, recording.velocity);
                    })) {
                const bool wasCancelled = cancellation.cancelled() ||
                    analysisError.code == "cancelled";
                const std::string message =
                    recording.relativePath + ": " + analysisError.message;
                progress.update(wasCancelled ? "Measurement cancelled" : "Measurement failed",
                    recording.relativePath, message, 0,
                    static_cast<int>(profiles.size()), 0,
                    wasCancelled ? 0 : 1, recording.midi, recording.velocity,
                    true, !wasCancelled, wasCancelled);
                if (!wasCancelled)
                    std::cerr << message << '\n';
                return wasCancelled ? 5 : 2;
            }
            const EventIdentity identity(
                recording.eventId, recording.midi, recording.velocity);
            const std::uint32_t variant = eventVariants[identity]++;
            if (variant > 65535u) {
                const std::string message =
                    "Too many takes for one acoustic event identity: " +
                    recording.relativePath;
                progress.update("Measurement failed", recording.relativePath,
                    message, 0, static_cast<int>(profiles.size()), 0, 1,
                    recording.midi, recording.velocity, true, true);
                std::cerr << message << '\n';
                return 2;
            }
            fmvst::AcousticEventRecord event;
            event.eventId = recording.eventId;
            event.midi = static_cast<std::uint32_t>(recording.midi);
            event.velocity = static_cast<std::uint32_t>(recording.velocity);
            event.variant = variant;
            event.model = model;
            libraryEvents.push_back(std::move(event));
        }

        // Match note/event takes across microphones by their physical capture
        // identity. Only a capture containing the declared reference mic can
        // contribute to a relative transfer measurement.
        using CaptureIdentity = std::tuple<int, std::uint32_t, int, int, std::string>;
        std::map<CaptureIdentity,
                 std::map<std::string, const LibraryRecording*>> captures;
        for (const auto& recording : libraryManifest.recordings) {
            const int kind = recording.kind == LibraryRecordingKind::Note ? 0 : 1;
            captures[CaptureIdentity(kind, recording.eventId, recording.midi,
                                     recording.velocity, recording.takeId)]
                [recording.microphoneId] = &recording;
        }
        std::map<std::string, std::vector<fmvst::MicrophoneTransferModel>> transfers;
        for (const auto& capture : captures) {
            const auto reference = capture.second.find(
                libraryManifest.referenceMicrophone);
            if (reference == capture.second.end()) {
                const auto unpaired = std::find_if(
                    capture.second.begin(), capture.second.end(),
                    [&libraryManifest](const auto& item) {
                        return item.first != libraryManifest.referenceMicrophone;
                    });
                if (unpaired != capture.second.end()) {
                    const std::string message =
                        "Microphone capture has no matching reference recording for take '" +
                        unpaired->second->takeId + "' (" +
                        unpaired->second->relativePath + ").";
                    progress.update("Measurement failed",
                        unpaired->second->relativePath, message, 0,
                        static_cast<int>(profiles.size()), 0, 1,
                        unpaired->second->midi, unpaired->second->velocity,
                        true, true);
                    std::cerr << message << '\n';
                    return 2;
                }
                continue;
            }
            for (const auto& microphoneCapture : capture.second) {
                if (microphoneCapture.first == libraryManifest.referenceMicrophone)
                    continue;
                if (cancellation.cancelled()) {
                    progress.update("Measurement cancelled", "",
                        "Microphone transfer analysis was cancelled.",
                        0, static_cast<int>(profiles.size()), 0, 0,
                        -1, -1, true, false, true);
                    return 5;
                }
                const auto& referenceRecording = *reference->second;
                const auto& targetRecording = *microphoneCapture.second;
                AudioFileError referenceOpenError, targetOpenError;
                auto referenceReader = AudioFileReader::open(
                    referenceRecording.sourcePath, referenceOpenError);
                if (!referenceReader) {
                    const std::string message =
                        referenceRecording.relativePath + ": " + referenceOpenError.message;
                    progress.update("Measurement failed", referenceRecording.relativePath,
                        message, 0, static_cast<int>(profiles.size()), 0, 1,
                        -1, -1, true, true);
                    std::cerr << message << '\n';
                    return 2;
                }
                auto targetReader = AudioFileReader::open(
                    targetRecording.sourcePath, targetOpenError);
                if (!targetReader) {
                    const std::string message =
                        targetRecording.relativePath + ": " + targetOpenError.message;
                    progress.update("Measurement failed", targetRecording.relativePath,
                        message, 0, static_cast<int>(profiles.size()), 0, 1,
                        -1, -1, true, true);
                    std::cerr << message << '\n';
                    return 2;
                }
                fmvst::MicrophoneTransferModel transfer;
                AcousticAnalysisError transferError;
                if (!compareMicrophoneCaptures(
                        *referenceReader, *targetReader, transfer, transferError,
                        &cancel)) {
                    const bool wasCancelled = cancellation.cancelled() ||
                        transferError.code == "cancelled";
                    const std::string message =
                        targetRecording.relativePath + ": " + transferError.message;
                    progress.update(wasCancelled ? "Measurement cancelled" : "Measurement failed",
                        targetRecording.relativePath, message, 0,
                        static_cast<int>(profiles.size()), 0,
                        wasCancelled ? 0 : 1, -1, -1, true, !wasCancelled, wasCancelled);
                    if (!wasCancelled)
                        std::cerr << message << '\n';
                    return wasCancelled ? 5 : 2;
                }
                transfers[microphoneCapture.first].push_back(transfer);
            }
        }

        const auto medianValue = [](std::vector<double> values) {
            if (values.empty())
                return 0.0;
            std::sort(values.begin(), values.end());
            const std::size_t middle = values.size() / 2;
            return values.size() & 1u
                ? values[middle]
                : 0.5 * (values[middle - 1] + values[middle]);
        };
        for (const auto& source : libraryManifest.microphones) {
            if (!source.reference &&
                (transfers.find(source.id) == transfers.end() ||
                 transfers[source.id].empty())) {
                const std::string message =
                    "No matched reference-microphone captures were available for microphone '" +
                    source.id + "'.";
                progress.update("Measurement failed", pathToUtf8(args.manifest),
                    message, 0, static_cast<int>(profiles.size()), 0, 1,
                    -1, -1, true, true);
                std::cerr << message << '\n';
                return 2;
            }
            fmvst::AcousticMicrophoneProfile microphone;
            microphone.id = source.id;
            microphone.type = source.type;
            microphone.model = source.model;
            microphone.directivity = source.directivity;
            microphone.position = source.position;
            microphone.distanceM = static_cast<float>(source.distanceM);
            microphone.azimuthDeg = static_cast<float>(source.azimuthDeg);
            microphone.elevationDeg = static_cast<float>(source.elevationDeg);
            microphone.reference = source.reference;
            if (!source.reference) {
                const auto found = transfers.find(source.id);
                if (found != transfers.end() && !found->second.empty()) {
                    const auto& takes = found->second;
                    std::vector<double> gains, delays;
                    for (const auto& take : takes) {
                        gains.push_back(take.relativeGainDb);
                        delays.push_back(take.relativeDelayMs);
                    }
                    microphone.transfer.relativeGainDb =
                        static_cast<float>(medianValue(std::move(gains)));
                    microphone.transfer.relativeDelayMs =
                        static_cast<float>(medianValue(std::move(delays)));
                    int bandCount = fmvst::kAcousticBands;
                    for (const auto& take : takes)
                        bandCount = std::min(bandCount, take.bandCount);
                    microphone.transfer.bandCount = bandCount;
                    for (int band = 0; band < bandCount; ++band) {
                        std::vector<double> centers, gainsForBand;
                        for (const auto& take : takes) {
                            centers.push_back(take.bandCenterHz[band]);
                            gainsForBand.push_back(take.bandGainDb[band]);
                        }
                        microphone.transfer.bandCenterHz[band] =
                            static_cast<float>(medianValue(std::move(centers)));
                        microphone.transfer.bandGainDb[band] =
                            static_cast<float>(medianValue(std::move(gainsForBand)));
                    }
                }
            }
            libraryMicrophones.push_back(std::move(microphone));
        }

        progress.update("Library manifest validated", pathToUtf8(args.manifest),
            "Measured " + std::to_string(profiles.size()) +
                " reference-microphone note recordings, " +
                std::to_string(libraryEvents.size()) + " acoustic events, and " +
                std::to_string(libraryMicrophones.size()) + " microphone profiles.",
            0, static_cast<int>(profiles.size()), 0, 0, -1, -1);
    } else if (!args.kontaktMap.empty()) {
        const auto nonce = Clock::now().time_since_epoch().count();
        const auto temporaryPath = std::filesystem::temp_directory_path() /
            (L"pure-piano-native-kontakt-" + std::to_wstring(nonce));
        kontaktTemporary = std::make_unique<ScopedDirectory>(temporaryPath);
        if (!kontaktTemporary->valid()) {
            const std::string message =
                "Could not create temporary Kontakt analysis folder: " +
                pathToUtf8(temporaryPath);
            progress.update("Measurement failed", "", message,
                0, 0, 0, 1, -1, -1, true, true);
            std::cerr << message << '\n';
            return 2;
        }
        kontaktOptions.mapPath = args.kontaktMap;
        kontaktOptions.sampleRoot = args.input;
        kontaktOptions.temporaryRoot = kontaktTemporary->path();
        kontaktMapped = prepareKontaktProfiles(
            kontaktOptions,
            [&progress](const KontaktMapProgress& update) {
                progress.update(update.stage, update.currentFile,
                    "Rendering KSP-exported Kontakt key/velocity zones.",
                    static_cast<int>(update.completedProfiles),
                    static_cast<int>(update.totalProfiles),
                    0, 0, -1, -1);
            }, &cancel);
        if (!kontaktMapped.success) {
            const bool wasCancelled = cancellation.cancelled();
            std::string message = wasCancelled
                ? "Kontakt zone mapping was cancelled."
                : "Kontakt zone mapping failed.";
            if (!kontaktMapped.errors.empty())
                message += " " + kontaktMapped.errors.front();
            progress.update(wasCancelled ? "Measurement cancelled" : "Measurement failed",
                "", message, 0, static_cast<int>(kontaktMapped.profiles.size()),
                0, static_cast<int>(kontaktMapped.errors.size()), -1, -1,
                true, !wasCancelled, wasCancelled);
            if (!wasCancelled)
                std::cerr << message << '\n';
            return wasCancelled ? 5 : 2;
        }
        profiles = kontaktMapped.profiles;
        for (const auto& zone : kontaktMapped.zones)
            auditSourceFiles.push_back(zone.resolvedSample);
    } else if (!args.sfzMap.empty()) {
        const auto nonce = Clock::now().time_since_epoch().count();
        const auto temporaryPath = std::filesystem::temp_directory_path() /
            (L"pure-piano-native-sfz-" + std::to_wstring(nonce));
        sfzTemporary = std::make_unique<ScopedDirectory>(temporaryPath);
        if (!sfzTemporary->valid()) {
            const std::string message =
                "Could not create temporary SFZ sample directory: " +
                pathToUtf8(temporaryPath);
            progress.update("Measurement failed", "", message,
                0, 0, 0, 1, -1, -1, true, true);
            std::cerr << message << '\n';
            return 2;
        }

        SfzMapOptions sfzOptions;
        sfzOptions.sfzPath = args.sfzMap;
        sfzOptions.sampleRoot = args.input;
        sfzOptions.temporaryRoot = sfzTemporary->path();
        const auto mapped = prepareSfzProfiles(
            sfzOptions,
            [&progress](const SfzMapProgress& update) {
                progress.update(update.stage, update.currentFile,
                    "Rendering lossless pitch/key/velocity-mapped sample.",
                    static_cast<int>(update.completedProfiles),
                    static_cast<int>(update.totalProfiles),
                    0, 0, -1, -1);
            }, &cancel);
        if (!mapped.success) {
            const bool wasCancelled = cancellation.cancelled();
            std::string message = wasCancelled
                ? "SFZ mapping/rendering was cancelled."
                : "SFZ mapping failed.";
            if (!mapped.errors.empty())
                message += " " + mapped.errors.front();
            progress.update(wasCancelled ? "Measurement cancelled" : "Measurement failed",
                "", message, 0, static_cast<int>(mapped.profiles.size()),
                0, static_cast<int>(mapped.errors.size()), -1, -1,
                true, !wasCancelled, wasCancelled);
            if (!wasCancelled)
                std::cerr << message << '\n';
            return wasCancelled ? 5 : 2;
        }
        profiles = mapped.profiles;
        for (const auto& region : mapped.regions)
            auditSourceFiles.push_back(region.sample);
    } else {
        ProfileScanOptions scanOptions;
        scanOptions.inputFolder = args.input;
        if (!args.mappingCsv.empty())
            scanOptions.mappingCsv = args.mappingCsv;
        const auto scan = discoverAudioProfiles(
            scanOptions,
            [&progress](const ProfileScanProgress& update) {
                progress.update(update.stage, update.currentFile, "",
                    static_cast<int>(update.completedFiles),
                    static_cast<int>(update.totalFiles),
                    static_cast<int>(update.mappedProfiles),
                    static_cast<int>(update.failedFiles), -1, -1);
            }, &cancel);

        if (!scan.success) {
            const bool wasCancelled = scan.cancelled || cancellation.cancelled();
            std::string message = wasCancelled
                ? "Profile discovery was cancelled."
                : "Profile discovery failed.";
            if (!scan.errors.empty())
                message += " " + scan.errors.front();
            progress.update(wasCancelled ? "Measurement cancelled" : "Measurement failed",
                "", message, 0, static_cast<int>(scan.profiles.size()), 0,
                static_cast<int>(scan.errors.size()), -1, -1,
                true, !wasCancelled, wasCancelled);
            if (!wasCancelled)
                std::cerr << message << '\n';
            return wasCancelled ? 5 : 2;
        }
        profiles = scan.profiles;
    }
    if (auditSourceFiles.empty()) {
        for (const auto& profile : profiles)
            auditSourceFiles.push_back(profile.sourcePath);
    }
    std::sort(auditSourceFiles.begin(), auditSourceFiles.end());
    auditSourceFiles.erase(
        std::unique(auditSourceFiles.begin(), auditSourceFiles.end()),
        auditSourceFiles.end());

    const int total = static_cast<int>(profiles.size());
    int completed = 0;
    int successes = 0;
    int failures = 0;
    std::vector<StableNoteAnalysis> measurements;
    measurements.reserve(profiles.size());
    std::vector<std::string> errors;

    bool wasCancelled = false;
    for (const auto& profile : profiles) {
        if (cancellation.cancelled()) {
            wasCancelled = true;
            break;
        }
        ++completed;
        const std::string currentFile = profile.relativePath;
        progress.update("Opening audio recording", currentFile,
            "Validating audio header and lossless sample encoding.",
            completed - 1, total, successes, failures,
            profile.midi, profile.velocity);

        AudioFileError audioError;
        auto reader = AudioFileReader::open(profile.sourcePath, audioError);
        if (!reader) {
            ++failures;
            if (errors.size() < 20)
                errors.push_back(currentFile + ": " + audioError.message);
            progress.update("Audio input failed", currentFile, audioError.message,
                completed, total, successes, failures,
                profile.midi, profile.velocity);
            continue;
        }

        StableNoteAnalysis measurement;
        NoteAnalysisError noteError;
        const bool measured = analyzeStablePianoNote(
            *reader, profile.midi, profile.velocity,
            measurement, noteError, &cancel,
            [&progress, &currentFile, &profile, completed, total,
             successes, failures](const NoteAnalysisProgress& update) {
                progress.update(update.stage, currentFile,
                    update.detail, completed - 1, total,
                    successes, failures, profile.midi, profile.velocity);
            });
        if (!measured) {
            if (noteError.code == "cancelled" || cancellation.cancelled()) {
                wasCancelled = true;
                break;
            }
            ++failures;
            if (errors.size() < 20)
                errors.push_back(currentFile + ": " + noteError.message);
            progress.update("Note analysis failed", currentFile, noteError.message,
                completed, total, successes, failures,
                profile.midi, profile.velocity);
            continue;
        }

        measurements.push_back(std::move(measurement));
        ++successes;
        const std::string measurementSource =
            !args.kontaktMap.empty() ? " from a KSP Kontakt zone." :
            (!args.sfzMap.empty() ? " from an SFZ-mapped sample." : ".");
        progress.update("Note analysis complete", currentFile,
            "Stable pitch, partial trajectories and residual-noise bands measured" +
            measurementSource,
            completed, total, successes, failures,
            profile.midi, profile.velocity);
    }

    if (wasCancelled || cancellation.cancelled()) {
        progress.update("Measurement cancelled", "",
            "The current measurement was cancelled. No preset was written or replaced.",
            completed, total, successes, failures, -1, -1,
            true, false, true);
        return 5;
    }

    if (failures != 0 || successes != total) {
        std::ostringstream message;
        message << "Native measurement stopped: " << successes
                << " of " << total << " profiles passed. ";
        for (std::size_t i = 0; i < errors.size(); ++i) {
            if (i != 0)
                message << " | ";
            message << errors[i];
        }
        progress.update("Measurement failed", "", message.str(),
            completed, total, successes, failures,
            -1, -1, true, true);
        std::cerr << message.str() << '\n';
        return 3;
    }

    if (!args.manifest.empty()) {
        std::map<std::pair<int, int>, std::vector<StableNoteAnalysis>> noteTakeGroups;
        for (auto& measurement : measurements) {
            noteTakeGroups[{measurement.midi, measurement.velocity}].push_back(
                std::move(measurement));
        }
        std::vector<StableNoteAnalysis> aggregatedProfiles;
        aggregatedProfiles.reserve(noteTakeGroups.size());
        for (auto& group : noteTakeGroups) {
            StableNoteAnalysis aggregated;
            NoteAnalysisError aggregationError;
            if (!aggregateNoteTakes(group.second, aggregated, aggregationError)) {
                const std::string message =
                    "Could not aggregate note takes for MIDI " +
                    std::to_string(group.first.first) + ", velocity " +
                    std::to_string(group.first.second) + ": " +
                    aggregationError.message;
                progress.update("Measurement failed", pathToUtf8(args.manifest),
                    message, completed, total, successes, failures + 1,
                    group.first.first, group.first.second, true, true);
                std::cerr << message << '\n';
                return 3;
            }
            aggregatedProfiles.push_back(std::move(aggregated));
        }
        measurements = std::move(aggregatedProfiles);
        progress.update("Note takes aggregated", pathToUtf8(args.manifest),
            "Collapsed " + std::to_string(successes) + " note captures into " +
                std::to_string(measurements.size()) + " MIDI/velocity profiles.",
            completed, total, successes, failures, -1, -1);
    }

    PresetWriteOptions presetOptions;
    presetOptions.outputPath = args.output;
    presetOptions.presetName = args.presetName;
    presetOptions.preserveFactoryBodyModes = false;
    presetOptions.detailedAnalysis = args.detailedAudit;
    presetOptions.inputFolderName = pathToUtf8(args.input.filename());
    if (!args.manifest.empty())
        presetOptions.mappingFile = pathToUtf8(args.manifest.filename());
    else if (!args.mappingCsv.empty())
        presetOptions.mappingFile = pathToUtf8(args.mappingCsv.filename());
    else if (!args.sfzMap.empty())
        presetOptions.mappingFile = pathToUtf8(args.sfzMap.filename());
    else if (!args.kontaktMap.empty())
        presetOptions.mappingFile = pathToUtf8(args.kontaktMap.filename());
    presetOptions.elapsedSeconds =
        std::chrono::duration<double>(Clock::now() - measurementStarted).count();
    presetOptions.sourceFiles = auditSourceFiles;
    presetOptions.acousticEvents = libraryEvents;
    presetOptions.microphones = libraryMicrophones;
    PresetWriteReport report;
    PresetWriteError presetError;
    progress.update("Saving measured preset", "",
        "Aggregating body modes and writing the compatible measured preset.",
        completed, total, successes, failures, -1, -1);
    if (!writeMeasuredPreset(measurements, presetOptions,
                             report, presetError)) {
        progress.update("Preset save failed", "", presetError.message,
            completed, total, successes, failures,
            -1, -1, true, true);
        std::cerr << presetError.message << '\n';
        return 4;
    }

    if (!args.kontaktMap.empty()) {
        std::string kontaktBankError;
        if (!writeKontaktPlaybackBank(
                kontaktMapped, args.output, kontaktOptions, kontaktBankError)) {
            progress.update("Kontakt playback bank save failed", "",
                kontaktBankError, completed, total, successes, failures,
                -1, -1, true, true);
            std::cerr << kontaktBankError << '\n';
            return 4;
        }
    }

    std::ostringstream done;
    done << "Saved " << report.profileCount << " measured profiles across "
         << report.keyCount << " keys (" << report.bytesWritten
         << " bytes, FMVSTP" << report.formatVersion
         << "). No source PCM audio was copied into the preset.";
    done << " JSON audit report: " << pathToUtf8(report.auditPath)
         << " (SHA-256 " << report.sha256 << ").";
    if (!args.kontaktMap.empty())
        done << " An authorized Kontakt playback bank was also written.";
    progress.update("Measurement complete", pathToUtf8(args.output), done.str(),
        total, total, successes, failures, -1, -1, true, false);
    std::cout << done.str() << '\n';
    return 0;
}

} // namespace

#if defined(_WIN32)
int wmain(int argc, wchar_t** argv) {
    Arguments args;
    if (!parseArguments(argc, argv, args)) {
        printUsage();
        return 64;
    }
    return runMeasurement(args);
}
#else
int main(int argc, char** argv) {
    Arguments args;
    if (!parseArguments(argc, argv, args)) {
        printUsage();
        return 64;
    }
    return runMeasurement(args);
}
#endif
