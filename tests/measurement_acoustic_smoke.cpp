#include "src/measurement/AcousticAnalysis.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

namespace {

void writeU16(std::ostream& stream, std::uint16_t value) {
    const unsigned char bytes[2] = {
        static_cast<unsigned char>(value & 0xffu),
        static_cast<unsigned char>((value >> 8) & 0xffu)
    };
    stream.write(reinterpret_cast<const char*>(bytes), sizeof(bytes));
}

void writeU32(std::ostream& stream, std::uint32_t value) {
    const unsigned char bytes[4] = {
        static_cast<unsigned char>(value & 0xffu),
        static_cast<unsigned char>((value >> 8) & 0xffu),
        static_cast<unsigned char>((value >> 16) & 0xffu),
        static_cast<unsigned char>((value >> 24) & 0xffu)
    };
    stream.write(reinterpret_cast<const char*>(bytes), sizeof(bytes));
}

bool writeFixture(const std::filesystem::path& path,
                  double amplitudeScale, double delaySeconds,
                  double leftScale, double rightScale) {
    constexpr std::uint32_t sampleRate = 48000;
    constexpr std::uint32_t frames = sampleRate * 2;
    constexpr std::uint16_t channels = 2;
    constexpr std::uint16_t bits = 16;
    constexpr std::uint16_t blockAlign = channels * bits / 8;
    constexpr std::uint32_t dataBytes = frames * blockAlign;

    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    if (!stream)
        return false;
    stream.write("RIFF", 4);
    writeU32(stream, 36u + dataBytes);
    stream.write("WAVE", 4);
    stream.write("fmt ", 4);
    writeU32(stream, 16u);
    writeU16(stream, 1u);
    writeU16(stream, channels);
    writeU32(stream, sampleRate);
    writeU32(stream, sampleRate * blockAlign);
    writeU16(stream, blockAlign);
    writeU16(stream, bits);
    stream.write("data", 4);
    writeU32(stream, dataBytes);

    constexpr double pi = 3.14159265358979323846;
    constexpr double onset = 0.050;
    for (std::uint32_t frame = 0; frame < frames; ++frame) {
        const double time = static_cast<double>(frame) / sampleRate;
        const double local = time - onset - delaySeconds;
        double sample = 0.0;
        if (local >= 0.0) {
            const double attack = std::min(1.0, local / 0.003);
            const double decay = std::exp(-local / 0.55);
            const double envelope = attack * decay;
            sample = amplitudeScale * envelope *
                (0.45 * std::sin(2.0 * pi * 880.0 * local) +
                 0.18 * std::sin(2.0 * pi * 2380.0 * local) +
                 0.06 * std::sin(2.0 * pi * 5100.0 * local));
        }
        const auto left = static_cast<std::int16_t>(std::lround(
            std::clamp(sample * leftScale, -0.98, 0.98) * 32767.0));
        const auto right = static_cast<std::int16_t>(std::lround(
            std::clamp(sample * rightScale, -0.98, 0.98) * 32767.0));
        writeU16(stream, static_cast<std::uint16_t>(left));
        writeU16(stream, static_cast<std::uint16_t>(right));
    }
    return stream.good();
}

int fail(const std::string& message) {
    std::cerr << "native acoustic analysis test failed: " << message << '\n';
    return 1;
}

bool check(bool condition, const std::string& message) {
    if (!condition)
        std::cerr << "native acoustic analysis test failed: " << message << '\n';
    return condition;
}

} // namespace

int main() {
    using namespace fmvst;
    using namespace fmvst::measurement;

    const auto root = std::filesystem::temp_directory_path() /
        L"pure-piano-native-acoustic-analysis";
    std::error_code filesystemError;
    std::filesystem::remove_all(root, filesystemError);
    std::filesystem::create_directories(root, filesystemError);
    if (filesystemError)
        return fail("could not create the acoustic analysis fixture folder");

    const auto referencePath = root / L"close.wav";
    const auto targetPath = root / L"room.wav";
    if (!writeFixture(referencePath, 0.65, 0.0, 0.8, 1.0) ||
        !writeFixture(targetPath, 0.65 * 1.5, 0.005, 0.8, 1.0))
        return fail("could not write the synthetic transient captures");

    AudioFileError audioError;
    auto eventReader = AudioFileReader::open(referencePath, audioError);
    if (!check(eventReader != nullptr,
               "could not open transient fixture: " + audioError.message))
        return 1;

    AcousticEventModel event;
    AcousticAnalysisError analysisError;
    std::vector<AcousticAnalysisProgress> progress;
    if (!analyzeAcousticEvent(
            *eventReader, event, analysisError, nullptr,
            [&progress](const AcousticAnalysisProgress& item) {
                progress.push_back(item);
            }))
        return fail("event analysis failed: " + analysisError.message);

    if (!check(event.masterGain > 0.01f && event.masterGain < 1.0f,
               "event master gain is outside the expected range") ||
        !check(event.onsetDelaySeconds > 0.035f &&
               event.onsetDelaySeconds < 0.060f,
               "event onset delay is outside the expected range") ||
        !check(event.durationSeconds > 1.5f && event.durationSeconds <= 2.8f,
               "event duration is incorrect") ||
        !check(event.decayT20Seconds > 0.05f && event.decayT20Seconds <= 8.0f,
               "event T20 decay is invalid") ||
        !check(event.envelopeCount == kAcousticEnvelopePoints &&
               event.bandCount == kAcousticBands &&
               event.modeCount > 0 && event.modeCount <= kAcousticModes,
               "event model dimensions are invalid") ||
        !check(event.bands[0].centerHz > 30.0f &&
               event.bands[kAcousticBands - 1].centerHz > 8000.0f,
               "event band center frequencies are not ordered across the spectrum") ||
        !check(std::isfinite(event.modes[0].frequencyHz) &&
               event.modes[0].frequencyHz > 100.0f,
               "event resonance mode frequency is invalid") ||
        !check(!progress.empty() &&
               progress.back().stage == "Acoustic event analysis complete",
               "event analyzer did not publish its terminal progress stage"))
        return 1;

    eventReader.reset();
    auto referenceReader = AudioFileReader::open(referencePath, audioError);
    auto targetReader = AudioFileReader::open(targetPath, audioError);
    if (!check(referenceReader != nullptr && targetReader != nullptr,
               "could not open paired microphone fixtures: " + audioError.message))
        return 1;

    MicrophoneTransferModel transfer;
    if (!compareMicrophoneCaptures(
            *referenceReader, *targetReader, transfer, analysisError))
        return fail("microphone transfer analysis failed: " + analysisError.message);
    const double expectedGainDb = 20.0 * std::log10(1.5);
    if (!check(std::abs(transfer.relativeGainDb - expectedGainDb) < 0.35f,
               "microphone relative gain is outside the expected tolerance") ||
        !check(std::abs(transfer.relativeDelayMs - 5.0f) < 1.0f,
               "microphone delay estimate is outside the expected tolerance") ||
        !check(transfer.bandCount == kAcousticBands,
               "microphone transfer curve has the wrong band count") ||
        !check(transfer.bandCenterHz[0] > 30.0f &&
               transfer.bandCenterHz[kAcousticBands - 1] > 8000.0f,
               "microphone transfer curve frequencies are invalid"))
        return 1;

    // Pre-cancelled analysis must fail without leaving the reader at an
    // unpredictable offset or returning a partially populated model.
    std::atomic<bool> cancelled{true};
    AcousticEventModel cancelledModel;
    const bool cancelledResult = analyzeAcousticEvent(
        *referenceReader, cancelledModel, analysisError, &cancelled);
    if (!check(!cancelledResult && analysisError.code == "cancelled",
               "event analyzer ignored cancellation"))
        return 1;

    referenceReader.reset();
    targetReader.reset();
    std::filesystem::remove_all(root, filesystemError);
    std::cout << "Native acoustic event and microphone analysis smoke test passed.\n";
    return 0;
}
