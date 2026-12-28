#include "src/measurement/AudioFile.h"
#include "src/measurement/Sfz.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace {

constexpr double kPi = 3.14159265358979323846;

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

bool writeTone(const std::filesystem::path& path, double frequency) {
    constexpr std::uint32_t sampleRate = 48000;
    constexpr std::uint32_t frames = 48000;
    constexpr std::uint16_t channels = 1;
    constexpr std::uint16_t blockAlign = 2;
    constexpr std::uint32_t dataBytes = frames * blockAlign;
    std::filesystem::create_directories(path.parent_path());
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    if (!stream)
        return false;
    stream.write("RIFF", 4);
    writeLe32(stream, 36 + dataBytes);
    stream.write("WAVE", 4);
    stream.write("fmt ", 4);
    writeLe32(stream, 16);
    writeLe16(stream, 1);
    writeLe16(stream, channels);
    writeLe32(stream, sampleRate);
    writeLe32(stream, sampleRate * blockAlign);
    writeLe16(stream, blockAlign);
    writeLe16(stream, 16);
    stream.write("data", 4);
    writeLe32(stream, dataBytes);
    for (std::uint32_t i = 0; i < frames; ++i) {
        const double phase = 2.0 * kPi * frequency *
            static_cast<double>(i) / sampleRate;
        const auto sample = static_cast<std::int16_t>(
            std::lround(std::sin(phase) * 0.5 * 32767.0));
        writeLe16(stream, static_cast<std::uint16_t>(sample));
    }
    return stream.good();
}

int fail(const std::string& message) {
    std::cerr << "native SFZ test failed: " << message << '\n';
    return 1;
}

bool check(bool condition, const std::string& message) {
    if (!condition)
        std::cerr << "native SFZ test failed: " << message << '\n';
    return condition;
}

bool writeMap(const std::filesystem::path& path, const std::string& source) {
    std::filesystem::create_directories(path.parent_path());
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    stream << source;
    return stream.good();
}

} // namespace

int main() {
    using namespace fmvst::measurement;
    const auto root = std::filesystem::temp_directory_path() /
        L"pure-piano-native-sfz";
    const auto sampleRoot = root / L"Library";
    const auto tempRoot = root / L"Transformed";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(sampleRoot, ec);
    if (ec)
        return fail("could not create temporary sample folder");

    if (!writeTone(sampleRoot / L"Samples" / L"Grand Piano low.wav", 440.0) ||
        !writeTone(sampleRoot / L"Samples" / L"Grand Piano high.wav", 442.0))
        return fail("could not create SFZ sample fixtures");

    const auto sfz = sampleRoot / L"Grand Piano.sfz";
    const auto regions = sampleRoot / L"Regions" / L"Grand Piano Regions.sfz";
    if (!writeMap(regions,
        "<global>\nvolume=-2\n"
        "<master>\ntune=3\n"
        "<group>\nlokey=C4\nhikey=C#4\nlovel=1\nhivel=63\n"
        "<region>\nsample=../Samples/Grand Piano low.wav\n"
        "pitch_keycenter=C4\n"
        "<region>\nsample=../Samples/Grand Piano high.wav\n"
        "pitch_keycenter=C#4\nlovel=64\nhivel=127\nvolume=-1\n") ||
        !writeMap(sfz,
            "<control>\ndefault_path=Samples\n"
            "#include \"Regions/Grand Piano Regions.sfz\"\n"))
        return fail("could not create SFZ map/include fixtures");

    SfzMapOptions options;
    options.sfzPath = sfz;
    options.sampleRoot = sampleRoot;
    options.temporaryRoot = tempRoot;
    std::vector<SfzMapProgress> progress;
    const auto mapped = prepareSfzProfiles(
        options, [&progress](const SfzMapProgress& event) {
            progress.push_back(event);
        });
    if (!check(mapped.success,
               "SFZ map with includes and static scopes failed: " +
               (mapped.errors.empty() ? std::string{} : mapped.errors.front())) ||
        !check(mapped.regions.size() == 2,
               "expected two inherited SFZ regions") ||
        !check(mapped.profiles.size() == 4,
               "two keys x two velocity regions should produce four profiles") ||
        !check(mapped.regions[0].lowKey == 60 &&
               mapped.regions[0].highKey == 61,
               "C4/C#4 inherited key range was not parsed") ||
        !check(std::abs(mapped.regions[0].volumeDb - (-2.0)) < 1e-6 &&
               std::abs(mapped.regions[0].tuneCents - 3.0) < 1e-6,
               "global/master volume/tune inheritance is incorrect") ||
        !check(std::abs(mapped.regions[1].volumeDb - (-3.0)) < 1e-6,
               "region volume should add to inherited global volume") ||
        !check(mapped.profiles[0].midi == 60 &&
               mapped.profiles[0].velocity == 32 &&
               mapped.profiles[1].midi == 61 &&
               mapped.profiles[1].velocity == 32 &&
               mapped.profiles[2].midi == 60 &&
               mapped.profiles[2].velocity == 95 &&
               mapped.profiles[3].midi == 61 &&
               mapped.profiles[3].velocity == 95,
               "SFZ key/velocity profile expansion is incorrect") ||
        !check(mapped.temporaryBytes > 0 &&
               mapped.temporaryBytes <= options.maximumTemporaryBytes,
               "SFZ transformed audio byte accounting is invalid") ||
        !check(!progress.empty() &&
               progress.back().completedProfiles == 4 &&
               progress.back().totalProfiles == 4,
               "SFZ progress callback did not report all profiles"))
        return 1;

    AudioFileError audioError;
    auto unshifted = AudioFileReader::open(mapped.profiles[0].sourcePath, audioError);
    auto upShifted = AudioFileReader::open(mapped.profiles[1].sourcePath, audioError);
    if (!check(unshifted != nullptr, "could not reopen unshifted float64 SFZ WAV") ||
        !check(upShifted != nullptr, "could not reopen pitch-shifted float64 SFZ WAV") ||
        !check(unshifted->info().encoding == AudioEncoding::Float64,
               "native SFZ transform did not preserve float64 sample precision") ||
        !check(
            unshifted->info().frames >= static_cast<std::uint64_t>(
                std::ceil(48000.0 / std::pow(2.0, 3.0 / 1200.0))) - 1 &&
            unshifted->info().frames <= static_cast<std::uint64_t>(
                std::ceil(48000.0 / std::pow(2.0, 3.0 / 1200.0))) + 1,
            "inherited 3-cent master tune produced an unexpected resampled frame count") ||
        !check(upShifted->info().frames < unshifted->info().frames,
               "upward semitone transform did not shorten playback duration"))
        return 1;

    const auto dynamic = sampleRoot / L"dynamic.sfz";
    if (!writeMap(dynamic,
        "<region>\nsample=Samples/Grand Piano low.wav\n"
        "pitch_keycenter=60\nkey=60\nseq_length=2\nseq_position=1\n"))
        return fail("could not write dynamic-selection map");
    options.sfzPath = dynamic;
    options.temporaryRoot = root / L"Dynamic";
    const auto rejectedDynamic = prepareSfzProfiles(options);
    if (!check(!rejectedDynamic.success &&
               !rejectedDynamic.errors.empty() &&
               rejectedDynamic.errors.front().find("dynamic selection") != std::string::npos,
               "round-robin/sequence SFZ region was not rejected"))
        return 1;

    const auto unsupported = sampleRoot / L"unsupported.sfz";
    if (!writeMap(unsupported,
        "<region>\nsample=Samples/Grand Piano low.wav\n"
        "pitch_keycenter=60\nkey=60\ncutoff=5000\n"))
        return fail("could not write unsupported-opcode map");
    options.sfzPath = unsupported;
    const auto rejectedOpcode = prepareSfzProfiles(options);
    if (!check(!rejectedOpcode.success &&
               !rejectedOpcode.errors.empty() &&
               rejectedOpcode.errors.front().find("unsupported audio/playback opcodes") != std::string::npos,
               "unsupported audio-altering SFZ opcode was not rejected"))
        return 1;

    const auto overlap = sampleRoot / L"overlap.sfz";
    if (!writeMap(overlap,
        "<region>\nsample=Samples/Grand Piano low.wav\n"
        "pitch_keycenter=60\nkey=60\nlovel=1\nhivel=80\n"
        "<region>\nsample=Samples/Grand Piano high.wav\n"
        "pitch_keycenter=60\nkey=60\nlovel=64\nhivel=127\n"))
        return fail("could not write overlapping-zone map");
    options.sfzPath = overlap;
    const auto rejectedOverlap = prepareSfzProfiles(options);
    if (!check(!rejectedOverlap.success &&
               !rejectedOverlap.errors.empty() &&
               rejectedOverlap.errors.front().find("Overlapping SFZ velocity ranges") != std::string::npos,
               "overlapping velocity regions were not rejected"))
        return 1;

    const auto escapingInclude = sampleRoot / L"escaping.sfz";
    if (!writeMap(escapingInclude,
        "#include \"../outside-sfz-native-test.sfz\"\n"))
        return fail("could not write escaping include map");
    options.sfzPath = escapingInclude;
    const auto rejectedInclude = prepareSfzProfiles(options);
    if (!check(!rejectedInclude.success &&
               !rejectedInclude.errors.empty() &&
               rejectedInclude.errors.front().find("escapes") != std::string::npos,
               "SFZ include traversal escaped the selected folder"))
        return 1;

    const auto escapingSample = sampleRoot / L"escaping-sample.sfz";
    if (!writeMap(escapingSample,
        "<region>\nsample=../outside.wav\npitch_keycenter=60\nkey=60\n"))
        return fail("could not write escaping sample map");
    options.sfzPath = escapingSample;
    const auto rejectedSample = prepareSfzProfiles(options);
    if (!check(!rejectedSample.success &&
               !rejectedSample.errors.empty() &&
               rejectedSample.errors.front().find("escapes") != std::string::npos,
               "SFZ sample path traversal escaped the selected folder"))
        return 1;

    std::atomic<bool> cancelled {true};
    options.sfzPath = sfz;
    options.temporaryRoot = root / L"Cancelled";
    const auto cancelledMap = prepareSfzProfiles(options, {}, &cancelled);
    if (!check(!cancelledMap.success &&
               !cancelledMap.errors.empty() &&
               cancelledMap.errors.front().find("cancelled") != std::string::npos,
               "pre-cancelled SFZ transformation did not stop"))
        return 1;

    options.sfzPath = sfz;
    options.temporaryRoot = root / L"Limited";
    options.maximumProfileBytes = 1024;
    const auto overBudget = prepareSfzProfiles(options);
    if (!check(!overBudget.success && !overBudget.errors.empty(),
               "SFZ transformed-profile byte limit was not enforced"))
        return 1;

    std::filesystem::remove_all(root, ec);
    std::cout << "Native SFZ mapping and transform smoke test passed.\n";
    return 0;
}
