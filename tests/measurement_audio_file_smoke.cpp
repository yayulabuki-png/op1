#include "src/measurement/AudioFile.h"
#include "src/measurement/SignalAnalysis.h"
#include "src/measurement/SpectralAnalysis.h"
#include "src/measurement/NoteAnalysis.h"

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

void writeLe16(std::ostream& stream, std::uint16_t value) {
    const char bytes[2] = {
        static_cast<char>(value & 0xffu),
        static_cast<char>((value >> 8) & 0xffu)
    };
    stream.write(bytes, sizeof(bytes));
}

void writeLe32(std::ostream& stream, std::uint32_t value) {
    const char bytes[4] = {
        static_cast<char>(value & 0xffu),
        static_cast<char>((value >> 8) & 0xffu),
        static_cast<char>((value >> 16) & 0xffu),
        static_cast<char>((value >> 24) & 0xffu)
    };
    stream.write(bytes, sizeof(bytes));
}

bool writeWave(const std::filesystem::path& path, std::uint16_t formatTag,
               std::uint16_t bitsPerSample, std::uint32_t frames) {
    constexpr std::uint16_t channels = 1;
    constexpr std::uint32_t sampleRate = 48000;
    const std::uint16_t bytesPerSample = bitsPerSample / 8;
    const std::uint16_t blockAlign = channels * bytesPerSample;
    const std::uint32_t dataBytes = frames * blockAlign;

    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    if (!stream)
        return false;
    stream.write("RIFF", 4);
    writeLe32(stream, 36u + dataBytes);
    stream.write("WAVE", 4);
    stream.write("fmt ", 4);
    writeLe32(stream, 16);
    writeLe16(stream, formatTag);
    writeLe16(stream, channels);
    writeLe32(stream, sampleRate);
    writeLe32(stream, sampleRate * blockAlign);
    writeLe16(stream, blockAlign);
    writeLe16(stream, bitsPerSample);
    stream.write("data", 4);
    writeLe32(stream, dataBytes);

    for (std::uint32_t frame = 0; frame < frames; ++frame) {
        if (formatTag == 1 && bitsPerSample == 16) {
            const double phase = 2.0 * 3.14159265358979323846 *
                440.0 * static_cast<double>(frame) / sampleRate;
            const auto sample = static_cast<std::int16_t>(
                std::lround(std::sin(phase) * 0.6 * 32767.0));
            writeLe16(stream, static_cast<std::uint16_t>(sample));
        } else {
            // A-law/μ-law fixture bytes are not interpreted by the test;
            // the reader must reject the companded subtype before analysis.
            stream.put(static_cast<char>(0xff));
        }
    }
    return stream.good();
}

int fail(const std::string& message) {
    std::cerr << "measurement audio test failed: " << message << '\n';
    return 1;
}

bool check(bool condition, const std::string& message) {
    if (!condition)
        std::cerr << "measurement audio test failed: " << message << '\n';
    return condition;
}

} // namespace

int main() {
    using fmvst::measurement::AudioEncoding;
    using fmvst::measurement::AudioFileError;
    using fmvst::measurement::AudioFileReader;

    const auto root = std::filesystem::temp_directory_path() /
        L"pure-piano-native-measurement-audio";
    std::error_code filesystemError;
    std::filesystem::remove_all(root, filesystemError);
    std::filesystem::create_directories(root, filesystemError);
    if (filesystemError)
        return fail("could not create temporary test folder");

    const auto wavePath = root / L"피아노-440.wav";
    const auto compandedPath = root / L"companded-ulaw.wav";
    const auto fakeMp3Path = root / L"not-really-mp3.mp3";
    const auto ncwPath = root / L"unsupported-sample.ncw";

    if (!writeWave(wavePath, 1, 16, 4800))
        return fail("could not write PCM16 WAV fixture");
    if (!writeWave(compandedPath, 7, 8, 256))
        return fail("could not write μ-law WAV fixture");
    if (!writeWave(fakeMp3Path, 1, 16, 128))
        return fail("could not write extension-validation fixture");

    AudioFileError error;
    auto reader = AudioFileReader::open(wavePath, error);
    if (!check(reader != nullptr, "PCM16 WAV was not opened: " + error.message))
        return 1;

    const auto& info = reader->info();
    AudioSummary summary;
    SignalAnalysisError analysisError;
    std::vector<SignalAnalysisProgress> analysisEvents;
    if (!summarizeAudio(*reader, summary, analysisError, nullptr,
            [&analysisEvents](const SignalAnalysisProgress& event) {
                analysisEvents.push_back(event);
            }))
        return fail("streaming audio summary failed: " + analysisError.message);
    if (!check(summary.sampleRms > 0.38 && summary.sampleRms < 0.46,
               "streaming summary RMS is outside the expected sine-wave range") ||
        !check(summary.audioPeak > 0.55 && summary.audioPeak < 0.65,
               "streaming summary peak is incorrect") ||
        !check(summary.clippingFraction == 0.0,
               "unclipped PCM source was flagged as clipped") ||
        !check(summary.analysisChannel == AnalysisChannel::Mono,
               "mono source selected the wrong analysis channel"))
        return 1;

    FrameEnvelope envelope;
    if (!computeFrameRms(*reader, summary.analysisChannel, envelope, analysisError,
            2.5, nullptr,
            [&analysisEvents](const SignalAnalysisProgress& event) {
                analysisEvents.push_back(event);
            }))
        return fail("streaming frame RMS failed: " + analysisError.message);
    if (!check(envelope.frameSamples == 120,
               "2.5 ms RMS frame length is incorrect") ||
        !check(envelope.rms.size() == 40,
               "frame RMS did not include the expected complete frame count") ||
        !check(onsetFromEnvelope(envelope) == 0.0,
               "onset of a signal active at frame zero was not detected"))
        return 1;
    const auto sampledEnvelope = sampleEnvelopeCurve(
        envelope, 0.0, {0.0, 0.025, 0.075});
    if (!check(sampledEnvelope.size() == 3 &&
               sampledEnvelope[1] > 0.0 && sampledEnvelope[2] > 0.0,
               "envelope interpolation did not return measured levels"))
        return 1;
    const double decay = decayFitT20(envelope, 10);
    if (!check(std::isfinite(decay) && decay >= 0.15 && decay <= 18.0,
               "T20 estimator returned an invalid range"))
        return 1;

    SpectralProfile spectrum;
    if (!computeSpectrum(*reader, AnalysisChannel::Mono, 0.05, 0.08,
                         spectrum, analysisError))
        return fail("native FFT spectrum failed: " + analysisError.message);
    SpectralPeak fundamental;
    if (!check(spectrum.amplitude.size() >= 8193,
               "FFT did not produce the expected one-sided spectrum") ||
        !check(peakInBand(spectrum, 440.0, 10.0, fundamental),
               "440 Hz fundamental was not found in its spectral band") ||
        !check(std::abs(fundamental.frequencyHz - 440.0) < 3.0,
               "parabolic FFT peak interpolation is inaccurate"))
        return 1;

    double refinedHz = 0.0;
    if (!refineFrequencyPeak(*reader, AnalysisChannel::Mono, spectrum,
                             fundamental.frequencyHz, refinedHz, 30.0, 5,
                             &analysisError))
        return fail("native frequency refinement failed: " + analysisError.message);
    if (!check(std::abs(refinedHz - 440.0) < 0.5,
               "direct-DFT frequency refinement did not converge near 440 Hz"))
        return 1;

    double phase = 0.0;
    if (!phaseAtFrequency(*reader, AnalysisChannel::Mono, 0.01, 0.09,
                          refinedHz, 0.05, phase, analysisError))
        return fail("native phase analysis failed: " + analysisError.message);
    if (!check(std::isfinite(phase) && phase >= -3.141593 && phase <= 3.141593,
               "phase analysis returned a value outside [-pi, pi]"))
        return 1;

    const auto unison = twoPeakSpread(spectrum, 440.0, 10.0);
    if (!check(!unison.found,
               "pure sine fixture was incorrectly reported as a unison split"))
        return 1;

    StableNoteAnalysis noteAnalysis;
    NoteAnalysisError noteError;
    std::vector<NoteAnalysisProgress> noteEvents;
    if (!analyzeStablePianoNote(*reader, 69, 96, noteAnalysis, noteError,
            nullptr, [&noteEvents](const NoteAnalysisProgress& event) {
                noteEvents.push_back(event);
            }))
        return fail("native stable note analysis failed: " + noteError.message);
    if (!check(noteAnalysis.stableAnalysisComplete &&
               noteAnalysis.timeTrajectoryComplete &&
               noteAnalysis.noiseAnalysisComplete &&
               !noteAnalysis.bodyAnalysisComplete,
               "native analyzer did not expose trajectory/noise completion state") ||
        !check(std::abs(noteAnalysis.pitchCents) < 0.5,
               "native piano pitch estimate is outside the 440 Hz tolerance") ||
        !check(noteAnalysis.detectedPartialCount > 0 &&
               noteAnalysis.partials[0].detected,
               "native piano analyzer did not detect the fundamental partial") ||
        !check(noteAnalysis.searchablePartialCount >=
               noteAnalysis.detectedPartialCount,
               "partial search counters are inconsistent") ||
        !check(noteAnalysis.partials[0].trajectory.amplitude[0] > 0.0,
               "native fundamental time trajectory was not measured") ||
        !check(noteAnalysis.partials[0].trajectory.frequencyRatio[0] > 0.99 &&
               noteAnalysis.partials[0].trajectory.frequencyRatio[0] < 1.01,
               "native partial time-frequency ratio is outside tolerance") ||
        !check(noteAnalysis.partials[0].stableRatio > 0.99 &&
               noteAnalysis.partials[0].stableRatio < 1.01,
               "stable fundamental ratio is outside tolerance") ||
        !check(noteAnalysis.partials[0].unisonLevel == 0.0,
               "pure sine fixture was reported as a stable unison pair") ||
        !check(!noteEvents.empty() &&
               noteEvents.back().stage == "Partial and noise trajectories complete",
               "native note analyzer did not publish final progress"))
        return 1;

    if (!check(!analysisEvents.empty() &&
               analysisEvents.back().stage == "Frame RMS complete",
               "native analysis did not publish its terminal progress stage"))
        return 1;

    if (!check(info.frames == 4800, "incorrect WAV frame count") ||
        !check(info.sampleRate == 48000, "incorrect WAV sample rate") ||
        !check(info.channels == 1, "incorrect WAV channel count") ||
        !check(info.bitsPerSample == 16, "incorrect WAV bit depth") ||
        !check(info.encoding == AudioEncoding::Pcm16, "incorrect PCM encoding"))
        return 1;

    constexpr std::uint64_t blockFrames = 257;
    std::vector<double> samples(static_cast<std::size_t>(blockFrames));
    std::uint64_t framesRead = 0;
    if (!reader->readFrames(samples.data(), blockFrames, framesRead, error))
        return fail("could not decode PCM block: " + error.message);
    if (!check(framesRead == blockFrames, "short read before end-of-file") ||
        !check(reader->tellFrame() == blockFrames, "reader frame cursor did not advance"))
        return 1;

    double peak = 0.0;
    double sumSquares = 0.0;
    for (double value : samples) {
        if (!check(std::isfinite(value), "decoder returned a non-finite sample"))
            return 1;
        peak = std::max(peak, std::abs(value));
        sumSquares += value * value;
    }
    const double rms = std::sqrt(sumSquares / samples.size());
    if (!check(peak > 0.55 && peak < 0.65, "PCM conversion did not normalize to [-1, 1]") ||
        !check(rms > 0.30 && rms < 0.55, "decoded sine-wave RMS is outside expected range"))
        return 1;

    if (!reader->seekFrame(0, error))
        return fail("could not seek to the start: " + error.message);
    if (!check(reader->tellFrame() == 0, "seek did not update frame cursor"))
        return 1;
    if (!reader->readFrames(samples.data(), blockFrames, framesRead, error) ||
        !check(framesRead == blockFrames, "read after seek failed"))
        return 1;

    if (!reader->seekFrame(info.frames, error))
        return fail("could not seek to end-of-file: " + error.message);
    if (!reader->readFrames(samples.data(), blockFrames, framesRead, error) ||
        !check(framesRead == 0, "read at end-of-file returned unexpected frames"))
        return 1;

    if (reader->readFrames(nullptr, 1, framesRead, error) ||
        !check(error.code == "invalid-read-buffer", "null read buffer was not diagnosed"))
        return 1;

    reader.reset();
    auto cancelledReader = AudioFileReader::open(wavePath, error);
    if (!cancelledReader)
        return fail("could not reopen WAV for cancellation test");
    std::atomic<bool> cancelAnalysis {true};
    AudioSummary cancelledSummary;
    SignalAnalysisError cancelledError;
    if (!check(!summarizeAudio(*cancelledReader, cancelledSummary,
                              cancelledError, &cancelAnalysis) &&
               cancelledError.code == "cancelled",
               "pre-cancelled acoustic analysis did not stop cleanly"))
        return 1;

    auto companded = AudioFileReader::open(compandedPath, error);
    if (!check(companded == nullptr, "μ-law audio was accepted for precision measurement") ||
        !check(error.code == "unsupported-audio-encoding" ||
               error.code == "audio-header-invalid",
               "μ-law rejection did not return a useful error"))
        return 1;

    auto fakeMp3 = AudioFileReader::open(fakeMp3Path, error);
    if (!check(fakeMp3 == nullptr, "unsupported MP3 extension was accepted") ||
        !check(error.code == "unsupported-extension",
               "unsupported extension did not return a useful error"))
        return 1;

    auto ncw = AudioFileReader::open(ncwPath, error);
    if (!check(ncw == nullptr, "NCW bypassed its dedicated decoder") ||
        !check(error.code == "native-ncw-not-ported",
               "NCW limitation was not explicitly diagnosed"))
        return 1;

    std::filesystem::remove_all(root, filesystemError);
    std::cout << "Native measurement audio reader smoke test passed.\n";
    return 0;
}
