#include "src/measurement/LibraryManifest.h"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

namespace {

bool writeFile(const std::filesystem::path& path, const std::string& data = "test") {
    std::filesystem::create_directories(path.parent_path());
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    stream.write(data.data(), static_cast<std::streamsize>(data.size()));
    return stream.good();
}

bool writeManifest(const std::filesystem::path& path, const std::string& json) {
    return writeFile(path, json);
}

int fail(const std::string& message) {
    std::cerr << "measurement manifest test failed: " << message << '\n';
    return 1;
}

bool check(bool condition, const std::string& message) {
    if (!condition)
        std::cerr << "measurement manifest test failed: " << message << '\n';
    return condition;
}

const std::string validManifest = R"json({
  "schema_version": 1,
  "reference_microphone": "close",
  "microphones": [
    {
      "id": "close",
      "type": "condenser",
      "model": "close mic",
      "directivity": "cardioid",
      "position": "under lid",
      "distance_m": 0.25,
      "azimuth_deg": 15.0,
      "elevation_deg": 20.0
    },
    {
      "id": "room",
      "type": "omnidirectional_pair",
      "model": "room pair",
      "directivity": "omnidirectional",
      "position": "room",
      "distance_m": 3.0,
      "azimuth_deg": 0.0,
      "elevation_deg": 0.0
    }
  ],
  "recordings": [
    {
      "file": "notes/C4_close.wav",
      "kind": "note",
      "midi": 60,
      "velocity": 32,
      "microphone_id": "close",
      "take_id": "C4_V32_TAKE01"
    },
    {
      "file": "notes/C4_room.wav",
      "kind": "note",
      "midi": 60,
      "velocity": 32,
      "microphone_id": "room",
      "take_id": "C4_V32_TAKE01"
    },
    {
      "file": "events/pedal_down_close.wav",
      "kind": "event",
      "event_type": "pedal_sustain_down",
      "midi": 0,
      "velocity": 0,
      "microphone_id": "close",
      "take_id": "PEDAL_TAKE01"
    },
    {
      "file": "events/pedal_down_room.wav",
      "kind": "event",
      "event_type": "pedal_sustain_down",
      "microphone_id": "room",
      "take_id": "PEDAL_TAKE01"
    },
    {
      "file": "events/key_up.wav",
      "kind": "event",
      "event_type": "key_up",
      "midi": 60,
      "velocity": 0,
      "microphone_id": "close",
      "take_id": "KEY_UP_TAKE01"
    }
  ]
})json";

} // namespace

int main() {
    using namespace fmvst::measurement;
    const auto parent = std::filesystem::temp_directory_path() /
        L"pure-piano-native-library-manifest";
    const auto root = parent / L"library";
    const auto manifestPath = root / L"library-manifest.json";
    std::error_code filesystemError;
    std::filesystem::remove_all(parent, filesystemError);
    std::filesystem::create_directories(root, filesystemError);
    if (filesystemError)
        return fail("could not create manifest test folder");

    for (const auto& relative : {
            "notes/C4_close.wav", "notes/C4_room.wav",
            "events/pedal_down_close.wav", "events/pedal_down_room.wav",
            "events/key_up.wav"}) {
        if (!writeFile(root / std::filesystem::u8path(relative)))
            return fail(std::string("could not create fixture: ") + relative);
    }

    if (!writeManifest(manifestPath, validManifest))
        return fail("could not write valid manifest");

    LibraryManifest manifest;
    LibraryManifestError error;
    if (!loadLibraryManifest(root, manifestPath.filename(), manifest, error))
        return fail("valid manifest was rejected: " + error.message);
    if (!check(manifest.referenceMicrophone == "close" &&
               manifest.microphones.size() == 2 &&
               manifest.microphones[0].reference &&
               !manifest.microphones[1].reference,
               "reference microphone metadata was not normalized") ||
        !check(manifest.recordings.size() == 5,
               "expected five note/event recordings") ||
        !check(manifest.recordings[0].kind == LibraryRecordingKind::Note &&
               manifest.recordings[0].midi == 60 &&
               manifest.recordings[0].velocity == 32 &&
               manifest.recordings[1].microphoneId == "room" &&
               manifest.recordings[1].takeId == "C4_V32_TAKE01",
               "note capture records were parsed incorrectly") ||
        !check(manifest.recordings[2].kind == LibraryRecordingKind::Event &&
               manifest.recordings[2].eventId == 4 &&
               manifest.recordings[3].eventId == 4 &&
               manifest.recordings[4].eventId == 1 &&
               manifest.recordings[4].midi == 60,
               "event type/MIDI metadata was parsed incorrectly"))
        return 1;
    for (const auto& recording : manifest.recordings) {
        if (!check(recording.sha256.size() == 64,
                   "source recording SHA-256 was not calculated") ||
            !check(std::filesystem::is_regular_file(recording.sourcePath),
                   "manifest source path was not resolved to a real file"))
            return 1;
    }

    std::uint32_t eventId = 99;
    if (!check(libraryEventTypeId("pedal_sustain_down", eventId) && eventId == 4 &&
               libraryEventTypeId("release", eventId) && eventId == 15 &&
               !libraryEventTypeId("dynamic_script_event", eventId),
               "native event type lookup differs from the V4 format"))
        return 1;

    // A second source file with the same microphone/take/MIDI assignment is
    // invalid even though its path is unique.
    std::string duplicateAssignment = validManifest;
    const auto insertion = duplicateAssignment.find(
        "    {\n      \"file\": \"notes/C4_room.wav\"");
    if (insertion == std::string::npos)
        return fail("could not locate note capture fixture in manifest text");
    const std::string duplicateRecord =
        "    {\n"
        "      \"file\": \"notes/C4_duplicate.wav\",\n"
        "      \"kind\": \"note\",\n"
        "      \"midi\": 60,\n"
        "      \"velocity\": 32,\n"
        "      \"microphone_id\": \"close\",\n"
        "      \"take_id\": \"C4_V32_TAKE01\"\n"
        "    },\n";
    duplicateAssignment.insert(insertion, duplicateRecord);
    if (!writeFile(root / L"notes/C4_duplicate.wav") ||
        !writeManifest(manifestPath, duplicateAssignment) ||
        !check(!loadLibraryManifest(root, manifestPath.filename(), manifest, error) &&
               error.code == "manifest-assignment-duplicate",
               "duplicate note capture assignment was accepted"))
        return 1;

    // A file path that canonicalizes outside the chosen root is rejected,
    // including an otherwise valid file that actually exists.
    const auto outsidePath = parent / L"outside.wav";
    if (!writeFile(outsidePath))
        return fail("could not create path traversal fixture");
    std::string outsideManifest = R"json({
      "schema_version": 1,
      "microphones": [{"id": "close"}],
      "recordings": [{
        "file": "../outside.wav",
        "kind": "note",
        "midi": 60,
        "velocity": 80,
        "microphone_id": "close"
      }]
    })json";
    if (!writeManifest(manifestPath, outsideManifest) ||
        !check(!loadLibraryManifest(root, manifestPath.filename(), manifest, error) &&
               error.code == "manifest-path-outside-root",
               "parent-directory path traversal was accepted"))
        return 1;

    // Unicode escapes, including a UTF-16 surrogate pair, are decoded as UTF-8
    // before paths are passed to std::filesystem.
    const auto unicodeRelative = std::filesystem::u8path(
        u8"notes/\u952e\u76d8_\U0001F3B9.wav");
    if (!writeFile(root / unicodeRelative))
        return fail("could not create the Unicode path fixture");
    const std::string unicodeManifest = R"json({
      "schema_version": 1,
      "microphones": [{"id": "close"}],
      "recordings": [{
        "file": "notes/\u952e\u76d8_\ud83c\udfb9.wav",
        "kind": "note",
        "midi": 60,
        "velocity": 80,
        "microphone_id": "close"
      }]
    })json";
    if (!writeManifest(manifestPath, unicodeManifest) ||
        !loadLibraryManifest(root, manifestPath.filename(), manifest, error) ||
        !check(manifest.recordings.size() == 1 &&
               manifest.recordings[0].sourcePath.filename() == unicodeRelative.filename(),
               "escaped Unicode filename or surrogate pair was not preserved"))
        return fail("Unicode manifest validation failed: " + error.message);

    const std::string unknownEvent = R"json({
      "schema_version": 1,
      "microphones": [{"id": "close"}],
      "recordings": [{
        "file": "events/key_up.wav",
        "kind": "event",
        "event_type": "event_not_in_the_v4_enum",
        "microphone_id": "close"
      }]
    })json";
    if (!writeManifest(manifestPath, unknownEvent) ||
        !check(!loadLibraryManifest(root, manifestPath.filename(), manifest, error) &&
               error.code == "manifest-event-type",
               "unsupported acoustic event type was accepted"))
        return 1;

    const std::string invalidJson = R"json({"schema_version":1,"schema_version":1})json";
    if (!writeManifest(manifestPath, invalidJson) ||
        !check(!loadLibraryManifest(root, manifestPath.filename(), manifest, error) &&
               error.code == "manifest-json-invalid",
               "duplicate JSON object keys were accepted"))
        return 1;

    const std::string emptyMic = R"json({
      "schema_version": 1,
      "microphones": [],
      "recordings": [{"file":"notes/C4_close.wav","kind":"note","midi":60,"velocity":80,"microphone_id":"close"}]
    })json";
    if (!writeManifest(manifestPath, emptyMic) ||
        !check(!loadLibraryManifest(root, manifestPath.filename(), manifest, error) &&
               error.code == "manifest-microphones-empty",
               "manifest without microphones was accepted"))
        return 1;

    std::filesystem::remove_all(parent, filesystemError);
    std::cout << "Native library manifest parser smoke test passed.\n";
    return 0;
}
