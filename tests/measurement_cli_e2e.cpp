#include "src/engine/PresetFile.h"
#include "src/engine/KontaktPlayback.h"
#include "src/measurement/Sha256.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <sstream>
#include <string>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace {

constexpr double kPi = 3.1415926535897932384626433832795;

void writeLe16(std::ostream& stream, std::uint16_t value) {
    const unsigned char bytes[2] = {
        static_cast<unsigned char>(value & 0xffu),
        static_cast<unsigned char>((value >> 8) & 0xffu)
    };
    stream.write(reinterpret_cast<const char*>(bytes), sizeof(bytes));
}

void writeLe32(std::ostream& stream, std::uint32_t value) {
    const unsigned char bytes[4] = {
        static_cast<unsigned char>(value & 0xffu),
        static_cast<unsigned char>((value >> 8) & 0xffu),
        static_cast<unsigned char>((value >> 16) & 0xffu),
        static_cast<unsigned char>((value >> 24) & 0xffu)
    };
    stream.write(reinterpret_cast<const char*>(bytes), sizeof(bytes));
}

bool writeToneFixture(const std::filesystem::path& path) {
    constexpr std::uint32_t sampleRate = 48000;
    constexpr std::uint32_t frames = sampleRate * 2;
    constexpr std::uint16_t channels = 1;
    constexpr std::uint16_t bits = 16;
    constexpr std::uint16_t blockAlign = channels * bits / 8;
    constexpr std::uint32_t bytes = frames * blockAlign;

    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    if (!stream)
        return false;
    stream.write("RIFF", 4);
    writeLe32(stream, 36u + bytes);
    stream.write("WAVE", 4);
    stream.write("fmt ", 4);
    writeLe32(stream, 16);
    writeLe16(stream, 1);
    writeLe16(stream, channels);
    writeLe32(stream, sampleRate);
    writeLe32(stream, sampleRate * blockAlign);
    writeLe16(stream, blockAlign);
    writeLe16(stream, bits);
    stream.write("data", 4);
    writeLe32(stream, bytes);

    for (std::uint32_t frame = 0; frame < frames; ++frame) {
        const double time = static_cast<double>(frame) / sampleRate;
        const double attack = std::min(1.0, time / 0.015);
        const double decay = std::exp(-std::max(0.0, time - 0.03) / 4.0);
        const double envelope = attack * decay;
        const double sample = 0.55 * envelope *
            (std::sin(2.0 * kPi * 440.0 * time) +
             0.12 * std::sin(2.0 * kPi * 880.0 * time));
        const auto pcm = static_cast<std::int16_t>(
            std::lround(std::clamp(sample, -0.999, 0.999) * 32767.0));
        writeLe16(stream, static_cast<std::uint16_t>(pcm));
    }
    return stream.good();
}

bool writeEventFixture(const std::filesystem::path& path,
                       double amplitudeScale, double delaySeconds) {
    constexpr std::uint32_t sampleRate = 48000;
    constexpr std::uint32_t frames = sampleRate * 2;
    constexpr std::uint16_t channels = 2;
    constexpr std::uint16_t bits = 16;
    constexpr std::uint16_t blockAlign = channels * bits / 8;
    constexpr std::uint32_t bytes = frames * blockAlign;
    std::filesystem::create_directories(path.parent_path());
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    if (!stream)
        return false;
    stream.write("RIFF", 4);
    writeLe32(stream, 36u + bytes);
    stream.write("WAVE", 4);
    stream.write("fmt ", 4);
    writeLe32(stream, 16);
    writeLe16(stream, 1);
    writeLe16(stream, channels);
    writeLe32(stream, sampleRate);
    writeLe32(stream, sampleRate * blockAlign);
    writeLe16(stream, blockAlign);
    writeLe16(stream, bits);
    stream.write("data", 4);
    writeLe32(stream, bytes);

    for (std::uint32_t frame = 0; frame < frames; ++frame) {
        const double time = static_cast<double>(frame) / sampleRate;
        const double local = time - 0.050 - delaySeconds;
        double sample = 0.0;
        if (local >= 0.0) {
            const double attack = std::min(1.0, local / 0.003);
            const double decay = std::exp(-local / 0.55);
            const double envelope = attack * decay;
            sample = amplitudeScale * envelope *
                (0.45 * std::sin(2.0 * kPi * 880.0 * local) +
                 0.18 * std::sin(2.0 * kPi * 2380.0 * local) +
                 0.06 * std::sin(2.0 * kPi * 5100.0 * local));
        }
        const auto left = static_cast<std::int16_t>(std::lround(
            std::clamp(sample * 0.8, -0.98, 0.98) * 32767.0));
        const auto right = static_cast<std::int16_t>(std::lround(
            std::clamp(sample, -0.98, 0.98) * 32767.0));
        writeLe16(stream, static_cast<std::uint16_t>(left));
        writeLe16(stream, static_cast<std::uint16_t>(right));
    }
    return stream.good();
}

std::wstring quoteArgument(const std::wstring& value) {
    std::wstring result = L"\"";
    std::size_t slashes = 0;
    for (wchar_t ch : value) {
        if (ch == L'\\') {
            ++slashes;
        } else if (ch == L'"') {
            result.append(slashes * 2 + 1, L'\\');
            result.push_back(L'"');
            slashes = 0;
        } else {
            result.append(slashes, L'\\');
            slashes = 0;
            result.push_back(ch);
        }
    }
    result.append(slashes * 2, L'\\');
    result.push_back(L'"');
    return result;
}

bool runWorker(const std::filesystem::path& executable,
               const std::filesystem::path& input,
               const std::filesystem::path& output,
               const std::filesystem::path& progress,
               std::string& failure,
               const std::filesystem::path& sfzMap = {},
               const std::filesystem::path& kontaktMap = {},
               DWORD expectedExitCode = 0,
               const std::filesystem::path& manifestPath = {}) {
    std::wstring command = quoteArgument(executable.wstring());
    command += L" --input " + quoteArgument(input.wstring());
    command += L" --output " + quoteArgument(output.wstring());
    command += L" --name " + quoteArgument(L"Native CLI Integration");
    command += L" --progress " + quoteArgument(progress.wstring());
    if (!sfzMap.empty())
        command += L" --sfz-map " + quoteArgument(sfzMap.wstring());
    if (!kontaktMap.empty())
        command += L" --kontakt-map " + quoteArgument(kontaktMap.wstring());
    if (!manifestPath.empty())
        command += L" --manifest " + quoteArgument(manifestPath.wstring());
    std::vector<wchar_t> mutableCommand(command.begin(), command.end());
    mutableCommand.push_back(L'\0');

    STARTUPINFOW startup {};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process {};
    if (!CreateProcessW(executable.c_str(), mutableCommand.data(),
                        nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                        nullptr, nullptr, &startup, &process)) {
        failure = "CreateProcessW failed with Windows error " +
            std::to_string(GetLastError());
        return false;
    }

    const DWORD wait = WaitForSingleObject(process.hProcess, 120000);
    DWORD exitCode = 0xffffffffu;
    if (wait == WAIT_OBJECT_0) {
        if (!GetExitCodeProcess(process.hProcess, &exitCode))
            failure = "GetExitCodeProcess failed";
    } else if (wait == WAIT_TIMEOUT) {
        TerminateProcess(process.hProcess, 124);
        failure = "Native measurement CLI exceeded the 120-second test timeout";
    } else {
        failure = "WaitForSingleObject failed with Windows error " +
            std::to_string(GetLastError());
    }
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    if (!failure.empty())
        return false;
    if (exitCode != expectedExitCode) {
        failure = "Native measurement CLI exited with code " +
            std::to_string(exitCode) + "; expected " +
            std::to_string(expectedExitCode);
        return false;
    }
    return true;
}

int fail(const std::string& message) {
    std::cerr << "native measurement CLI e2e failed: " << message << '\n';
    return 1;
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc != 2)
        return fail("expected the native measurement CLI executable path");

    const std::filesystem::path worker = argv[1];
    const auto root = std::filesystem::temp_directory_path() /
        L"pure-piano-native-cli-e2e";
    const auto input = root / L"Input Library";
    const auto output = root / L"Output Preset" / L"Native CLI.fmpreset";
    const auto progress = root / L"Output Preset" / L"Native CLI.progress.json";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(input, ec);
    if (ec)
        return fail("could not create test input folder: " + ec.message());
    if (!writeToneFixture(input / L"A4_vel80.wav"))
        return fail("could not create 440 Hz A4 fixture");

    std::string workerError;
    if (!runWorker(worker, input, output, progress, workerError))
        return fail(workerError);

    if (!std::filesystem::exists(output) ||
        std::filesystem::file_size(output) < 1024)
        return fail("native CLI did not create a non-empty measured preset");
    auto auditPath = output;
    auditPath += ".json";
    if (!std::filesystem::exists(auditPath) ||
        std::filesystem::file_size(auditPath) < 256)
        return fail("native CLI did not create a JSON audit sidecar");
    std::ifstream auditStream(auditPath, std::ios::binary);
    std::string auditJson;
    auditJson.assign(std::istreambuf_iterator<char>{auditStream},
                     std::istreambuf_iterator<char>{});
    for (const std::string& token : {
            "\"format\": \"PURE PIANO measured tone preset\"",
            "\"preset_file\": \"Native CLI.fmpreset\"",
            "\"preset_bytes\":",
            "\"sha256\":",
            "\"source_sha256\":",
            "\"source_files\":",
            "\"A4_vel80.wav\"",
            "\"dc_offset\":",
            "\"dc_offset_to_rms\":",
            "\"spectral_centroid_hz\":",
            "\"spectral_flatness\":",
            "\"mid_side_cancellation_db\":",
            "\"key_coverage_count\": 1",
            "\"contains_pcm_audio\": false"}) {
        if (auditJson.find(token) == std::string::npos)
            return fail("native CLI audit sidecar is missing: " + token);
    }
    std::string expectedPresetHash, hashError;
    std::string expectedSourceHash;
    if (!fmvst::measurement::sha256File(output, expectedPresetHash, hashError) ||
        !fmvst::measurement::sha256File(input / L"A4_vel80.wav",
                                       expectedSourceHash, hashError))
        return fail("could not calculate E2E SHA-256 expectations: " + hashError);
    if (auditJson.find("\"sha256\": \"" + expectedPresetHash + "\"") ==
            std::string::npos ||
        auditJson.find("\"A4_vel80.wav\": \"" + expectedSourceHash + "\"") ==
            std::string::npos)
        return fail("native CLI audit report SHA-256 values do not match source files");
    if (!std::filesystem::exists(progress))
        return fail("native CLI did not publish the progress JSON");
    std::ifstream progressStream(progress, std::ios::binary);
    std::string snapshot;
    snapshot.assign(std::istreambuf_iterator<char>{progressStream},
                    std::istreambuf_iterator<char>{});
    for (const std::string& token : {
            "\"stage\": \"Measurement complete\"",
            "\"completed\": 1",
            "\"total\": 1",
            "\"successes\": 1",
            "\"failures\": 0",
            "\"cancelled\": false"}) {
        if (snapshot.find(token) == std::string::npos)
            return fail("final progress JSON is missing: " + token);
    }

    std::ifstream presetStream(output, std::ios::binary);
    std::vector<char> bytes;
    bytes.assign(std::istreambuf_iterator<char>{presetStream},
                 std::istreambuf_iterator<char>{});
    std::string loaderError;
    if (bytes.empty() ||
        !fmvst::detail::RuntimePresetStore::loadBytes(
            bytes.data(), bytes.size(), &loaderError))
        return fail("runtime loader rejected native CLI output: " + loaderError);


    // A paired-microphone manifest exercises note analysis, acoustic-event
    // extraction, microphone transfer measurement, V4 serialization and runtime loading.
    const auto eventClose = input / L"events" / L"pedal_close.wav";
    const auto eventRoom = input / L"events" / L"pedal_room.wav";
    if (!writeEventFixture(eventClose, 0.45, 0.0) ||
        !writeEventFixture(eventRoom, 0.45 * 1.5, 0.005))
        return fail("could not create paired acoustic-event fixtures");
    const auto secondNoteTake = input / L"A4_vel80_take02.wav";
    if (!writeToneFixture(secondNoteTake))
        return fail("could not create the second same-key/velocity note take");

    const auto manifestPath = input / L"library-manifest.json";
    {
        std::ofstream manifestStream(manifestPath, std::ios::binary | std::ios::trunc);
        manifestStream << R"json({
  "schema_version": 1,
  "reference_microphone": "close",
  "microphones": [
    {
      "id": "close",
      "type": "condenser",
      "model": "E2E close mic",
      "directivity": "cardioid",
      "position": "under lid",
      "distance_m": 0.3,
      "azimuth_deg": 10.0,
      "elevation_deg": 18.0
    },
    {
      "id": "room",
      "type": "omnidirectional",
      "model": "E2E room mic",
      "directivity": "omnidirectional",
      "position": "room",
      "distance_m": 2.5,
      "azimuth_deg": 0.0,
      "elevation_deg": 0.0
    }
  ],
  "recordings": [
    {
      "file": "A4_vel80.wav",
      "kind": "note",
      "midi": 69,
      "velocity": 80,
      "microphone_id": "close",
      "take_id": "A4_TAKE01"
    },
    {
      "file": "A4_vel80_take02.wav",
      "kind": "note",
      "midi": 69,
      "velocity": 80,
      "microphone_id": "close",
      "take_id": "A4_TAKE02"
    },
    {
      "file": "events/pedal_close.wav",
      "kind": "event",
      "event_type": "pedal_sustain_down",
      "midi": 0,
      "velocity": 0,
      "microphone_id": "close",
      "take_id": "PEDAL_TAKE01"
    },
    {
      "file": "events/pedal_room.wav",
      "kind": "event",
      "event_type": "pedal_sustain_down",
      "midi": 0,
      "velocity": 0,
      "microphone_id": "room",
      "take_id": "PEDAL_TAKE01"
    }
  ]
})json";
        if (!manifestStream.good())
            return fail("could not write paired note/event library manifest fixture");
    }
    const auto manifestOutput =
        root / L"Output Preset" / L"Native Manifest.fmpreset";
    const auto manifestProgress =
        root / L"Output Preset" / L"Native Manifest.progress.json";
    workerError.clear();
    if (!runWorker(worker, input, manifestOutput, manifestProgress,
                   workerError, {}, {}, 0, manifestPath))
        return fail("native paired-microphone manifest CLI invocation failed: " + workerError);

    auto manifestAuditPath = manifestOutput;
    manifestAuditPath += ".json";
    std::ifstream manifestAuditStream(manifestAuditPath, std::ios::binary);
    std::string manifestAudit;
    manifestAudit.assign(std::istreambuf_iterator<char>{manifestAuditStream},
                         std::istreambuf_iterator<char>{});
    if (manifestAudit.find(R"("format_version": 4)") == std::string::npos ||
        manifestAudit.find(R"("acoustic_event_count": 1)") == std::string::npos ||
        manifestAudit.find(R"("microphone_profile_count": 2)") == std::string::npos ||
        manifestAudit.find(R"("source_audio_profiles": 1)") == std::string::npos)
        return fail("native manifest audit did not aggregate the V4 note takes and event/microphone records");

    std::ifstream manifestPresetStream(manifestOutput, std::ios::binary);
    char manifestMagic[8] {};
    manifestPresetStream.read(manifestMagic, sizeof(manifestMagic));
    const char expectedV4Magic[8] = {'F','M','V','S','T','P','4','\0'};
    if (!manifestPresetStream.good() ||
        std::memcmp(manifestMagic, expectedV4Magic, sizeof(expectedV4Magic)) != 0)
        return fail("native manifest CLI did not write the FMVSTP4 signature");

    std::ifstream manifestPresetBytesStream(manifestOutput, std::ios::binary);
    std::vector<char> manifestPresetBytes(
        (std::istreambuf_iterator<char>{manifestPresetBytesStream}),
        std::istreambuf_iterator<char>{});
    fmvst::detail::RuntimePresetStore manifestStore;
    {
        fmvst::detail::RuntimePresetStore::Scope scope(manifestStore);
        std::string manifestLoadError;
        if (!fmvst::detail::RuntimePresetStore::loadBytes(
                manifestPresetBytes.data(), manifestPresetBytes.size(),
                &manifestLoadError))
            return fail("runtime loader rejected native manifest FMVSTP4 output: " +
                        manifestLoadError);
        auto view = fmvst::detail::RuntimePresetStore::acquire();
        fmvst::AcousticEventModel loadedPedal;
        fmvst::AcousticMicrophoneProfile loadedRoom;
        if (!view.findAcousticEvent(fmvst::kAcousticPedalSustainDown,
                                    0, 1, 0, loadedPedal) ||
            loadedPedal.envelopeCount != fmvst::kAcousticEnvelopePoints ||
            loadedPedal.bandCount != fmvst::kAcousticBands ||
            loadedPedal.masterGain <= 0.0f ||
            view.microphoneCount() != 2 ||
            view.referenceMicrophoneIndex() != 0 ||
            !view.microphoneProfile(1, loadedRoom) ||
            loadedRoom.id != "room" || loadedRoom.reference ||
            loadedRoom.transfer.bandCount != fmvst::kAcousticBands ||
            std::abs(loadedRoom.transfer.relativeGainDb -
                     static_cast<float>(20.0 * std::log10(1.5))) > 0.5f ||
            std::abs(loadedRoom.transfer.relativeDelayMs - 5.0f) > 1.0f)
            return fail("native manifest acoustic event/microphone data did not survive runtime loading");
    }

    // A target-microphone recording without a matching reference take must
    // fail closed instead of silently writing a neutral transfer curve.
    const auto unpairedManifest = input / L"unpaired-manifest.json";
    {
        std::ofstream manifestStream(unpairedManifest,
                                     std::ios::binary | std::ios::trunc);
        manifestStream << R"json({
  "schema_version": 1,
  "reference_microphone": "close",
  "microphones": [{"id": "close"}, {"id": "room"}],
  "recordings": [
    {
      "file": "A4_vel80.wav",
      "kind": "note",
      "midi": 69,
      "velocity": 80,
      "microphone_id": "close",
      "take_id": "NOTE_TAKE01"
    },
    {
      "file": "events/pedal_room.wav",
      "kind": "event",
      "event_type": "pedal_sustain_down",
      "microphone_id": "room",
      "take_id": "UNPAIRED_TAKE"
    }
  ]
})json";
        if (!manifestStream.good())
            return fail("could not write the unpaired microphone manifest fixture");
    }
    const auto unpairedOutput =
        root / L"Output Preset" / L"Unpaired.fmpreset";
    const auto unpairedProgress =
        root / L"Output Preset" / L"Unpaired.progress.json";
    workerError.clear();
    if (!runWorker(worker, input, unpairedOutput, unpairedProgress,
                   workerError, {}, {}, 2, unpairedManifest))
        return fail("unpaired microphone capture did not fail closed: " + workerError);
    if (std::filesystem::exists(unpairedOutput))
        return fail("unpaired microphone capture unexpectedly created a preset");

    // Model the host/user race where Cancel is clicked just after process
    // creation, before the worker's polling thread has started. The worker
    // must preserve and honor a cancellation marker already present at launch.
    const auto cancelInput = root / L"Cancel Input";
    std::filesystem::create_directories(cancelInput, ec);
    if (ec || !writeToneFixture(cancelInput / L"A4_vel80.wav"))
        return fail("could not create the cancellation fixture");
    const auto cancelOutput =
        root / L"Output Preset" / L"Cancelled.fmpreset";
    const std::string sentinel = "existing preset must remain untouched";
    {
        std::ofstream existing(cancelOutput, std::ios::binary | std::ios::trunc);
        existing.write(sentinel.data(),
                      static_cast<std::streamsize>(sentinel.size()));
        if (!existing.good())
            return fail("could not create the existing-preset cancellation sentinel");
    }
    const auto cancelProgress =
        root / L"Output Preset" / L"Cancelled.progress.json";
    auto cancelMarker = cancelProgress;
    cancelMarker += L".cancel";
    {
        std::ofstream marker(cancelMarker, std::ios::binary | std::ios::trunc);
        marker << "cancel";
        if (!marker.good())
            return fail("could not create the pre-start cancellation marker");
    }
    workerError.clear();
    if (!runWorker(worker, cancelInput, cancelOutput, cancelProgress,
                   workerError, {}, {}, 5))
        return fail("pre-start cancellation was not honored: " + workerError);
    std::ifstream preservedStream(cancelOutput, std::ios::binary);
    std::string preserved;
    preserved.assign(std::istreambuf_iterator<char>{preservedStream},
                     std::istreambuf_iterator<char>{});
    if (preserved != sentinel)
        return fail("cancellation replaced the existing preset");
    std::ifstream cancelProgressStream(cancelProgress, std::ios::binary);
    std::string cancelSnapshot;
    cancelSnapshot.assign(std::istreambuf_iterator<char>{cancelProgressStream},
                          std::istreambuf_iterator<char>{});
    for (const std::string& token : {
            "\"stage\": \"Measurement cancelled\"",
            "\"terminal\": true",
            "\"cancelled\": true"}) {
        if (cancelSnapshot.find(token) == std::string::npos)
            return fail("pre-start cancellation progress JSON is missing: " + token);
    }

    const auto sfzMap = input / L"Grand Piano.sfz";
    {
        std::ofstream map(sfzMap, std::ios::binary | std::ios::trunc);
        map << "<control>\n"
            << "default_path=.\n"
            << "<region>\n"
            << "sample=A4_vel80.wav\n"
            << "pitch_keycenter=A4\n"
            << "key=A4\n"
            << "lovel=1\n"
            << "hivel=127\n";
        if (!map.good())
            return fail("could not create the SFZ command-line fixture");
    }
    const auto sfzOutput = root / L"Output Preset" / L"Native SFZ.fmpreset";
    const auto sfzProgress = root / L"Output Preset" / L"Native SFZ.progress.json";
    workerError.clear();
    if (!runWorker(worker, input, sfzOutput, sfzProgress, workerError, sfzMap))
        return fail("native SFZ CLI invocation failed: " + workerError);
    if (!std::filesystem::exists(sfzOutput) ||
        std::filesystem::file_size(sfzOutput) < 1024)
        return fail("native SFZ CLI did not create a measured preset");
    auto sfzAuditPath = sfzOutput;
    sfzAuditPath += ".json";
    if (!std::filesystem::exists(sfzAuditPath))
        return fail("native SFZ CLI did not create an audit sidecar");
    std::ifstream sfzAuditStream(sfzAuditPath, std::ios::binary);
    std::string sfzAuditJson;
    sfzAuditJson.assign(std::istreambuf_iterator<char>{sfzAuditStream},
                        std::istreambuf_iterator<char>{});
    if (sfzAuditJson.find("\"mapping_file\": \"Grand Piano.sfz\"") ==
            std::string::npos ||
        sfzAuditJson.find("\"source_files\": [\"A4_vel80.wav\"") ==
            std::string::npos)
        return fail("native SFZ audit sidecar did not retain mapping/source provenance");
    std::ifstream sfzProgressStream(sfzProgress, std::ios::binary);
    std::string sfzSnapshot;
    sfzSnapshot.assign(std::istreambuf_iterator<char>{sfzProgressStream},
                       std::istreambuf_iterator<char>{});
    for (const std::string& token : {
            "\"stage\": \"Measurement complete\"",
            "\"completed\": 1",
            "\"total\": 1",
            "\"successes\": 1",
            "\"failures\": 0",
            "\"cancelled\": false"}) {
        if (sfzSnapshot.find(token) == std::string::npos)
            return fail("native SFZ progress JSON is missing: " + token);
    }
    std::ifstream sfzPresetStream(sfzOutput, std::ios::binary);
    std::vector<char> sfzBytes;
    sfzBytes.assign(std::istreambuf_iterator<char>{sfzPresetStream},
                    std::istreambuf_iterator<char>{});
    std::string sfzLoaderError;
    if (sfzBytes.empty() ||
        !fmvst::detail::RuntimePresetStore::loadBytes(
            sfzBytes.data(), sfzBytes.size(), &sfzLoaderError))
        return fail("runtime loader rejected native SFZ preset: " + sfzLoaderError);

    const auto kontaktMap = input / L"Grand Piano.nka";
    {
        std::ofstream map(kontaktMap, std::ios::binary | std::ios::trunc);
        map << "PURE_PIANO_KONTAKT_MAP|1\n"
            << "ZONE|1|42|A4_vel80.wav|.wav|69|69|69|1|127|0|0|0|0|0|0|0|1|0|0|0|48000\n";
        if (!map.good())
            return fail("could not create the KSP Kontakt zone-map CLI fixture");
    }
    const auto kontaktOutput =
        root / L"Output Preset" / L"Native Kontakt.fmpreset";
    const auto kontaktProgress =
        root / L"Output Preset" / L"Native Kontakt.progress.json";
    workerError.clear();
    if (!runWorker(worker, input, kontaktOutput, kontaktProgress,
                   workerError, {}, kontaktMap))
        return fail("native Kontakt CLI invocation failed: " + workerError);
    if (!std::filesystem::exists(kontaktOutput) ||
        !std::filesystem::exists(kontaktProgress))
        return fail("native Kontakt CLI did not create preset/progress output");
    auto kontaktAuditPath = kontaktOutput;
    kontaktAuditPath += ".json";
    if (!std::filesystem::exists(kontaktAuditPath))
        return fail("native Kontakt CLI did not create the audit sidecar");
    std::ifstream kontaktAuditStream(kontaktAuditPath, std::ios::binary);
    std::string kontaktAuditJson;
    kontaktAuditJson.assign(
        std::istreambuf_iterator<char>{kontaktAuditStream},
        std::istreambuf_iterator<char>{});
    if (kontaktAuditJson.find("\"mapping_file\": \"Grand Piano.nka\"") ==
            std::string::npos ||
        kontaktAuditJson.find("\"A4_vel80.wav\"") == std::string::npos)
        return fail("native Kontakt audit report omitted KSP mapping/source provenance");
    auto kontaktBankPath = kontaktOutput;
    kontaktBankPath.replace_extension(".kontaktbank");
    std::ifstream kontaktBankStream(kontaktBankPath, std::ios::binary);
    std::vector<char> kontaktBankBytes;
    kontaktBankBytes.assign(
        std::istreambuf_iterator<char>{kontaktBankStream},
        std::istreambuf_iterator<char>{});
    std::string kontaktBankError;
    auto kontaktBank = fmvst::KontaktPlaybackBank::load(
        kontaktBankBytes.data(), kontaktBankBytes.size(), &kontaktBankError);
    if (!kontaktBank || kontaktBank->zones.size() != 1 ||
        kontaktBank->samples.size() != 1 ||
        kontaktBank->zones.front().rootKey != 69)
        return fail("native Kontakt CLI bank did not reload through the runtime parser: " +
            kontaktBankError);

    std::filesystem::remove_all(root, ec);
    std::cout << "Native measurement CLI filename, acoustic manifest, SFZ and Kontakt end-to-end tests passed.\n";
    return 0;
}
