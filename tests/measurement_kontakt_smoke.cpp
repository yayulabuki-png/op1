#include "src/measurement/KontaktMap.h"
#include "src/measurement/Sfz.h"
#include "src/measurement/AudioFile.h"
#include "src/engine/KontaktPlayback.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <vector>

namespace {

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

bool writeTone(const std::filesystem::path& path, std::uint32_t frames) {
    constexpr std::uint32_t sampleRate = 48000;
    constexpr std::uint16_t channels = 1;
    constexpr std::uint16_t bits = 16;
    constexpr std::uint16_t blockAlign = channels * bits / 8;
    const std::uint32_t dataBytes = frames * blockAlign;
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    if (!stream)
        return false;
    stream.write("RIFF", 4);
    writeLe32(stream, 36u + dataBytes);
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
    writeLe32(stream, dataBytes);
    constexpr double pi = 3.14159265358979323846;
    for (std::uint32_t frame = 0; frame < frames; ++frame) {
        const double t = static_cast<double>(frame) / sampleRate;
        const double sample = 0.35 * std::sin(2.0 * pi * 440.0 * t);
        const auto pcm = static_cast<std::int16_t>(
            std::lround(std::clamp(sample, -0.999, 0.999) * 32767.0));
        writeLe16(stream, static_cast<std::uint16_t>(pcm));
    }
    return stream.good();
}

bool writeMap(const std::filesystem::path& path,
              const std::string& sample,
              const std::string& additional = {},
              std::uint32_t cycleClass = 7,
              bool includeGroupRecords = true) {
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    if (!stream)
        return false;
    stream << "PURE_PIANO_KONTAKT_MAP|1\n";
    if (includeGroupRecords) {
        stream << "GROUP|1|" << cycleClass << "\n"
               << "GROUP|2|" << cycleClass << "\n";
    }
    stream << "ZONE|1|42|" << sample
           << "|.wav|21|108|60|1|127|0|0|0|0|25|-150|250|1|256|1792|0|48000\n"
           << "ZONE|2|43|" << sample
           << "|.wav|21|108|60|1|127|0|0|0|0|-10|0|-250|2|256|1792|0|48000\n"
           << "LOOP|42|0|1|256|512|10000|0|0\n"
           << "LOOP|43|0|2|768|512|5000|3|5\n";
    if (!additional.empty())
        stream << additional << '\n';
    return stream.good();
}

int fail(const std::string& message) {
    std::cerr << "native Kontakt map test failed: " << message << '\n';
    return 1;
}

} // namespace

int main() {
    using namespace fmvst::measurement;
    // Exercise both down- and up-pitch ratios across the 88-key range. The
    // reduced fraction must stay within the polyphase tap budget on both
    // numerator and denominator while preserving pitch to < 0.01 cent.
    for (const double semitones : {-38.75, 9.25, 48.25}) {
        const double expectedRatio = std::pow(2.0, semitones / 12.0);
        std::uint32_t up = 0;
        std::uint32_t down = 0;
        limitMeasurementResampleRatio(expectedRatio, 8192, up, down);
        if (up == 0 || down == 0 || std::max(up, down) > 8192)
            return fail("Kontakt resampling ratio exceeded the bounded polyphase tap budget");
        const double actualRatio = static_cast<double>(up) / down;
        const double errorCents = std::abs(
            1200.0 * std::log2(actualRatio / expectedRatio));
        if (!std::isfinite(errorCents) || errorCents > 0.01)
            return fail("Kontakt resampling ratio approximation changed the requested pitch");
    }
    const auto parent = std::filesystem::temp_directory_path() /
        L"pure-piano-native-kontakt-map-smoke";
    const auto samples = parent / L"Authorized Samples";
    const auto temporary = parent / L"Temporary Analysis";
    const auto mapPath = parent / L"Kontakt Zone Map.nka";
    const auto presetPath = parent / L"Measured Kontakt.fmpreset";
    std::error_code ec;
    std::filesystem::remove_all(parent, ec);
    std::filesystem::create_directories(samples, ec);
    if (ec)
        return fail("could not create temporary fixture folders");
    const auto samplePath = samples / L"Kontakt Test Tone.wav";
    if (!writeTone(samplePath, 2048))
        return fail("could not write PCM fixture");
    // Each exported root-note sample is intended to cover the supported
    // 88-key range; rootKey remains C4 so the importer must render transposed keys.
    if (!writeMap(mapPath, "Kontakt Test Tone.wav"))
        return fail("could not write KSP zone-map fixture");

    KontaktMapOptions options;
    options.mapPath = mapPath;
    options.sampleRoot = samples;
    options.temporaryRoot = temporary;
    std::vector<KontaktMapProgress> events;
    const auto mapped = prepareKontaktProfiles(
        options, [&events](const KontaktMapProgress& event) {
            events.push_back(event);
        });
    if (!mapped.success)
        return fail(mapped.errors.empty() ? "Kontakt map was rejected without a diagnostic"
                                          : mapped.errors.front());
    if (mapped.zones.size() != 2 || mapped.profiles.size() != 176)
        return fail("Kontakt key expansion did not produce two zones x 88 keys");
    if (mapped.profiles.front().midi != 21 ||
        mapped.profiles.front().velocity != 64 ||
        mapped.profiles.back().midi != 108)
        return fail("Kontakt key range or representative velocity is incorrect");
    if (mapped.zones[0].roundRobinClass != 8 ||
        mapped.zones[0].roundRobinPosition != 1 ||
        mapped.zones[1].roundRobinClass != 8 ||
        mapped.zones[1].roundRobinPosition != 2)
        return fail("Kontakt group cycle class was not translated into round-robin positions");
    if (mapped.zones[0].loops.size() != 1 ||
        mapped.zones[0].loops[0].mode != 1 ||
        mapped.zones[1].loops.size() != 1 ||
        mapped.zones[1].loops[0].mode != 2)
        return fail("Kontakt forward/ping-pong loop metadata was not retained");
    if (mapped.zones[0].sampleStart != 256 ||
        mapped.zones[0].sampleEnd != 1792 ||
        mapped.zones[1].sampleStart != 256 ||
        mapped.zones[1].sampleEnd != 1792)
        return fail("Kontakt zone sample start/end values were not retained");
    AudioFileError mappedAudioError;
    auto mappedAnalysis = AudioFileReader::open(
        mapped.profiles[39].sourcePath, mappedAudioError);
    if (!mappedAnalysis || mappedAnalysis->info().frames >= 2048 ||
        mappedAnalysis->info().frames == 0)
        return fail("Kontakt analysis WAV did not honour the zone sample start/end crop");
    if (events.empty() || events.back().completedProfiles != 176 ||
        events.back().totalProfiles != 176)
        return fail("Kontakt progress did not report its actual total and completed profiles");

    std::string bankError;
    if (!writeKontaktPlaybackBank(mapped, presetPath, options, bankError))
        return fail("could not write native Kontakt playback bank: " + bankError);
    auto bankPath = presetPath;
    bankPath.replace_extension(".kontaktbank");
    std::ifstream stream(bankPath, std::ios::binary);
    if (!stream)
        return fail("Kontakt playback bank file was not created");
    std::vector<char> bytes;
    bytes.assign(std::istreambuf_iterator<char>(stream),
                 std::istreambuf_iterator<char>());
    std::string loadError;
    auto bank = fmvst::KontaktPlaybackBank::load(
        bytes.data(), bytes.size(), &loadError);
    if (!bank)
        return fail("runtime KontaktPlaybackBank parser rejected native output: " + loadError);
    if (bank->zones.size() != 2 || bank->samples.size() != 1)
        return fail("native Kontakt bank did not deduplicate shared source samples");
    if (bank->zones[0].roundRobinClass != 8 ||
        bank->zones[0].roundRobinPosition != 1 ||
        bank->zones[1].roundRobinPosition != 2)
        return fail("runtime round-robin metadata is not compatible");
    if (bank->zones[0].loopCount != 1 ||
        bank->zones[0].loops[0].mode != 1 ||
        bank->zones[1].loops[0].mode != 2)
        return fail("runtime loop metadata is not compatible");
    if (bank->zones[0].tuneCents != 25.0f ||
        bank->zones[0].volumeDb != -1.5f ||
        bank->zones[0].panPercent != 25.0f)
        return fail("Kontakt tune/volume/pan scaling is not preserved");
    if (bank->samples[0].frames != 2048 ||
        bank->samples[0].sampleRate != 48000 ||
        bank->samples[0].channels != 1)
        return fail("Kontakt PCM metadata is incorrect");
    if (bank->zones[0].sampleStart != 256 ||
        bank->zones[0].sampleEnd != 1792 ||
        bank->zones[1].sampleStart != 256 ||
        bank->zones[1].sampleEnd != 1792)
        return fail("Runtime Kontakt zone sample bounds are incorrect");

    const auto noCycleMap = parent / L"Kontakt Without Round Robin.nka";
    if (!writeMap(noCycleMap, "Kontakt Test Tone.wav", "", 0, false))
        return fail("could not create no-round-robin KSP zone map");
    options.mapPath = noCycleMap;
    const auto noCycle = prepareKontaktProfiles(options);
    if (!noCycle.success || noCycle.zones.size() != 2 ||
        noCycle.zones[0].roundRobinClass != 0 ||
        noCycle.zones[1].roundRobinClass != 0)
        return fail("Kontakt non-cycling groups were incorrectly assigned round-robin classes");

    const auto outsideMap = parent / L"Stale Absolute Path.nka";
    const auto outsideSource = parent / L"Outside Kontakt.wav";
    const auto authorizedCopy = samples / L"Outside Kontakt.wav";
    if (!writeTone(outsideSource, 2048) ||
        !writeTone(authorizedCopy, 2048))
        return fail("could not create stale-path source and authorized PCM export");
    const auto staleAbsolutePath = outsideSource.u8string();
    if (!writeMap(outsideMap, staleAbsolutePath))
        return fail("could not create stale absolute Kontakt map");
    options.mapPath = outsideMap;
    const auto remapped = prepareKontaktProfiles(options);
    if (!remapped.success || remapped.zones.size() != 2)
        return fail(remapped.errors.empty()
            ? "absolute Kontakt path did not resolve to its unique authorized export"
            : remapped.errors.front());
    std::error_code canonicalError;
    const auto expectedAuthorized = std::filesystem::canonical(
        authorizedCopy, canonicalError);
    if (canonicalError || remapped.zones.front().resolvedSample != expectedAuthorized)
        return fail("stale absolute Kontakt path was not mapped inside the selected folder");

    const auto traversalMap = parent / L"Path Escape.nka";
    const auto outside = parent / L"Outside.wav";
    if (!writeTone(outside, 1024) ||
        !writeMap(traversalMap, "../Outside.wav"))
        return fail("could not create path traversal fixture");
    options.mapPath = traversalMap;
    const auto escaped = prepareKontaktProfiles(options);
    if (escaped.success || escaped.errors.empty() ||
        escaped.errors.front().find("inside the selected folder") == std::string::npos)
        return fail("Kontakt importer did not reject a path outside the selected folder");

    const auto unsupportedMap = parent / L"Unsupported Opcode.nka";
    if (!writeMap(unsupportedMap, "Kontakt Test Tone.wav", "EFFECT|reverb"))
        return fail("could not create unsupported-record fixture");
    options.mapPath = unsupportedMap;
    const auto unsupported = prepareKontaktProfiles(options);
    if (unsupported.success || unsupported.errors.empty() ||
        unsupported.errors.front().find("unknown record type") == std::string::npos)
        return fail("Kontakt importer did not reject an unsupported record");

    std::filesystem::remove_all(parent, ec);
    std::cout << "Native Kontakt map, zone transforms, and playback-bank compatibility passed.\n";
    return 0;
}
