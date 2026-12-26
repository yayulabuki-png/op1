#include "src/measurement/Profiles.h"

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <string>

namespace {

bool touch(const std::filesystem::path& path) {
    std::filesystem::create_directories(path.parent_path());
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    return static_cast<bool>(stream);
}

int fail(const std::string& message) {
    std::cerr << "measurement profile test failed: " << message << '\n';
    return 1;
}

bool check(bool condition, const std::string& message) {
    if (!condition)
        std::cerr << "measurement profile test failed: " << message << '\n';
    return condition;
}

} // namespace

int main() {
    using namespace fmvst::measurement;
    const auto parent = std::filesystem::temp_directory_path() /
        L"pure-piano-native-measurement-profiles";
    const auto root = parent / L"library";
    std::error_code ec;
    std::filesystem::remove_all(parent, ec);
    std::filesystem::create_directories(root, ec);
    if (ec)
        return fail("could not create temporary test folder");

    const auto c3 = root / L"C3_vel80.wav";
    const auto meta = root / L"INSPiano_Vel01_C4_01.aiff";
    const auto midi = root / L"MIDI60_layer4.aifc";
    if (!touch(c3) || !touch(meta) || !touch(midi))
        return fail("could not create filename-mapping fixtures");

    std::vector<ProfileScanProgress> events;
    ProfileScanOptions options;
    options.inputFolder = root;
    const auto scan = discoverAudioProfiles(options,
        [&events](const ProfileScanProgress& progress) {
            events.push_back(progress);
        });
    if (!check(scan.success, "automatic filename scan failed: " +
               (scan.errors.empty() ? std::string{} : scan.errors.front())) ||
        !check(scan.profiles.size() == 3, "expected three inferred note profiles") ||
        !check(scan.profiles[0].relativePath == "C3_vel80.wav",
               "profiles are not sorted by relative file name") ||
        !check(scan.profiles[0].midi == 48 && scan.profiles[0].velocity == 80,
               "C3_vel80 filename was mapped incorrectly") ||
        !check(scan.profiles[1].midi == 60 && scan.profiles[1].velocity == 16,
               "Meta Piano Vel01 C4 filename was mapped incorrectly") ||
        !check(scan.profiles[2].midi == 60 && scan.profiles[2].velocity == 112,
               "MIDI60_layer4 filename was mapped incorrectly"))
        return 1;

    if (!check(!events.empty(), "progress callback was never invoked") ||
        !check(events.back().stage == "Profile discovery complete",
               "profile scan did not publish its terminal stage") ||
        !check(events.back().mappedProfiles == 3,
               "progress snapshot mapped-profile count is incorrect"))
        return 1;

    if (!check(normalizeMeasurementVelocity(127) == 127,
               "velocity 127 was not preserved") ||
        !check(measurementVelocityFromLayer(1) == 16 &&
               measurementVelocityFromLayer(2) == 48 &&
               measurementVelocityFromLayer(3) == 80 &&
               measurementVelocityFromLayer(4) == 112,
               "legacy layer-to-velocity centers are incorrect") ||
        !check(parseMeasurementNoteToken("Cs4") == 61 &&
               parseMeasurementNoteToken("A-1") == 9,
               "note token parsing is incorrect"))
        return 1;

    const auto csvRoot = root / L"csv-library";
    const auto csvName = csvRoot / L"sub" / L"keys, left.wav";
            << std::string(1, '"') + "plain sample.wav" + std::string(1, '"') + ",72,91\r\n";
    if (!touch(csvName) || !touch(csvOther))
        return fail("could not create CSV mapping fixtures");
    const auto csvPath = root / L"mapping.csv";
    {
        std::ofstream csv(csvPath, std::ios::binary | std::ios::trunc);
        const char bom[] = {static_cast<char>(0xef), static_cast<char>(0xbb),
                            static_cast<char>(0xbf)};
        csv.write(bom, sizeof(bom));
        csv << "file,midi,velocity\r\n"
            << "\"sub/keys, left.wav\",69,77\r\n"
            << ""plain sample.wav",72,91\r\n";
    }

    ProfileScanOptions csvOptions;
    csvOptions.inputFolder = csvRoot;
    csvOptions.mappingCsv = csvPath;
    const auto csvResult = discoverAudioProfiles(csvOptions);
    if (!check(csvResult.success, "CSV mapping failed: " +
               (csvResult.errors.empty() ? std::string{} : csvResult.errors.front())) ||
        !check(csvResult.profiles.size() == 2, "CSV did not map both explicit files") ||
        !check(csvResult.profiles[0].midi == 69 &&
               csvResult.profiles[0].velocity == 77,
               "quoted CSV path with comma was parsed incorrectly") ||
        !check(csvResult.profiles[1].midi == 72 &&
               csvResult.profiles[1].velocity == 91,
               "CSV velocity value was not preserved"))
        return 1;

    const auto badCsv = root / L"duplicate.csv";
    {
        std::ofstream csv(badCsv, std::ios::binary | std::ios::trunc);
        csv << "file,midi,velocity\n"
            << "\"sub/keys, left.wav\",60,80\n"
            << "\"plain sample.wav\",60,80\n";
    }
    csvOptions.mappingCsv = badCsv;
    const auto duplicateProfiles = discoverAudioProfiles(csvOptions);
    if (!check(!duplicateProfiles.success,
               "two source files assigned to the same MIDI/velocity pair were accepted"))
        return 1;

    const auto traversalCsv = root / L"outside.csv";
    {
        std::ofstream csv(traversalCsv, std::ios::binary | std::ios::trunc);
        csv << "file,midi,velocity\n"
            << "../outside.wav,60,80\n";
    }
    csvOptions.mappingCsv = traversalCsv;
    const auto traversal = discoverAudioProfiles(csvOptions);
    if (!check(!traversal.success,
               "CSV absolute-path containment validation was bypassed"))
        return 1;

    std::atomic<bool> cancel {true};
    const auto cancelled = discoverAudioProfiles(options, {}, &cancel);
    if (!check(cancelled.cancelled && !cancelled.success,
               "pre-cancelled profile scan did not stop cleanly"))
        return 1;

    std::filesystem::remove_all(parent, ec);
    std::cout << "Native measurement profile discovery smoke test passed.\n";
    return 0;
}
