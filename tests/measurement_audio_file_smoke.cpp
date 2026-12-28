#include "src/measurement/AudioFile.h"
#include "src/measurement/SignalAnalysis.h"
#include "src/measurement/SpectralAnalysis.h"
#include "src/measurement/NoteAnalysis.h"
#include "src/measurement/PresetWriter.h"
#include "src/measurement/Sha256.h"
#include "src/engine/PresetFile.h"

#include <FLAC/stream_encoder.h>

#include <cstdio>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <iterator>
#include <string>
#include <utility>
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

void writeBe16(std::ostream& stream, std::uint16_t value) {
    const char bytes[2] = {
        static_cast<char>((value >> 8) & 0xffu),
        static_cast<char>(value & 0xffu)
    };
    stream.write(bytes, sizeof(bytes));
}

void writeBe32(std::ostream& stream, std::uint32_t value) {
    const char bytes[4] = {
        static_cast<char>((value >> 24) & 0xffu),
        static_cast<char>((value >> 16) & 0xffu),
        static_cast<char>((value >> 8) & 0xffu),
        static_cast<char>(value & 0xffu)
    };
    stream.write(bytes, sizeof(bytes));
}

std::uint32_t readLe32(std::istream& stream) {
    unsigned char bytes[4] {};
    stream.read(reinterpret_cast<char*>(bytes), sizeof(bytes));
    return static_cast<std::uint32_t>(bytes[0]) |
        (static_cast<std::uint32_t>(bytes[1]) << 8) |
        (static_cast<std::uint32_t>(bytes[2]) << 16) |
        (static_cast<std::uint32_t>(bytes[3]) << 24);
}

bool writeFlacFixture(const std::filesystem::path& path,
                      const std::vector<FLAC__int32>& source,
                      std::uint32_t bitsPerSample,
                      std::uint32_t channels = 1) {
    if (source.empty() || source.size() > 2000000u ||
        (channels != 1u && channels != 2u) ||
        source.size() % channels != 0u ||
        source.size() / channels > std::numeric_limits<std::uint32_t>::max())
        return false;
#if defined(_WIN32)
    std::FILE* file = _wfopen(path.c_str(), L"w+b");
#else
    std::FILE* file = std::fopen(path.c_str(), "w+b");
#endif
    if (file == nullptr)
        return false;

    FLAC__StreamEncoder* encoder = FLAC__stream_encoder_new();
    if (encoder == nullptr) {
        std::fclose(file);
        return false;
    }
    const auto frameCount = static_cast<std::uint32_t>(
        source.size() / channels);
    const bool configured =
        FLAC__stream_encoder_set_channels(encoder, channels) &&
        FLAC__stream_encoder_set_bits_per_sample(encoder, bitsPerSample) &&
        FLAC__stream_encoder_set_sample_rate(encoder, 48000) &&
        FLAC__stream_encoder_set_blocksize(encoder, 4096) &&
        FLAC__stream_encoder_set_compression_level(encoder, 5) &&
        FLAC__stream_encoder_set_total_samples_estimate(
            encoder, static_cast<FLAC__uint64>(frameCount));
    if (!configured) {
        FLAC__stream_encoder_delete(encoder);
        std::fclose(file);
        return false;
    }

    const auto initStatus =
        FLAC__stream_encoder_init_FILE(encoder, file, nullptr, nullptr);
    if (initStatus != FLAC__STREAM_ENCODER_INIT_STATUS_OK) {
        FLAC__stream_encoder_delete(encoder);
        std::fclose(file);
        return false;
    }

    std::vector<FLAC__int32> pcm(source.begin(), source.end());
    const bool encoded = FLAC__stream_encoder_process_interleaved(
        encoder, pcm.data(), frameCount);
    const bool finished = FLAC__stream_encoder_finish(encoder);
    FLAC__stream_encoder_delete(encoder);
    return encoded && finished;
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

bool writePcm8ContainerFixture(
    const std::filesystem::path& path, bool auContainer,
    const std::vector<std::uint8_t>& rawSamples) {
    if (rawSamples.empty() ||
        rawSamples.size() > std::numeric_limits<std::uint32_t>::max())
        return false;

    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    if (!stream)
        return false;

    constexpr std::uint32_t sampleRate = 48000;
    const auto dataBytes = static_cast<std::uint32_t>(rawSamples.size());
    if (auContainer) {
        // AU encoding 2 is signed 8-bit linear PCM, stored as big-endian
        // metadata followed by the original two's-complement sample bytes.
        stream.write(".snd", 4);
        writeBe32(stream, 24u);
        writeBe32(stream, dataBytes);
        writeBe32(stream, 2u);
        writeBe32(stream, sampleRate);
        writeBe32(stream, 1u);
    } else {
        // WAVE format tag 1 / 8-bit PCM is unsigned and centered at 0x80.
        stream.write("RIFF", 4);
        writeLe32(stream, 36u + dataBytes);
        stream.write("WAVE", 4);
        stream.write("fmt ", 4);
        writeLe32(stream, 16u);
        writeLe16(stream, 1u);
        writeLe16(stream, 1u);
        writeLe32(stream, sampleRate);
        writeLe32(stream, sampleRate);
        writeLe16(stream, 1u);
        writeLe16(stream, 8u);
        stream.write("data", 4);
        writeLe32(stream, dataBytes);
    }

    for (const std::uint8_t raw : rawSamples) {
        const unsigned char byte = raw;
        stream.write(reinterpret_cast<const char*>(&byte), 1);
    }
    return stream.good();
}

bool writeAiffPcm8Fixture(
    const std::filesystem::path& path,
    const std::vector<std::uint8_t>& rawSamples) {
    if (rawSamples.empty() ||
        rawSamples.size() > std::numeric_limits<std::uint32_t>::max())
        return false;

    const auto dataBytes = static_cast<std::uint32_t>(rawSamples.size());
    const auto paddingBytes = dataBytes & 1u;
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    if (!stream)
        return false;

    // AIFF stores 8-bit linear PCM as signed two's-complement samples.
    // The 80-bit extended value below is the exact representation of 48 kHz.
    static constexpr unsigned char sampleRate80[10] = {
        0x40, 0x0e, 0xbb, 0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
    };
    stream.write("FORM", 4);
    writeBe32(stream, 46u + dataBytes + paddingBytes);
    stream.write("AIFF", 4);
    stream.write("COMM", 4);
    writeBe32(stream, 18u);
    writeBe16(stream, 1u);
    writeBe32(stream, dataBytes);
    writeBe16(stream, 8u);
    stream.write(reinterpret_cast<const char*>(sampleRate80),
                 sizeof(sampleRate80));
    stream.write("SSND", 4);
    writeBe32(stream, 8u + dataBytes);
    writeBe32(stream, 0u); // offset
    writeBe32(stream, 0u); // block size

    for (const std::uint8_t raw : rawSamples) {
        const unsigned char byte = raw;
        stream.write(reinterpret_cast<const char*>(&byte), 1);
    }
    if (paddingBytes != 0)
        stream.put('\0');
    return stream.good();
}

bool writeStereoAnalysisWave(const std::filesystem::path& path) {
    constexpr std::uint16_t channels = 2;
    constexpr std::uint16_t bitsPerSample = 16;
    constexpr std::uint32_t sampleRate = 48000;
    constexpr std::uint32_t frames = 72000; // 1.5 seconds
    constexpr std::uint16_t bytesPerSample = bitsPerSample / 8;
    constexpr std::uint16_t blockAlign = channels * bytesPerSample;
    constexpr std::uint32_t dataBytes = frames * blockAlign;

    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    if (!stream)
        return false;
    stream.write("RIFF", 4);
    writeLe32(stream, 36u + dataBytes);
    stream.write("WAVE", 4);
    stream.write("fmt ", 4);
    writeLe32(stream, 16);
    writeLe16(stream, 1); // PCM
    writeLe16(stream, channels);
    writeLe32(stream, sampleRate);
    writeLe32(stream, sampleRate * blockAlign);
    writeLe16(stream, blockAlign);
    writeLe16(stream, bitsPerSample);
    stream.write("data", 4);
    writeLe32(stream, dataBytes);

    for (std::uint32_t frame = 0; frame < frames; ++frame) {
        const double time = static_cast<double>(frame) / sampleRate;
        const double tone = std::sin(
            2.0 * 3.14159265358979323846 * 55.0 * time);
        // The right channel is stronger before 450 ms and weaker afterwards.
        // A pitch-dependent 0.873 s window centered near 611 ms includes the
        // early energy; a fixed 240 ms window sees only the weaker segment.
        const double left = 0.18 * tone;
        const double right = (time < 0.45 ? 0.90 : 0.12) * tone;
        writeLe16(stream, static_cast<std::uint16_t>(
            static_cast<std::int16_t>(std::lround(left * 32767.0))));
        writeLe16(stream, static_cast<std::uint16_t>(
            static_cast<std::int16_t>(std::lround(right * 32767.0))));
    }
    return stream.good();
}

bool writeNcwFixture(const std::filesystem::path& path,
                     const std::vector<std::int16_t>& source,
                     bool deltaEncoded = false) {
    constexpr std::uint16_t channels = 1;
    constexpr std::uint16_t depth = 16;
    constexpr std::uint32_t sampleRate = 48000;
    constexpr std::uint32_t blockFrames = 512;
    constexpr std::uint32_t blockBytes = 16 + blockFrames * 2;
    if (source.empty() || source.size() > 4 * blockFrames)
        return false;
    const std::uint32_t frames = static_cast<std::uint32_t>(source.size());
    const std::uint32_t blocks = (frames + blockFrames - 1) / blockFrames;
    const std::uint32_t tableOffset = 120;
    const std::uint32_t dataOffset = tableOffset + (blocks + 1) * 4;
    const std::uint32_t dataSize = blocks * blockBytes;

    std::array<unsigned char, 120> header {};
    const unsigned char signature[8] = {
        0x01, 0xa8, 0x9e, 0xd6, 0x31, 0x01, 0x00, 0x00
    };
    std::copy(std::begin(signature), std::end(signature), header.begin());
    auto put16 = [&header](std::size_t offset, std::uint16_t value) {
        header[offset] = static_cast<unsigned char>(value & 0xffu);
        header[offset + 1] = static_cast<unsigned char>((value >> 8) & 0xffu);
    };
    auto put32 = [&header](std::size_t offset, std::uint32_t value) {
        for (unsigned i = 0; i < 4; ++i)
            header[offset + i] = static_cast<unsigned char>((value >> (8u * i)) & 0xffu);
    };
    put16(8, channels);
    put16(10, depth);
    put32(12, sampleRate);
    put32(16, frames);
    put32(20, tableOffset);
    put32(24, dataOffset);
    put32(28, dataSize);
    put32(32, 0);

    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    if (!stream)
        return false;
    stream.write(reinterpret_cast<const char*>(header.data()),
                 static_cast<std::streamsize>(header.size()));
    for (std::uint32_t i = 0; i <= blocks; ++i)
        writeLe32(stream, i * blockBytes);
    for (std::uint32_t block = 0; block < blocks; ++block) {
        std::array<std::int16_t, blockFrames> samples {};
        const std::size_t first = static_cast<std::size_t>(block) * blockFrames;
        const std::size_t count = std::min<std::size_t>(
            blockFrames, source.size() - first);
        std::copy_n(source.begin() + static_cast<std::ptrdiff_t>(first),
                    count, samples.begin());

        const unsigned char blockSignature[4] = {0x16, 0x0c, 0x9a, 0x3e};
        stream.write(reinterpret_cast<const char*>(blockSignature), 4);
        writeLe32(stream, static_cast<std::uint32_t>(
            static_cast<std::int32_t>(samples.front())));
        writeLe16(stream, static_cast<std::uint16_t>(
            static_cast<std::int16_t>(deltaEncoded ? 16 : -16)));
        writeLe16(stream, 0);
        writeLe32(stream, 0);
        if (deltaEncoded) {
            for (std::size_t i = 0; i < samples.size(); ++i) {
                const std::int32_t next = i + 1 < samples.size()
                    ? samples[i + 1] : samples[i];
                const std::int32_t delta =
                    next - static_cast<std::int32_t>(samples[i]);
                if (delta < std::numeric_limits<std::int16_t>::min() ||
                    delta > std::numeric_limits<std::int16_t>::max())
                    return false;
                writeLe16(stream, static_cast<std::uint16_t>(
                    static_cast<std::int16_t>(delta)));
            }
        } else {
            for (std::int16_t sample : samples)
                writeLe16(stream, static_cast<std::uint16_t>(sample));
        }
    }
    return stream.good();
}

bool writeNcwRawFixture(const std::filesystem::path& path,
                        std::uint16_t channels,
                        std::uint16_t depth,
                        std::uint32_t sampleRate,
                        const std::vector<std::vector<std::uint32_t>>& source,
                        bool floatingPoint = false,
                        bool midSide = false,
                        bool deltaEncoded = false,
                        std::uint32_t deltaWidth = 16) {
    constexpr std::uint32_t blockFrames = 512;
    if ((channels != 1 && channels != 2) ||
        (depth != 16 && depth != 24 && depth != 32) ||
        sampleRate == 0 || source.size() != channels ||
        (floatingPoint && depth != 32) ||
        (deltaEncoded && (deltaWidth < 2 || deltaWidth > 32)) ||
        source.empty() || source.front().empty() ||
        source.front().size() > 4 * blockFrames)
        return false;
    const std::size_t frames = source.front().size();
    for (const auto& channel : source) {
        if (channel.size() != frames)
            return false;
    }

    const std::uint32_t packedBits = deltaEncoded ? deltaWidth : depth;
    const std::uint32_t packedPayloadBytes =
        blockFrames * packedBits / 8u;
    const std::uint32_t blocks = static_cast<std::uint32_t>(
        (frames + blockFrames - 1) / blockFrames);
    const std::uint32_t tableOffset = 120;
    const std::uint32_t channelBlockBytes =
        16u + packedPayloadBytes;
    const std::uint32_t groupBytes = channels * channelBlockBytes;
    const std::uint32_t dataOffset =
        tableOffset + (blocks + 1u) * 4u;
    const std::uint32_t dataSize = blocks * groupBytes;

    const auto signedSample = [depth](std::uint32_t raw) {
        if (depth == 16) {
            raw &= 0x0000ffffu;
            return (raw & 0x00008000u) != 0
                ? static_cast<std::int32_t>(raw) - 0x00010000
                : static_cast<std::int32_t>(raw);
        }
        if (depth == 24) {
            raw &= 0x00ffffffu;
            const std::int64_t value = (raw & 0x00800000u) != 0
                ? static_cast<std::int64_t>(raw) - 0x01000000ll
                : static_cast<std::int64_t>(raw);
            return static_cast<std::int32_t>(value);
        }
        std::int32_t value = 0;
        std::memcpy(&value, &raw, sizeof(value));
        return value;
    };

    std::array<unsigned char, 120> header {};
    const unsigned char signature[8] = {
        0x01, 0xa8, 0x9e, 0xd6, 0x31, 0x01, 0x00, 0x00
    };
    std::copy(std::begin(signature), std::end(signature), header.begin());
    auto put16 = [&header](std::size_t offset, std::uint16_t value) {
        header[offset] = static_cast<unsigned char>(value & 0xffu);
        header[offset + 1] = static_cast<unsigned char>((value >> 8) & 0xffu);
    };
    auto put32 = [&header](std::size_t offset, std::uint32_t value) {
        for (unsigned i = 0; i < 4; ++i)
            header[offset + i] =
                static_cast<unsigned char>((value >> (8u * i)) & 0xffu);
    };
    put16(8, channels);
    put16(10, depth);
    put32(12, sampleRate);
    put32(16, static_cast<std::uint32_t>(frames));
    put32(20, tableOffset);
    put32(24, dataOffset);
    put32(28, dataSize);
    put32(32, 0);

    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    if (!stream)
        return false;
    stream.write(reinterpret_cast<const char*>(header.data()),
                 static_cast<std::streamsize>(header.size()));
    for (std::uint32_t block = 0; block <= blocks; ++block)
        writeLe32(stream, block * groupBytes);

    const unsigned char blockSignature[4] = {
        0x16, 0x0c, 0x9a, 0x3e
    };
    for (std::uint32_t block = 0; block < blocks; ++block) {
        const std::size_t firstFrame =
            static_cast<std::size_t>(block) * blockFrames;
        for (std::uint32_t channel = 0; channel < channels; ++channel) {
            const auto sampleAt = [&](std::uint32_t frame) {
                const std::size_t index = firstFrame + frame;
                if (index >= frames)
                    return deltaEncoded
                        ? signedSample(source[channel].back())
                        : std::int32_t{0};
                return signedSample(source[channel][index]);
            };

            stream.write(reinterpret_cast<const char*>(blockSignature), 4);
            const std::uint32_t firstWord = source[channel][firstFrame];
            std::int32_t base = signedSample(firstWord);
            if (floatingPoint)
                std::memcpy(&base, &firstWord, sizeof(base));
            writeLe32(stream, static_cast<std::uint32_t>(base));
            const std::int16_t storedWidth = deltaEncoded
                ? static_cast<std::int16_t>(deltaWidth)
                : -static_cast<std::int16_t>(depth);
            writeLe16(stream, static_cast<std::uint16_t>(storedWidth));
            const std::uint16_t channelFlags = static_cast<std::uint16_t>(
                (floatingPoint ? 0x2u : 0u) | (midSide ? 0x1u : 0u));
            writeLe16(stream, channelFlags);
            writeLe32(stream, 0);

            std::uint64_t deltaAccumulator = 0;
            unsigned deltaAvailable = 0;
            const std::uint64_t deltaMask =
                (std::uint64_t{1} << deltaWidth) - 1u;
            const std::int64_t deltaLower =
                -(std::int64_t{1} << (deltaWidth - 1u));
            const std::int64_t deltaUpper =
                (std::int64_t{1} << (deltaWidth - 1u)) - 1;
            for (std::uint32_t frame = 0; frame < blockFrames; ++frame) {
                const std::size_t index = firstFrame + frame;
                const std::uint32_t raw = index < frames
                    ? source[channel][index] : 0u;
                if (deltaEncoded) {
                    const std::int32_t current = sampleAt(frame);
                    const std::int32_t next = frame + 1u < blockFrames
                        ? sampleAt(frame + 1u) : current;
                    const std::int64_t delta =
                        static_cast<std::int64_t>(next) - current;
                    if (delta < deltaLower || delta > deltaUpper)
                        return false;
                    deltaAccumulator |=
                        (static_cast<std::uint64_t>(delta) & deltaMask)
                        << deltaAvailable;
                    deltaAvailable += deltaWidth;
                    while (deltaAvailable >= 8u) {
                        stream.put(static_cast<char>(deltaAccumulator & 0xffu));
                        deltaAccumulator >>= 8u;
                        deltaAvailable -= 8u;
                    }
                } else if (depth == 16) {
                    writeLe16(stream, static_cast<std::uint16_t>(raw));
                } else if (depth == 24) {
                    const char bytes[3] = {
                        static_cast<char>(raw & 0xffu),
                        static_cast<char>((raw >> 8) & 0xffu),
                        static_cast<char>((raw >> 16) & 0xffu)
                    };
                    stream.write(bytes, sizeof(bytes));
                } else {
                    writeLe32(stream, raw);
                }
            }
            if (deltaEncoded && (deltaAvailable != 0 || deltaAccumulator != 0))
                return false;
        }
    }
    return stream.good();
}

bool writeMutatedCopy(const std::filesystem::path& source,
                      const std::filesystem::path& destination,
                      std::uint64_t offset,
                      const std::vector<unsigned char>& replacement,
                      bool truncateFinalByte = false) {
    std::ifstream input(source, std::ios::binary);
    if (!input)
        return false;
    std::vector<char> bytes(
        (std::istreambuf_iterator<char>(input)),
        std::istreambuf_iterator<char>());
    if (offset > bytes.size() ||
        replacement.size() > bytes.size() - static_cast<std::size_t>(offset))
        return false;
    for (std::size_t i = 0; i < replacement.size(); ++i)
        bytes[static_cast<std::size_t>(offset) + i] =
            static_cast<char>(replacement[i]);
    if (truncateFinalByte) {
        if (bytes.empty())
            return false;
        bytes.pop_back();
    }

    std::ofstream output(destination, std::ios::binary | std::ios::trunc);
    if (!output)
        return false;
    output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    return output.good();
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
    using namespace fmvst::measurement;
    Sha256 sha256;
    const char* knownText = "abc";
    sha256.update(knownText, 3);
    if (!check(sha256.finish() ==
        "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
        "streaming SHA-256 helper failed the standard abc test vector"))
        return 1;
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
    const auto unsigned8WavePath = root / L"pcm-unsigned-8.wav";
    const auto signed8AuPath = root / L"pcm-signed-8.au";
    const auto signed8AiffPath = root / L"pcm-signed-8.aiff";
    std::vector<std::uint8_t> pcm8RawSamples(256);
    for (std::size_t value = 0; value < pcm8RawSamples.size(); ++value)
        pcm8RawSamples[value] = static_cast<std::uint8_t>(value);
    const auto compandedPath = root / L"companded-ulaw.wav";
    const auto fakeMp3Path = root / L"not-really-mp3.mp3";
    const auto flacPath = root / L"lossless-native-16.flac";
    const auto badMd5FlacPath = root / L"lossless-bad-md5.flac";
    const auto flac24Path = root / L"lossless-native-24.flac";
    const auto flac32Path = root / L"lossless-native-32.flac";
    const auto stereoFlacPath = root / L"lossless-stereo-native-24.flac";
    const auto ncwPath = root / L"native-raw.ncw";
    const auto deltaNcwPath = root / L"native-delta.ncw";
    constexpr std::array<std::size_t, 4> ncwBoundaryFrameCounts = {
        1u, 511u, 512u, 513u
    };
    std::array<std::filesystem::path, ncwBoundaryFrameCounts.size()>
        ncwBoundaryPaths {};
    std::array<std::vector<std::int16_t>, ncwBoundaryFrameCounts.size()>
        ncwBoundarySamples {};
    const auto stereo24NcwPath = root / L"native-stereo-24.ncw";
    const auto stereoDelta24NcwPath = root / L"native-stereo-delta-24.ncw";
    const auto stereoDelta24WideNcwPath = root / L"native-stereo-delta-24-wide.ncw";
    const auto stereoDelta7NcwPath = root / L"native-stereo-delta-7.ncw";
    const auto stereoDelta17NcwPath = root / L"native-stereo-delta-17.ncw";
    const auto stereoDelta2NcwPath = root / L"native-stereo-delta-2.ncw";
    const auto stereoDelta31NcwPath = root / L"native-stereo-delta-31.ncw";
    std::vector<std::filesystem::path> allDeltaWidthNcwPaths;
    std::vector<std::vector<std::vector<std::uint32_t>>> allDeltaWidthNcwSamples;
    const auto stereo32NcwPath = root / L"native-stereo-32.ncw";
    const auto stereo32DeltaNcwPath = root / L"native-stereo-delta-32.ncw";
    const auto stereoFloatNcwPath = root / L"native-stereo-float.ncw";
    const auto stereoFloatDeltaNcwPath = root / L"native-stereo-float-delta.ncw";
    const auto nonFiniteFloatNcwPath = root / L"native-non-finite-float.ncw";
    const auto laterNonFiniteFloatNcwPath =
        root / L"native-later-non-finite-float.ncw";
    const auto stereoMidSide24NcwPath = root / L"native-stereo-midside-24.ncw";
    const auto stereoMidSideOverflowNcwPath = root / L"native-stereo-midside-overflow.ncw";
    const auto stereoFloatMidSideNcwPath = root / L"native-stereo-float-midside.ncw";
    const auto mismatchedChannelFlagsNcwPath = root / L"mismatched-channel-flags.ncw";
    const auto changedSampleFormatStagePath = root / L"changed-sample-format-stage.ncw";
    const auto changedSampleFormatNcwPath = root / L"changed-sample-format.ncw";
    const auto changedMidSideChannel0Path = root / L"changed-midside-channel0.ncw";
    const auto changedMidSideNcwPath = root / L"changed-midside-layout.ncw";
    const auto badNcwSignaturePath = root / L"bad-signature.ncw";
    const auto badNcwChannelsPath = root / L"bad-channels.ncw";
    const auto badNcwFormatPath = root / L"bad-format-word.ncw";
    const auto badNcwOffsetsPath = root / L"bad-offsets.ncw";
    const auto outOfRangeNcwOffsetsPath = root / L"out-of-range-offsets.ncw";
    const auto badNcwGroupSizeOffsetsPath = root / L"bad-group-size-offsets.ncw";
    const auto badNcwBlockSignaturePath = root / L"bad-block-signature.ncw";
    const auto truncatedNcwPath = root / L"truncated-data.ncw";
    const auto oversizedNcwPath = root / L"oversized-decoded-data.ncw";
    const auto invalidRateNcwPath = root / L"invalid-sample-rate.ncw";
    const auto emptyNcwPath = root / L"empty-frame-stream.ncw";
    const auto unsupportedDepthNcwPath = root / L"unsupported-bit-depth.ncw";
    const auto badNcwWidthPath = root / L"unsupported-block-width.ncw";
    const auto badNcwWidthOnePath = root / L"unsupported-block-width-one.ncw";
    const auto badNcwWidth33Path = root / L"unsupported-block-width-33.ncw";
    const auto badNcwRawWidthMinus33Path = root / L"unsupported-raw-width-minus-33.ncw";
    const auto badNcwFlagsPath = root / L"unsupported-channel-flags.ncw";
    const auto badSecondBlockNcwPath = root / L"bad-second-block-signature.ncw";
    const auto badSecondBlockSizeHeaderPath =
        root / L"bad-second-block-size-header.ncw";
    const auto badSecondBlockSizeNcwPath =
        root / L"bad-second-block-size.ncw";

    if (!writeWave(wavePath, 1, 16, 4800))
        return fail("could not write PCM16 WAV fixture");
    if (!writePcm8ContainerFixture(
            unsigned8WavePath, false, pcm8RawSamples) ||
        !writePcm8ContainerFixture(
            signed8AuPath, true, pcm8RawSamples) ||
        !writeAiffPcm8Fixture(signed8AiffPath, pcm8RawSamples))
        return fail("could not write WAV unsigned8 / AU signed8 / AIFF signed8 fixtures");
    if (!writeWave(compandedPath, 7, 8, 256))
        return fail("could not write μ-law WAV fixture");
    if (!writeWave(fakeMp3Path, 1, 16, 128))
        return fail("could not write extension-validation fixture");
    // More than one quarter-second block exercises cancellation from
    // inside the streaming checksum callback, not just the preflight check.
    std::vector<FLAC__int32> flacSamples(48000);
    for (std::size_t i = 0; i < flacSamples.size(); ++i)
        flacSamples[i] = static_cast<FLAC__int32>(
            std::lround(18000.0 * std::sin(
                2.0 * 3.14159265358979323846 * 440.0 *
                static_cast<double>(i) / 48000.0)));
    if (!writeFlacFixture(flacPath, flacSamples, 16))
        return fail("could not write native FLAC16 fixture");
    std::vector<FLAC__int32> flac24Samples(1200);
    std::vector<FLAC__int32> flac32Samples(1200);
    for (std::size_t i = 0; i < flac24Samples.size(); ++i) {
        flac24Samples[i] = static_cast<FLAC__int32>(
            -4500000 + static_cast<std::int32_t>(i) * 2500);
        flac32Samples[i] = static_cast<FLAC__int32>(
            -1000000000 + static_cast<std::int32_t>(i) * 1000000);
    }
    if (!writeFlacFixture(flac24Path, flac24Samples, 24))
        return fail("could not write native FLAC24 fixture");
    if (!writeFlacFixture(flac32Path, flac32Samples, 32))
        return fail("could not write native FLAC32 fixture");

    // Exercise native FLAC stereo deinterleaving and a read/seek across the
    // explicitly configured 4096-frame block boundary with distinct channel data.
    constexpr std::size_t stereoFlacFrames = 5003;
    std::vector<FLAC__int32> stereoFlacSamples(stereoFlacFrames * 2u);
    for (std::size_t frame = 0; frame < stereoFlacFrames; ++frame) {
        const double time = static_cast<double>(frame) / 48000.0;
        const auto left = static_cast<FLAC__int32>(std::lround(
            5200000.0 * std::sin(2.0 * 3.14159265358979323846 *
                                 330.0 * time)));
        const auto right = static_cast<FLAC__int32>(std::lround(
            6900000.0 * std::sin(2.0 * 3.14159265358979323846 *
                                 660.0 * time + 0.37)));
        stereoFlacSamples[frame * 2u] = left;
        stereoFlacSamples[frame * 2u + 1u] = right;
    }
    if (!writeFlacFixture(stereoFlacPath, stereoFlacSamples, 24, 2))
        return fail("could not write native stereo FLAC24 fixture");

    std::filesystem::copy_file(
        flacPath, badMd5FlacPath,
        std::filesystem::copy_options::overwrite_existing, filesystemError);
    if (filesystemError)
        return fail("could not create corrupt FLAC MD5 fixture");
    {
        std::fstream corrupt(
            badMd5FlacPath, std::ios::binary | std::ios::in | std::ios::out);
        if (!corrupt)
            return fail("could not open corrupt FLAC MD5 fixture");
        // Native FLAC STREAMINFO starts at byte 8. Its fixed fields occupy
        // 18 bytes; flip one byte in the following 16-byte MD5 signature.
        corrupt.seekg(26, std::ios::beg);
        char md5Byte = 0;
        corrupt.read(&md5Byte, 1);
        if (!corrupt)
            return fail("could not read FLAC STREAMINFO MD5 signature");
        md5Byte ^= 0x01;
        corrupt.seekp(26, std::ios::beg);
        corrupt.write(&md5Byte, 1);
        corrupt.flush();
        if (!corrupt.good())
            return fail("could not corrupt FLAC STREAMINFO MD5 signature");
    }
    std::vector<std::int16_t> ncwSamples(600);
    for (std::size_t i = 0; i < ncwSamples.size(); ++i)
        ncwSamples[i] = static_cast<std::int16_t>(
            static_cast<int>((i * 97u) % 60001u) - 30000);
    if (!writeNcwFixture(ncwPath, ncwSamples))
        return fail("could not write validated raw NCW fixture");

    // Exercise frame counts immediately around the 512-frame block boundary,
    // including a single-frame stream and an exact one-block stream.
    for (std::size_t fixture = 0;
         fixture < ncwBoundaryFrameCounts.size(); ++fixture) {
        const std::size_t frameCount = ncwBoundaryFrameCounts[fixture];
        ncwBoundaryPaths[fixture] = root /
            (L"native-boundary-" + std::to_wstring(frameCount) + L".ncw");
        auto& samples = ncwBoundarySamples[fixture];
        samples.resize(frameCount);
        for (std::size_t frame = 0; frame < frameCount; ++frame) {
            const int value = static_cast<int>(
                (frame * 113u + frameCount * 17u) % 60001u) - 30000;
            samples[frame] = static_cast<std::int16_t>(value);
        }
        if (!writeNcwFixture(ncwBoundaryPaths[fixture], samples))
            return fail("could not write NCW block-boundary fixture for " +
                        std::to_string(frameCount) + " frames");
    }

    // Malformed NCW fixtures exercise the fail-closed checks before and during
    // block decoding. Keep the valid source fixture unchanged for positive tests.
    if (!writeMutatedCopy(ncwPath, badNcwSignaturePath, 0, {0x00}) ||
        !writeMutatedCopy(ncwPath, badNcwChannelsPath, 8, {0x03, 0x00}) ||
        !writeMutatedCopy(ncwPath, badNcwFormatPath, 32,
                          {0x02, 0x00, 0x00, 0x00}) ||
        !writeMutatedCopy(ncwPath, badNcwOffsetsPath, 124,
                          {0x00, 0x00, 0x00, 0x00}) ||
        !writeMutatedCopy(ncwPath, outOfRangeNcwOffsetsPath, 124,
                          {0xff, 0xff, 0xff, 0x7f}) ||
        !writeMutatedCopy(ncwPath, badNcwGroupSizeOffsetsPath, 124,
                          {0x0f, 0x04, 0x00, 0x00}) ||
        !writeMutatedCopy(ncwPath, badNcwBlockSignaturePath, 132,
                          {0x00}) ||
        !writeMutatedCopy(ncwPath, truncatedNcwPath, 0, {}, true) ||
        !writeMutatedCopy(ncwPath, oversizedNcwPath, 16,
                          {0xff, 0xff, 0xff, 0xff}) ||
        !writeMutatedCopy(ncwPath, invalidRateNcwPath, 12,
                          {0x01, 0xb8, 0x0b, 0x00}) ||
        !writeMutatedCopy(ncwPath, emptyNcwPath, 16,
                          {0x00, 0x00, 0x00, 0x00}) ||
        !writeMutatedCopy(ncwPath, unsupportedDepthNcwPath, 10,
                          {0x08, 0x00}) ||
        !writeMutatedCopy(ncwPath, badNcwWidthPath, 140,
                          {0x00, 0x00}) ||
        !writeMutatedCopy(ncwPath, badNcwWidthOnePath, 140,
                          {0x01, 0x00}) ||
        !writeMutatedCopy(ncwPath, badNcwWidth33Path, 140,
                          {0x21, 0x00}) ||
        !writeMutatedCopy(ncwPath, badNcwRawWidthMinus33Path, 140,
                          {0xdf, 0xff}) ||
        !writeMutatedCopy(ncwPath, badNcwFlagsPath, 142,
                          {0x04, 0x00}) ||
        !writeMutatedCopy(ncwPath, badSecondBlockNcwPath, 1172,
                          {0x00}) ||
        // The mono PCM16 stream has 1,040 bytes per encoded block. Shorten
        // the declared data region and terminal offset by one byte so the
        // first block remains valid but the second block's group is truncated.
        !writeMutatedCopy(ncwPath, badSecondBlockSizeHeaderPath, 28,
                          {0x1f, 0x08, 0x00, 0x00}) ||
        !writeMutatedCopy(badSecondBlockSizeHeaderPath,
                          badSecondBlockSizeNcwPath, 128,
                          {0x1f, 0x08, 0x00, 0x00}))
        return fail("could not create malformed NCW regression fixtures");

    std::vector<std::int16_t> deltaSamples(600);
    for (std::size_t i = 0; i < deltaSamples.size(); ++i)
        deltaSamples[i] = static_cast<std::int16_t>(
            -5000 + static_cast<int>(i) * 13);
    if (!writeNcwFixture(deltaNcwPath, deltaSamples, true))
        return fail("could not write validated delta-packed NCW fixture");

    std::vector<std::vector<std::uint32_t>> stereo24(2);
    std::vector<std::vector<std::uint32_t>> stereoDeltaOdd(2);
    std::vector<std::vector<std::uint32_t>> stereoDelta2(2);
    std::vector<std::vector<std::uint32_t>> stereoDelta31(2);
    std::vector<std::vector<std::uint32_t>> stereo32(2);
    std::vector<std::vector<std::uint32_t>> stereoFloat(2);
    std::vector<std::vector<std::uint32_t>> stereoFloatDelta(2);
    std::vector<std::vector<std::uint32_t>> nonFiniteFloat(2);
    std::vector<std::vector<std::uint32_t>> laterNonFiniteFloat(1);
    for (std::int32_t i = 0; i < 520; ++i) {
        const std::int32_t left24 = -4000000 + i * 5000;
        const std::int32_t right24 = 3500000 - i * 4000;
        const std::int32_t left32 = -1000000000 + i * 1000000;
        const std::int32_t right32 = 900000000 - i * 750000;
        stereo24[0].push_back(static_cast<std::uint32_t>(left24) & 0x00ffffffu);
        stereo24[1].push_back(static_cast<std::uint32_t>(right24) & 0x00ffffffu);
        stereo32[0].push_back(static_cast<std::uint32_t>(left32));
        stereo32[1].push_back(static_cast<std::uint32_t>(right32));

        const float leftFloat = static_cast<float>(-0.75 + i * 0.002);
        const float rightFloat = static_cast<float>(0.65 - i * 0.0015);
        std::uint32_t leftBits = 0;
        std::uint32_t rightBits = 0;
        std::memcpy(&leftBits, &leftFloat, sizeof(leftBits));
        std::memcpy(&rightBits, &rightFloat, sizeof(rightBits));
        stereoFloat[0].push_back(leftBits);
        stereoFloat[1].push_back(rightBits);
        nonFiniteFloat[0].push_back(leftBits);
        nonFiniteFloat[1].push_back(rightBits);
    }
    std::int32_t oddLeft = -250000;
    std::int32_t oddRight = 350000;
    for (std::size_t i = 0; i < 520; ++i) {
        stereoDeltaOdd[0].push_back(
            static_cast<std::uint32_t>(oddLeft) & 0x00ffffffu);
        stereoDeltaOdd[1].push_back(
            static_cast<std::uint32_t>(oddRight) & 0x00ffffffu);
        switch (i % 4u) {
        case 0: oddLeft += 31; oddRight -= 63; break;
        case 1: oddLeft -= 47; oddRight += 62; break;
        case 2: oddLeft += 5;  oddRight -= 17; break;
        default: oddLeft -= 2; oddRight += 8; break;
        }
    }
    std::int32_t narrowLeft = 1000;
    std::int32_t narrowRight = 2000;
    for (std::size_t i = 0; i < 520; ++i) {
        stereoDelta2[0].push_back(static_cast<std::uint32_t>(narrowLeft));
        stereoDelta2[1].push_back(static_cast<std::uint32_t>(narrowRight));
        switch (i % 4u) {
        case 0: narrowLeft += 1; narrowRight -= 2; break;
        case 1: narrowLeft -= 2; narrowRight += 1; break;
        case 2: narrowLeft -= 1; narrowRight += 0; break;
        default: narrowLeft += 0; narrowRight -= 1; break;
        }

        const std::int32_t step = static_cast<std::int32_t>(i / 2u);
        const std::int32_t left31 = (i % 2u == 0u)
            ? -1073741824 - step : -1 - step;
        const std::int32_t right31 = (i % 2u == 0u)
            ? 1073741823 - step : -1 - step;
        stereoDelta31[0].push_back(static_cast<std::uint32_t>(left31));
        stereoDelta31[1].push_back(static_cast<std::uint32_t>(right31));
    }
    stereoFloatDelta[0].assign(520, 0x3e800000u); // 0.25f
    stereoFloatDelta[1].assign(520, 0x3f000000u); // 0.5f
    std::uint32_t infinityBits = 0x7f800000u;
    nonFiniteFloat[1][17] = infinityBits;

    // Preserve edge-case IEEE-754 encodings exactly through the NCW float path:
    // signed zero, subnormals, the normal/subnormal boundary, and finite extrema.
    constexpr std::array<std::uint32_t, 7> leftFloatEdges = {
        0x80000000u, // negative zero
        0x00000001u, // smallest positive subnormal
        0x80000001u, // smallest negative subnormal
        0x7f7fffffu, // largest positive finite
        0xff7fffffu, // largest negative finite
        0x00800000u, // smallest positive normal
        0x80800000u  // smallest negative normal
    };
    constexpr std::array<std::uint32_t, 7> rightFloatEdges = {
        0x00000000u, // positive zero
        0x007fffffu, // largest positive subnormal
        0x807fffffu, // largest negative subnormal
        0x3f800000u, // positive one
        0xbf800000u, // negative one
        0x7f000000u, // large finite positive
        0xff000000u  // large finite negative
    };
    for (std::size_t index = 0; index < leftFloatEdges.size(); ++index) {
        stereoFloat[0][index] = leftFloatEdges[index];
        stereoFloat[1][index] = rightFloatEdges[index];
    }
    laterNonFiniteFloat[0].assign(1024, 0x3e000000u); // 0.125f in block 0
    std::fill(laterNonFiniteFloat[0].begin() + 512,
              laterNonFiniteFloat[0].end(), 0x3f000000u); // 0.5f in block 1
    laterNonFiniteFloat[0][512 + 73] = infinityBits;

    std::vector<std::vector<std::uint32_t>> midSideOverflow(2);
    for (std::size_t i = 0; i < 520; ++i) {
        midSideOverflow[0].push_back(7000000u);
        midSideOverflow[1].push_back(2000000u);
    }

    if (!writeNcwRawFixture(stereo24NcwPath, 2, 24, 48000, stereo24) ||
        !writeNcwRawFixture(stereoDelta24NcwPath, 2, 24, 48000,
                            stereo24, false, false, true) ||
        !writeNcwRawFixture(stereoDelta24WideNcwPath, 2, 24, 48000,
                            stereo24, false, false, true, 24) ||
        !writeNcwRawFixture(stereoDelta7NcwPath, 2, 24, 48000,
                            stereoDeltaOdd, false, false, true, 7) ||
        !writeNcwRawFixture(stereoDelta17NcwPath, 2, 24, 48000,
                            stereoDeltaOdd, false, false, true, 17) ||
        !writeNcwRawFixture(stereoDelta2NcwPath, 2, 16, 48000,
                            stereoDelta2, false, false, true, 2) ||
        !writeNcwRawFixture(stereoDelta31NcwPath, 2, 32, 48000,
                            stereoDelta31, false, false, true, 31) ||
        !writeNcwRawFixture(stereo32NcwPath, 2, 32, 96000, stereo32) ||
        !writeNcwRawFixture(stereo32DeltaNcwPath, 2, 32, 96000,
                            stereo32, false, false, true, 32) ||
        !writeNcwRawFixture(stereoFloatNcwPath, 2, 32, 44100,
                            stereoFloat, true) ||
        !writeNcwRawFixture(stereoFloatDeltaNcwPath, 2, 32, 44100,
                            stereoFloatDelta, true, false, true, 32) ||
        !writeNcwRawFixture(nonFiniteFloatNcwPath, 2, 32, 44100,
                            nonFiniteFloat, true) ||
        !writeNcwRawFixture(laterNonFiniteFloatNcwPath, 1, 32, 48000,
                            laterNonFiniteFloat, true) ||
        !writeNcwRawFixture(stereoMidSide24NcwPath, 2, 24, 48000,
                            stereo24, false, true) ||
        !writeNcwRawFixture(stereoMidSideOverflowNcwPath, 2, 24, 48000,
                            midSideOverflow, false, true) ||
        !writeNcwRawFixture(stereoFloatMidSideNcwPath, 2, 32, 44100,
                            stereoFloat, true, true) ||
        // Channel 1 of the first PCM24 block must use the same channel layout.
        !writeMutatedCopy(stereo24NcwPath, mismatchedChannelFlagsNcwPath,
                          1694, {0x01, 0x00}) ||
        // Change both channels to float only in block 2 of a PCM32 stream.
        !writeMutatedCopy(stereo32NcwPath, changedSampleFormatStagePath,
                          4270, {0x02, 0x00}) ||
        !writeMutatedCopy(changedSampleFormatStagePath, changedSampleFormatNcwPath,
                          6334, {0x02, 0x00}) ||
        // The second PCM24 block starts at 132 + 2 * (16 + 512 * 3).
        // Set Mid/Side on both channel headers only in that later block.
        !writeMutatedCopy(stereo24NcwPath, changedMidSideChannel0Path,
                          3246, {0x01, 0x00}) ||
        !writeMutatedCopy(changedMidSideChannel0Path, changedMidSideNcwPath,
                          4798, {0x01, 0x00}))
        return fail("could not write stereo PCM24/PCM32/float32 NCW fixtures");

    // Exercise every documented integer delta width. The left channel alternates
    // the exact signed maximum/minimum delta for that width; the right channel
    // uses a small independent waveform to also check stereo interleaving.
    for (std::uint32_t width = 2; width <= 32; ++width) {
        const std::int64_t deltaLower =
            -(std::int64_t{1} << (width - 1u));
        const std::int64_t deltaUpper =
            (std::int64_t{1} << (width - 1u)) - 1;
        std::vector<std::vector<std::uint32_t>> samples(2);
        std::int32_t left = 0;
        std::int32_t right = 12000;
        for (std::size_t frame = 0; frame < 520; ++frame) {
            samples[0].push_back(static_cast<std::uint32_t>(left));
            samples[1].push_back(static_cast<std::uint32_t>(right));
            if (frame + 1u < 520u) {
                const std::int64_t leftDelta =
                    (frame % 2u == 0u) ? deltaUpper : deltaLower;
                left = static_cast<std::int32_t>(
                    static_cast<std::int64_t>(left) + leftDelta);
                const std::int32_t rightDelta =
                    (frame % 3u == 0u) ? 1 :
                    (frame % 3u == 1u) ? -1 : 0;
                right += rightDelta;
            }
        }
        const auto fixturePath = root /
            ("native-stereo-delta-width-" + std::to_string(width) + ".ncw");
        if (!writeNcwRawFixture(
                fixturePath, 2, 32, 48000, samples,
                false, false, true, width))
            return fail("could not write NCW delta-width fixture for " +
                        std::to_string(width) + " bits");
        allDeltaWidthNcwPaths.push_back(fixturePath);
        allDeltaWidthNcwSamples.push_back(std::move(samples));
    }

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
               "phase analysis returned a value outside [-pi, pi]") ||
        !check(std::abs(std::atan2(std::sin(phase), std::cos(phase))) < 0.15,
               "refined-frequency phase does not match the known 440 Hz reference phase"))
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

    const auto stereoAnalysisPath = root / L"stereo-stable-window.wav";
    if (!writeStereoAnalysisWave(stereoAnalysisPath))
        return fail("could not write stereo stable-window fixture");
    AudioFileError stereoOpenError;
    auto stereoReader = AudioFileReader::open(
        stereoAnalysisPath, stereoOpenError);
    if (!check(stereoReader != nullptr,
               "stereo stable-window WAV was not opened: " +
               stereoOpenError.message))
        return 1;
    StableNoteAnalysis stereoNoteAnalysis;
    NoteAnalysisError stereoNoteError;
    if (!analyzeStablePianoNote(
            *stereoReader, 33, 96, stereoNoteAnalysis, stereoNoteError))
        return fail("stereo stable-window analysis failed: " +
                    stereoNoteError.message);
    if (!check(stereoNoteAnalysis.stableWindowSeconds > 0.80 &&
               stereoNoteAnalysis.stableWindowSeconds < 0.95,
               "low-note stable FFT window was not pitch dependent") ||
        !check(stereoNoteAnalysis.partials[0].detected &&
               stereoNoteAnalysis.partials[0].stereo > 0.03,
               "stable stereo balance did not use the full low-note analysis window"))
        return 1;

    // Repeated note takes are collapsed field-by-field. Phase uses a
    // circular mean so values straddling -pi/+pi remain close to pi.
    std::vector<StableNoteAnalysis> noteTakes;
    noteTakes.reserve(3);
    noteTakes.push_back(noteAnalysis);
    noteTakes.push_back(noteAnalysis);
    noteTakes.push_back(noteAnalysis);
    noteTakes[0].pitchCents = -2.0;
    noteTakes[1].pitchCents = 1.0;
    noteTakes[2].pitchCents = 5.0;
    // One additional partial is seen in only one take. The aggregated count
    // must still describe the union represented by the output partial array.
    noteTakes[1].partials[kNativePartialCount - 1].detected = true;
    ++noteTakes[1].detectedPartialCount;
    // Same array length is not sufficient for body-spectrum aggregation:
    // these takes have different frequency-bin axes and must not be averaged.
    for (auto& take : noteTakes) {
        take.bodySpectrumComplete = true;
        take.bodyFrequenciesHz = {0.0f, 100.0f, 200.0f};
        take.bodyResidual = {0.1f, 0.2f, 0.3f};
        take.bodyResidualLeft = {0.1f, 0.2f, 0.3f};
        take.bodyResidualRight = {0.1f, 0.2f, 0.3f};
    }
    noteTakes[1].bodyFrequenciesHz[1] = 101.0f;
    noteTakes[1].bodyResidual[1] = 0.9f;
    noteTakes[2].bodyFrequenciesHz[1] = 102.0f;
    noteTakes[2].bodyResidual[1] = 0.5f;
    noteTakes[0].envelope[1] = std::numeric_limits<double>::quiet_NaN();
    noteTakes[1].envelope[1] = 0.6;
    noteTakes[2].envelope[1] = 0.8;
    noteTakes[0].sampleRms = 0.2;
    noteTakes[1].sampleRms = 0.4;
    noteTakes[2].sampleRms = 0.3;
    noteTakes[0].envelope[0] = 0.1;
    noteTakes[1].envelope[0] = 0.9;
    noteTakes[2].envelope[0] = 0.5;
    noteTakes[0].partials[0].phaseRadians = 3.10;
    noteTakes[1].partials[0].phaseRadians = -3.10;
    noteTakes[2].partials[0].phaseRadians = 3.12;
    noteTakes[0].partials[0].trajectory.amplitude[0] = 0.2;
    noteTakes[1].partials[0].trajectory.amplitude[0] = 0.8;
    noteTakes[2].partials[0].trajectory.amplitude[0] = 0.4;
    StableNoteAnalysis aggregatedNote;
    NoteAnalysisError aggregationError;
    if (!aggregateNoteTakes(noteTakes, aggregatedNote, aggregationError))
        return fail("native note take aggregation failed: " + aggregationError.message);
    if (!check(aggregatedNote.midi == noteAnalysis.midi &&
               aggregatedNote.velocity == noteAnalysis.velocity &&
               std::abs(aggregatedNote.pitchCents - 1.0) < 1e-9 &&
               std::abs(aggregatedNote.sampleRms - 0.3) < 1e-9 &&
               std::abs(aggregatedNote.envelope[0] - 0.5) < 1e-9 &&
               std::abs(aggregatedNote.envelope[1] - 0.7) < 1e-9 &&
               std::abs(aggregatedNote.partials[0].trajectory.amplitude[0] - 0.4) < 1e-9,
               "native note take aggregation did not compute finite scalar/array medians") ||
        !check(aggregatedNote.partials[kNativePartialCount - 1].detected &&
               aggregatedNote.detectedPartialCount ==
                   static_cast<std::size_t>(std::count_if(
                       aggregatedNote.partials.begin(), aggregatedNote.partials.end(),
                       [](const StablePartial& partial) { return partial.detected; })) &&
               aggregatedNote.bodyFrequenciesHz[1] == 100.0f &&
               std::abs(aggregatedNote.bodyResidual[1] - 0.2f) < 1e-6f,
               "aggregated partial counts or incompatible body-spectrum axes are inconsistent") ||
        !check(std::abs(std::abs(aggregatedNote.partials[0].phaseRadians) -
                        3.14159265358979323846) < 0.05,
               "native note take aggregation averaged phase across the wrong side of the circle") ||
        !check(aggregatedNote.stableAnalysisComplete &&
               aggregatedNote.timeTrajectoryComplete &&
               aggregatedNote.noiseAnalysisComplete &&
               !aggregatedNote.bodyAnalysisComplete,
               "aggregated note take completion flags are incorrect"))
        return 1;

    auto mismatchedTakes = noteTakes;
    ++mismatchedTakes.back().midi;
    StableNoteAnalysis rejectedAggregate;
    if (!check(!aggregateNoteTakes(mismatchedTakes, rejectedAggregate,
                                   aggregationError) &&
               aggregationError.code == "note-take-identity-mismatch",
               "native note take aggregation accepted different MIDI identities"))
        return 1;

    std::vector<StableNoteAnalysis> bodyCorpus(3);
    constexpr std::size_t bodyBins = 8193;
    constexpr double bodyResolution = 48000.0 / 16384.0;
    for (std::size_t sample = 0; sample < bodyCorpus.size(); ++sample) {
        auto& item = bodyCorpus[sample];
        item.midi = 60;
        item.velocity = static_cast<int>(48 + sample * 32);
        item.sampleRate = 48000;
        item.sampleRms = 0.4;
        item.decayT20Seconds = 2.0;
        item.envelope[10] = 1.0;
        item.bodySpectrumComplete = true;
        item.bodyFrequenciesHz.resize(bodyBins);
        item.bodyResidual.assign(bodyBins, 0.0001f);
        item.bodyResidualLeft.assign(bodyBins, 0.0001f);
        item.bodyResidualRight.assign(bodyBins, 0.0001f);
        for (std::size_t bin = 0; bin < bodyBins; ++bin)
            item.bodyFrequenciesHz[bin] =
                static_cast<float>(static_cast<double>(bin) * bodyResolution);
        for (double modeHz : {500.0, 950.0, 1600.0}) {
            const auto bin = static_cast<std::size_t>(
                std::lround(modeHz / bodyResolution));
            item.bodyResidual[bin] = 1.0f;
            item.bodyResidualLeft[bin] = 0.5f;
            item.bodyResidualRight[bin] = 1.0f;
        }
    }
    const BodyModeBank bodyBank = selectBodyModes(bodyCorpus);
    if (!check(bodyBank.selectedFromMeasurements,
               "body mode selection did not use the common residual spectra") ||
        !check(bodyBank.frequenciesHz.size() == kNativeBodyModeCount,
               "body mode bank has an unexpected number of frequencies"))
        return 1;
    for (double expectedMode : {500.0, 950.0, 1600.0}) {
        const bool found = std::any_of(
            bodyBank.frequenciesHz.begin(), bodyBank.frequenciesHz.end(),
            [expectedMode](double actual) {
                return std::abs(actual - expectedMode) < 5.0;
            });
        if (!check(found, "shared body-mode peak was not selected"))
            return 1;
    }
    applyBodyModes(bodyCorpus[0], bodyBank);
    if (!check(bodyCorpus[0].bodyAnalysisComplete,
               "per-note body-mode excitation was not completed") ||
        !check(*std::max_element(bodyCorpus[0].bodyModeAmplitude.begin(),
                                 bodyCorpus[0].bodyModeAmplitude.end()) > 0.0,
               "per-note body-mode excitation is empty") ||
        !check(*std::max_element(bodyCorpus[0].bodyModePan.begin(),
                                 bodyCorpus[0].bodyModePan.end()) > 0.0,
               "per-note body-mode stereo balance was not measured"))
        return 1;

    const BodyModeBank fallbackBodyBank = selectBodyModes({});
    if (!check(!fallbackBodyBank.selectedFromMeasurements &&
               fallbackBodyBank.frequenciesHz.front() == 45.0 &&
               fallbackBodyBank.frequenciesHz.back() == 2200.0,
               "empty body corpus did not return the validated fallback bank") ||
        !check(std::all_of(fallbackBodyBank.decaySeconds.begin(),
                           fallbackBodyBank.decaySeconds.end(),
                           [](double value) {
                               return std::isfinite(value) &&
                                   value >= 0.08 && value <= 0.65;
                           }),
               "fallback body mode bank contains invalid decay constants"))
        return 1;

    const auto presetPath = root / L"native-measured.fmpreset";
    std::vector<StableNoteAnalysis> presetMeasurements {noteAnalysis};
    PresetWriteOptions presetOptions;
    presetOptions.outputPath = presetPath;
    presetOptions.presetName = "Native Test";
    presetOptions.detailedAnalysis = true;
    PresetWriteReport presetReport;
    PresetWriteError presetError;
    if (!writeMeasuredPreset(presetMeasurements, presetOptions,
                             presetReport, presetError))
        return fail("native FMVSTP3 preset writer failed: " + presetError.message);
    if (!check(presetReport.formatVersion == 3 &&
               presetReport.profileCount == 1 &&
               presetReport.keyCount == 1 &&
               presetReport.maximumProfilesPerKey == 1,
               "native preset report has incorrect profile dimensions") ||
        !check(presetReport.bytesWritten ==
               std::filesystem::file_size(presetPath),
               "native preset report file size is incorrect") ||
        !check(presetMeasurements[0].bodyAnalysisComplete,
               "preset writer did not apply the shared body mode bank"))
        return 1;
    {
        std::ifstream audit(presetReport.auditPath, std::ios::binary);
        const std::string auditText(
            (std::istreambuf_iterator<char>(audit)),
            std::istreambuf_iterator<char>());
        if (!check(audit.good() || audit.eof(),
                   "could not read the detailed native audit sidecar") ||
            !check(auditText.find("\"detailed_analysis_schema_version\": 1") != std::string::npos &&
                   auditText.find("\"sample_rms\"") != std::string::npos &&
                   auditText.find("\"envelope_rms_relative_to_sample_rms\"") != std::string::npos &&
                   auditText.find("\"partials\"") != std::string::npos &&
                   auditText.find("\"noise_band_rms_relative_to_sample_rms\"") != std::string::npos &&
                   auditText.find("\"body_mode_excitation\"") != std::string::npos,
                   "detailed native audit omitted analysis arrays needed by corpus comparison"))
            return 1;
    }
    {
        std::ifstream preset(presetPath, std::ios::binary);
        char magic[8] {};
        preset.read(magic, sizeof(magic));
        const char expectedMagic[8] = {
            'F', 'M', 'V', 'S', 'T', 'P', '3', 0
        };
        if (!check(preset.good() &&
                   std::memcmp(magic, expectedMagic, sizeof(magic)) == 0,
                   "native preset does not contain the FMVSTP3 magic"))
            return 1;
        const std::uint32_t version = readLe32(preset);
        const std::uint32_t keys = readLe32(preset);
        const std::uint32_t layers = readLe32(preset);
        const std::uint32_t partials = readLe32(preset);
        const std::uint32_t envelopes = readLe32(preset);
        const std::uint32_t partialPoints = readLe32(preset);
        const std::uint32_t noiseBands = readLe32(preset);
        const std::uint32_t bodyModes = readLe32(preset);
        const std::uint32_t profiles = readLe32(preset);
        if (!check(version == 3 && keys == 88 && layers == 1 &&
                   partials == 128 && envelopes == 27 &&
                   partialPoints == 22 && noiseBands == 10 &&
                   bodyModes == 24 && profiles == 1,
                   "native preset header is incompatible with the runtime loader"))
            return 1;
        const std::uint32_t nameLength = readLe32(preset);
        const std::uint32_t factoryBody = readLe32(preset);
        if (!check(nameLength == std::string("Native Test").size() &&
                   factoryBody == 0,
                   "native preset metadata header is incorrect"))
            return 1;
    }

    {
        std::ifstream runtimePreset(presetPath, std::ios::binary);
        if (!runtimePreset)
            return fail("could not reopen native preset for runtime validation");
        std::vector<char> runtimeBytes(
            (std::istreambuf_iterator<char>(runtimePreset)),
            std::istreambuf_iterator<char>());
        std::string runtimeError;
        const bool runtimeLoaded = fmvst::detail::RuntimePresetStore::loadBytes(
            runtimeBytes.data(), runtimeBytes.size(), &runtimeError);
        if (!check(runtimeLoaded,
                   "runtime loader rejected native FMVSTP3 output: " +
                       (runtimeError.empty() ? std::string("no diagnostic was supplied")
                                             : runtimeError)))
            return 1;
    }


    // V4 serialization round-trips native event and microphone records through
    // the same runtime loader used by Standalone and VST3.
    const auto acousticPresetPath = root / L"native-acoustic-v4.fmpreset";
    PresetWriteOptions acousticOptions = presetOptions;
    acousticOptions.outputPath = acousticPresetPath;

    fmvst::AcousticEventRecord hammer;
    hammer.eventId = fmvst::kAcousticHammer;
    hammer.midi = 69;
    hammer.velocity = 96;
    hammer.variant = 0;
    hammer.model.masterGain = 0.35f;
    hammer.model.onsetDelaySeconds = 0.003f;
    hammer.model.durationSeconds = 0.45f;
    hammer.model.decayT20Seconds = 0.16f;
    hammer.model.envelopeCount = 2;
    hammer.model.envelopeTimes[0] = 0.0f;
    hammer.model.envelopeTimes[1] = 0.004f;
    hammer.model.envelope[0] = 0.2f;
    hammer.model.envelope[1] = 1.0f;
    hammer.model.bandCount = 1;
    hammer.model.bands[0].centerHz = 1450.0f;
    hammer.model.bands[0].gain = 0.6f;
    hammer.model.bands[0].decayT20Seconds = 0.14f;
    hammer.model.bands[0].pan = -0.2f;
    hammer.model.modeCount = 1;
    hammer.model.modes[0].frequencyHz = 2300.0f;
    hammer.model.modes[0].relativeAmplitude = 0.42f;
    hammer.model.modes[0].q = 24.0f;
    hammer.model.modes[0].pan = 0.15f;
    acousticOptions.acousticEvents.push_back(hammer);

    fmvst::AcousticMicrophoneProfile closeMic;
    closeMic.id = "close";
    closeMic.type = "condenser";
    closeMic.model = "native close reference";
    closeMic.directivity = "cardioid";
    closeMic.position = "under lid";
    closeMic.distanceM = 0.28f;
    closeMic.azimuthDeg = 12.0f;
    closeMic.elevationDeg = 18.0f;
    closeMic.reference = true;
    closeMic.transfer.bandCount = 1;
    closeMic.transfer.bandCenterHz[0] = 1000.0f;
    closeMic.transfer.bandGainDb[0] = 0.0f;

    fmvst::AcousticMicrophoneProfile roomMic;
    roomMic.id = "room";
    roomMic.type = "omnidirectional pair";
    roomMic.model = "native room pair";
    roomMic.directivity = "omnidirectional";
    roomMic.position = "room";
    roomMic.distanceM = 3.2f;
    roomMic.reference = false;
    roomMic.transfer.relativeGainDb = -5.5f;
    roomMic.transfer.relativeDelayMs = 1.75f;
    roomMic.transfer.bandCount = 2;
    roomMic.transfer.bandCenterHz[0] = 500.0f;
    roomMic.transfer.bandCenterHz[1] = 4000.0f;
    roomMic.transfer.bandGainDb[0] = -2.0f;
    roomMic.transfer.bandGainDb[1] = 3.5f;
    acousticOptions.microphones = {closeMic, roomMic};

    std::vector<StableNoteAnalysis> acousticMeasurements {noteAnalysis};
    PresetWriteReport acousticReport;
    PresetWriteError acousticError;
    if (!writeMeasuredPreset(acousticMeasurements, acousticOptions,
                             acousticReport, acousticError))
        return fail("native FMVSTP4 writer failed: " + acousticError.message);
    if (!check(acousticReport.formatVersion == 4 &&
               acousticReport.profileCount == 1 &&
               acousticReport.bytesWritten ==
                   std::filesystem::file_size(acousticPresetPath),
               "native acoustic preset report has incorrect v4 metadata"))
        return 1;

    auto acousticAuditPath = acousticPresetPath;
    acousticAuditPath += ".json";
    std::ifstream acousticAuditStream(acousticAuditPath, std::ios::binary);
    const std::string acousticAudit(
        (std::istreambuf_iterator<char>(acousticAuditStream)),
        std::istreambuf_iterator<char>());
    if (!check(acousticAudit.find(R"("format_version": 4)") != std::string::npos &&
               acousticAudit.find(R"("acoustic_event_count": 1)") != std::string::npos &&
               acousticAudit.find(R"("microphone_profile_count": 2)") != std::string::npos,
               "native v4 JSON audit sidecar has incorrect acoustic record counts"))
        return 1;

    std::ifstream acousticStream(acousticPresetPath, std::ios::binary);
    std::vector<char> acousticBytes(
        (std::istreambuf_iterator<char>(acousticStream)),
        std::istreambuf_iterator<char>());
    const char expectedAcousticMagic[8] = {
        'F', 'M', 'V', 'S', 'T', 'P', '4', 0
    };
    if (!check(acousticBytes.size() > 64 &&
               std::memcmp(acousticBytes.data(), expectedAcousticMagic, 8) == 0,
               "native acoustic preset does not contain the FMVSTP4 signature"))
        return 1;

    fmvst::detail::RuntimePresetStore acousticStore;
    {
        fmvst::detail::RuntimePresetStore::Scope scope(acousticStore);
        std::string loadError;
        if (!fmvst::detail::RuntimePresetStore::loadBytes(
                acousticBytes.data(), acousticBytes.size(), &loadError))
            return fail("runtime loader rejected native FMVSTP4 output: " + loadError);

        auto view = fmvst::detail::RuntimePresetStore::acquire();
        fmvst::AcousticEventModel loadedHammer;
        fmvst::AcousticMicrophoneProfile loadedRoom;
        if (!check(view.findAcousticEvent(
                       fmvst::kAcousticHammer, 69, 96, 0, loadedHammer) &&
                   std::abs(loadedHammer.masterGain - 0.35f) < 1e-5f &&
                   std::abs(loadedHammer.onsetDelaySeconds - 0.003f) < 1e-5f &&
                   loadedHammer.envelopeCount == 2 &&
                   std::abs(loadedHammer.bands[0].centerHz - 1450.0f) < 1e-3f &&
                   std::abs(loadedHammer.modes[0].frequencyHz - 2300.0f) < 1e-3f,
                   "V4 event data changed during native write/read round-trip") ||
            !check(view.microphoneCount() == 2 &&
                   view.referenceMicrophoneIndex() == 0 &&
                   view.microphoneProfile(1, loadedRoom) &&
                   loadedRoom.id == "room" &&
                   std::abs(loadedRoom.transfer.relativeGainDb + 5.5f) < 1e-5f &&
                   std::abs(loadedRoom.transfer.relativeDelayMs - 1.75f) < 1e-5f &&
                   loadedRoom.transfer.bandCount == 2 &&
                   std::abs(loadedRoom.transfer.bandGainDb[1] - 3.5f) < 1e-5f,
                   "V4 microphone data changed during native write/read round-trip"))
            return 1;
    }

    // Malformed duplicate take identities must fail before replacing an output.
    const auto invalidAcousticPath = root / L"invalid-acoustic-v4.fmpreset";
    PresetWriteOptions invalidAcousticOptions = acousticOptions;
    invalidAcousticOptions.outputPath = invalidAcousticPath;
    invalidAcousticOptions.acousticEvents.push_back(hammer);
    std::vector<StableNoteAnalysis> invalidMeasurements {noteAnalysis};
    PresetWriteReport invalidReport;
    PresetWriteError invalidError;
    if (!check(!writeMeasuredPreset(invalidMeasurements, invalidAcousticOptions,
                                    invalidReport, invalidError) &&
               invalidError.code == "acoustic-event-duplicate" &&
               !std::filesystem::exists(invalidAcousticPath),
               "duplicate V4 event identities were not rejected atomically"))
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

    const auto verifyPcm8Container = [&](
        const std::filesystem::path& fixturePath,
        AudioContainer expectedContainer,
        AudioEncoding expectedEncoding,
        bool unsignedSamples) -> bool {
        auto pcm8Reader = AudioFileReader::open(fixturePath, error);
        if (!check(pcm8Reader != nullptr,
                   "reader rejected a supported 8-bit PCM fixture: " +
                       error.message))
            return false;
        const auto& pcm8Info = pcm8Reader->info();
        if (!check(pcm8Info.container == expectedContainer &&
                   pcm8Info.encoding == expectedEncoding &&
                   pcm8Info.bitsPerSample == 8 &&
                   pcm8Info.channels == 1 &&
                   pcm8Info.sampleRate == 48000 &&
                   pcm8Info.frames == pcm8RawSamples.size(),
                   "8-bit PCM container metadata is incorrect"))
            return false;

        std::vector<double> decoded(pcm8RawSamples.size());
        constexpr std::array<std::size_t, 4> chunks = {
            1u, 63u, 129u, 5u
        };
        std::size_t decodedAt = 0;
        std::size_t chunkIndex = 0;
        while (decodedAt < decoded.size()) {
            const std::size_t requested = std::min(
                chunks[chunkIndex % chunks.size()], decoded.size() - decodedAt);
            std::uint64_t chunkFrames = 0;
            if (!pcm8Reader->readFrames(
                    decoded.data() + decodedAt, requested, chunkFrames, error))
                return fail("could not decode 8-bit PCM fixture: " +
                            error.message), false;
            if (!check(chunkFrames == requested,
                       "8-bit PCM chunked read returned a short frame count"))
                return false;
            decodedAt += static_cast<std::size_t>(chunkFrames);
            ++chunkIndex;
        }
        if (!check(pcm8Reader->tellFrame() == decoded.size(),
                   "8-bit PCM reader cursor did not reach the end"))
            return false;

        for (std::size_t index = 0; index < pcm8RawSamples.size(); ++index) {
            const int raw = pcm8RawSamples[index];
            const int signedValue = raw < 128 ? raw : raw - 256;
            const double expected = static_cast<double>(
                unsignedSamples ? raw - 128 : signedValue) / 128.0;
            if (!check(decoded[index] == expected,
                       "8-bit PCM normalization is incorrect for byte " +
                           std::to_string(raw)))
                return false;
        }

        if (!pcm8Reader->seekFrame(127, error))
            return fail("could not seek within 8-bit PCM fixture: " +
                        error.message), false;
        double seekSamples[4] {};
        std::uint64_t seekFrames = 0;
        if (!pcm8Reader->readFrames(seekSamples, 4, seekFrames, error))
            return fail("could not read after 8-bit PCM seek: " +
                        error.message), false;
        for (std::size_t offset = 0; offset < 4; ++offset) {
            const int raw = pcm8RawSamples[127u + offset];
            const int signedValue = raw < 128 ? raw : raw - 256;
            const double expected = static_cast<double>(
                unsignedSamples ? raw - 128 : signedValue) / 128.0;
            if (!check(seekFrames == 4 && seekSamples[offset] == expected,
                       "8-bit PCM seek/read returned incorrect samples"))
                return false;
        }

        if (!pcm8Reader->seekFrame(pcm8RawSamples.size(), error))
            return fail("could not seek to 8-bit PCM EOF: " + error.message), false;
        seekFrames = 99;
        if (!check(pcm8Reader->readFrames(
                       seekSamples, 1, seekFrames, error) &&
                   seekFrames == 0 &&
                   pcm8Reader->tellFrame() == pcm8RawSamples.size(),
                   "8-bit PCM read advanced past EOF"))
            return false;
        if (!check(!pcm8Reader->seekFrame(
                       pcm8RawSamples.size() + 1u, error) &&
                   error.code == "seek-out-of-range" &&
                   pcm8Reader->tellFrame() == pcm8RawSamples.size(),
                   "out-of-range 8-bit PCM seek changed the reader position"))
            return false;
        return true;
    };

    if (!verifyPcm8Container(
            unsigned8WavePath, AudioContainer::Wav,
            AudioEncoding::PcmUnsigned8, true) ||
        !verifyPcm8Container(
            signed8AuPath, AudioContainer::Au,
            AudioEncoding::PcmSigned8, false) ||
        !verifyPcm8Container(
            signed8AiffPath, AudioContainer::Aiff,
            AudioEncoding::PcmSigned8, false))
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

    auto flac = AudioFileReader::open(flacPath, error);
    if (!check(flac != nullptr,
               "native FLAC decoder rejected its fixture: " + error.message))
        return 1;
    if (!check(flac->info().container == AudioContainer::Flac &&
               flac->info().encoding == AudioEncoding::Pcm16 &&
               flac->info().bitsPerSample == 16 &&
               flac->info().sampleRate == 48000 &&
               flac->info().channels == 1 &&
               flac->info().frames == flacSamples.size(),
               "native FLAC STREAMINFO was not reported correctly"))
        return 1;
    std::vector<double> flacDecoded(flacSamples.size());
    if (!flac->readFrames(
            flacDecoded.data(), flacDecoded.size(), framesRead, error))
        return fail("could not decode native FLAC stream: " + error.message);
    if (!check(framesRead == flacSamples.size() &&
               flac->tellFrame() == flacSamples.size(),
               "native FLAC decoder returned an incorrect frame count"))
        return 1;
    for (std::size_t i : {0u, 1u, 127u, 511u, 1023u, 1199u}) {
        const double expected = static_cast<double>(flacSamples[i]) / 32768.0;
        if (!check(std::abs(flacDecoded[i] - expected) < 1e-12,
                   "native FLAC PCM normalization is incorrect at frame " +
                       std::to_string(i)))
            return 1;
    }
    if (!flac->seekFrame(513, error))
        return fail("could not seek within native FLAC stream: " + error.message);
    double flacSeek[3] {};
    if (!flac->readFrames(flacSeek, 3, framesRead, error))
        return fail("could not read after native FLAC seek: " + error.message);
    if (!check(framesRead == 3 &&
               std::abs(flacSeek[0] -
                   static_cast<double>(flacSamples[513]) / 32768.0) < 1e-12 &&
               std::abs(flacSeek[1] -
                   static_cast<double>(flacSamples[514]) / 32768.0) < 1e-12 &&
               std::abs(flacSeek[2] -
                   static_cast<double>(flacSamples[515]) / 32768.0) < 1e-12,
               "native FLAC sample-accurate seek returned incorrect samples"))
        return 1;
    std::atomic<bool> cancelFlacIntegrity{false};
    std::uint64_t cancelledIntegrityFrames = 0;
    const bool cancelledDuringIntegrity = flac->verifyIntegrity(
        error, &cancelFlacIntegrity,
        [&cancelFlacIntegrity, &cancelledIntegrityFrames](
            std::uint64_t processed, std::uint64_t) {
            cancelledIntegrityFrames = processed;
            if (processed != 0)
                cancelFlacIntegrity.store(true, std::memory_order_relaxed);
        });
    if (cancelledDuringIntegrity || error.code != "cancelled" ||
        cancelledIntegrityFrames == 0 ||
        cancelledIntegrityFrames >= flacSamples.size())
        return fail("FLAC whole-stream integrity verification ignored mid-stream cancellation");

    std::uint64_t integrityProgressFrames = 0;
    std::uint64_t integrityProgressTotal = 0;
    if (!flac->verifyIntegrity(
            error, nullptr,
            [&integrityProgressFrames, &integrityProgressTotal](
                std::uint64_t processed, std::uint64_t total) {
                integrityProgressFrames = processed;
                integrityProgressTotal = total;
            }))
        return fail("valid FLAC failed whole-stream MD5 verification: " + error.message);
    if (integrityProgressFrames != flacSamples.size() ||
        integrityProgressTotal != flacSamples.size())
        return fail("FLAC integrity progress did not reach the advertised sample count");
    flac.reset();

    auto badMd5Flac = AudioFileReader::open(badMd5FlacPath, error);
    if (!check(badMd5Flac != nullptr,
               "FLAC with a corrupt MD5 signature should still open: " + error.message))
        return 1;
    if (badMd5Flac->verifyIntegrity(error) ||
        error.code != "flac-md5-mismatch")
        return fail("native FLAC verifier did not reject a corrupt STREAMINFO MD5 signature");
    badMd5Flac.reset();

    const auto verifyFlacDepth = [&](const std::filesystem::path& path,
                                     const std::vector<FLAC__int32>& samples,
                                     std::uint32_t bits,
                                     AudioEncoding expectedEncoding) -> bool {
        auto decodedFile = AudioFileReader::open(path, error);
        if (!check(decodedFile != nullptr,
                   "native FLAC bit-depth decoder rejected fixture: " + error.message))
            return false;
        if (!check(decodedFile->info().bitsPerSample == bits &&
                   decodedFile->info().encoding == expectedEncoding &&
                   decodedFile->info().frames == samples.size(),
                   "native FLAC bit-depth metadata is incorrect"))
            return false;
        std::vector<double> values(samples.size());
        if (!decodedFile->readFrames(
                values.data(), values.size(), framesRead, error)) {
            fail("could not decode FLAC bit-depth fixture: " + error.message);
            return false;
        }
        const double scale = static_cast<double>(std::uint64_t{1} << (bits - 1u));
        for (std::size_t index : {0u, 1u, 127u, 511u, 1023u, 1199u}) {
            if (!check(std::abs(values[index] -
                    static_cast<double>(samples[index]) / scale) < 1e-12,
                    "native FLAC PCM normalization is incorrect for bit depth " +
                        std::to_string(bits)))
                return false;
        }
        return true;
    };
    if (!verifyFlacDepth(flac24Path, flac24Samples, 24, AudioEncoding::Pcm24) ||
        !verifyFlacDepth(flac32Path, flac32Samples, 32, AudioEncoding::Pcm32))
        return 1;

    auto stereoFlac = AudioFileReader::open(stereoFlacPath, error);
    if (!check(stereoFlac != nullptr,
               "native FLAC decoder rejected stereo PCM24 fixture: " +
                   error.message))
        return 1;
    if (!check(stereoFlac->info().container == AudioContainer::Flac &&
               stereoFlac->info().encoding == AudioEncoding::Pcm24 &&
               stereoFlac->info().bitsPerSample == 24 &&
               stereoFlac->info().sampleRate == 48000 &&
               stereoFlac->info().channels == 2 &&
               stereoFlac->info().frames == stereoFlacFrames,
               "native stereo FLAC STREAMINFO was not reported correctly"))
        return 1;

    std::vector<double> stereoFlacDecoded(stereoFlacFrames * 2u);
    constexpr std::array<std::uint64_t, 4> stereoFlacChunks = {
        1u, 4094u, 3u, 905u
    };
    std::uint64_t stereoFlacPosition = 0;
    std::size_t stereoFlacChunk = 0;
    while (stereoFlacPosition < stereoFlacFrames) {
        const auto requested = std::min<std::uint64_t>(
            stereoFlacChunks[stereoFlacChunk % stereoFlacChunks.size()],
            stereoFlacFrames - stereoFlacPosition);
        std::uint64_t received = 0;
        if (!stereoFlac->readFrames(
                stereoFlacDecoded.data() + stereoFlacPosition * 2u,
                requested, received, error))
            return fail("could not chunk-read stereo FLAC fixture: " +
                        error.message);
        if (!check(received == requested,
                   "stereo FLAC reader returned a short non-EOF chunk"))
            return 1;
        stereoFlacPosition += received;
        ++stereoFlacChunk;
    }
    if (!check(stereoFlac->tellFrame() == stereoFlacFrames,
               "stereo FLAC chunk reads ended at the wrong frame"))
        return 1;

    constexpr double stereoFlacScale = 8388608.0;
    for (std::size_t frame : {0u, 1u, 127u, 4094u, 4095u, 4096u, 4999u, 5002u}) {
        for (std::size_t channel = 0; channel < 2u; ++channel) {
            const auto sampleIndex = frame * 2u + channel;
            const double expected =
                static_cast<double>(stereoFlacSamples[sampleIndex]) /
                stereoFlacScale;
            if (!check(std::abs(stereoFlacDecoded[sampleIndex] - expected) <
                           1e-12,
                       "stereo FLAC channel order or PCM24 normalization is "
                       "incorrect at frame " + std::to_string(frame)))
                return 1;
        }
    }

    if (!stereoFlac->seekFrame(4095, error))
        return fail("could not seek to the stereo FLAC frame boundary: " +
                    error.message);
    double stereoFlacBoundary[8] {};
    std::uint64_t stereoFlacBoundaryFrames = 0;
    if (!stereoFlac->readFrames(
            stereoFlacBoundary, 4, stereoFlacBoundaryFrames, error))
        return fail("could not read across the stereo FLAC block boundary: " +
                    error.message);
    if (!check(stereoFlacBoundaryFrames == 4,
               "stereo FLAC boundary read returned an incorrect frame count"))
        return 1;
    for (std::size_t frame = 0; frame < 4u; ++frame) {
        for (std::size_t channel = 0; channel < 2u; ++channel) {
            const std::size_t absoluteFrame = 4095u + frame;
            const double expected = static_cast<double>(
                stereoFlacSamples[absoluteFrame * 2u + channel]) /
                stereoFlacScale;
            if (!check(std::abs(
                    stereoFlacBoundary[frame * 2u + channel] - expected) <
                    1e-12,
                    "stereo FLAC random access returned an incorrect sample"))
                return 1;
        }
    }

    if (!stereoFlac->seekFrame(stereoFlacFrames - 2u, error))
        return fail("could not seek to the end of stereo FLAC stream: " +
                    error.message);
    double stereoFlacTail[8] {};
    std::uint64_t stereoFlacTailFrames = 0;
    if (!stereoFlac->readFrames(
            stereoFlacTail, 4, stereoFlacTailFrames, error))
        return fail("could not read the end of stereo FLAC stream: " +
                    error.message);
    if (!check(stereoFlacTailFrames == 2u &&
               stereoFlac->tellFrame() == stereoFlacFrames,
               "stereo FLAC end-of-file read returned incorrect frame count"))
        return 1;
    stereoFlac.reset();

    auto ncw = AudioFileReader::open(ncwPath, error);
    if (!check(ncw != nullptr,
               "native NCW decoder rejected the validated fixture: " + error.message))
        return 1;
    if (!check(ncw->info().container == AudioContainer::Ncw &&
               ncw->info().encoding == AudioEncoding::Pcm16 &&
               ncw->info().frames == ncwSamples.size() &&
               ncw->info().channels == 1 &&
               ncw->info().sampleRate == 48000,
               "native NCW header metadata is incorrect"))
        return 1;

    std::vector<double> ncwDecoded(ncwSamples.size());
    if (!ncw->readFrames(ncwDecoded.data(), ncwDecoded.size(), framesRead, error))
        return fail("could not decode native NCW stream: " + error.message);
    if (!check(framesRead == ncwSamples.size() &&
               ncw->tellFrame() == ncwSamples.size(),
               "native NCW decoder returned an incorrect total frame count"))
        return 1;
    for (std::size_t i : {0u, 257u, 511u, 512u, 599u}) {
        const double expected = static_cast<double>(ncwSamples[i]) / 32768.0;
        if (!check(std::abs(ncwDecoded[i] - expected) < 1e-12,
                   "native NCW PCM normalization or block boundary is incorrect"))
            return 1;
    }
    if (!ncw->seekFrame(511, error))
        return fail("could not seek across an NCW block boundary: " + error.message);
    double ncwBoundary[3] {};
    if (!ncw->readFrames(ncwBoundary, 3, framesRead, error))
        return fail("could not read across an NCW block boundary: " + error.message);
    if (!check(framesRead == 3 &&
               std::abs(ncwBoundary[0] -
                   static_cast<double>(ncwSamples[511]) / 32768.0) < 1e-12 &&
               std::abs(ncwBoundary[1] -
                   static_cast<double>(ncwSamples[512]) / 32768.0) < 1e-12 &&
               std::abs(ncwBoundary[2] -
                   static_cast<double>(ncwSamples[513]) / 32768.0) < 1e-12,
               "native NCW random access across blocks returned wrong samples"))
        return 1;

    if (!check(!ncw->seekFrame(601, error) &&
               error.code == "seek-out-of-range" &&
               ncw->tellFrame() == 514,
               "out-of-range NCW seek changed the current read position"))
        return 1;
    if (!ncw->seekFrame(600, error))
        return fail("could not seek to the NCW end-of-file position: " + error.message);
    std::uint64_t eofFrames = 99;
    if (!check(ncw->readFrames(nullptr, 0, eofFrames, error) &&
               eofFrames == 0 && error.code.empty(),
               "zero-frame NCW read should succeed without a destination buffer"))
        return 1;
    double eofSample = 0.0;
    eofFrames = 99;
    if (!check(ncw->readFrames(&eofSample, 1, eofFrames, error) &&
               eofFrames == 0 && ncw->tellFrame() == 600,
               "NCW read past EOF should return zero frames without advancing"))
        return 1;
    eofFrames = 99;
    if (!check(!ncw->readFrames(nullptr, 1, eofFrames, error) &&
               error.code == "invalid-read-buffer" &&
               eofFrames == 0 && ncw->tellFrame() == 600,
               "invalid NCW read buffer should fail without advancing"))
        return 1;
    ncw.reset();

    for (std::size_t fixture = 0;
         fixture < ncwBoundaryFrameCounts.size(); ++fixture) {
        const std::size_t expectedFrames = ncwBoundaryFrameCounts[fixture];
        auto boundaryReader =
            AudioFileReader::open(ncwBoundaryPaths[fixture], error);
        if (!check(boundaryReader != nullptr,
                   "NCW reader rejected a valid " +
                       std::to_string(expectedFrames) + "-frame boundary fixture: " +
                       error.message))
            return 1;
        if (!check(boundaryReader->info().frames == expectedFrames &&
                   boundaryReader->info().channels == 1 &&
                   boundaryReader->info().encoding == AudioEncoding::Pcm16,
                   "NCW block-boundary fixture metadata is incorrect"))
            return 1;

        std::vector<double> decoded(expectedFrames);
        constexpr std::array<std::size_t, 4> unevenChunks = {
            1u, 127u, 255u, 130u
        };
        std::size_t decodedAt = 0;
        std::size_t chunkIndex = 0;
        while (decodedAt < expectedFrames) {
            const std::size_t requested = std::min(
                unevenChunks[chunkIndex % unevenChunks.size()],
                expectedFrames - decodedAt);
            std::uint64_t chunkFrames = 0;
            if (!boundaryReader->readFrames(
                    decoded.data() + decodedAt, requested, chunkFrames, error))
                return fail("could not chunk-read NCW boundary fixture: " +
                            error.message);
            if (!check(chunkFrames == requested,
                       "NCW boundary fixture returned a short non-EOF read"))
                return 1;
            decodedAt += static_cast<std::size_t>(chunkFrames);
            ++chunkIndex;
        }
        if (!check(boundaryReader->tellFrame() == expectedFrames,
                   "NCW boundary fixture ended at the wrong frame"))
            return 1;
        for (std::size_t frame = 0; frame < expectedFrames; ++frame) {
            const double expected =
                static_cast<double>(ncwBoundarySamples[fixture][frame]) / 32768.0;
            if (!check(std::abs(decoded[frame] - expected) < 1e-12,
                       "NCW boundary fixture decoded the wrong sample at frame " +
                           std::to_string(frame)))
                return 1;
        }

        if (!boundaryReader->seekFrame(expectedFrames - 1u, error))
            return fail("could not seek to the final NCW boundary frame: " +
                        error.message);
        double finalSample = 0.0;
        std::uint64_t finalFrames = 0;
        if (!boundaryReader->readFrames(&finalSample, 1, finalFrames, error))
            return fail("could not read the final NCW boundary frame: " +
                        error.message);
        const double expectedFinal =
            static_cast<double>(ncwBoundarySamples[fixture].back()) / 32768.0;
        if (!check(finalFrames == 1 &&
                   std::abs(finalSample - expectedFinal) < 1e-12 &&
                   boundaryReader->tellFrame() == expectedFrames,
                   "NCW boundary fixture failed its final-frame seek/read"))
            return 1;

        if (!boundaryReader->seekFrame(expectedFrames, error))
            return fail("could not seek to NCW boundary EOF: " + error.message);
        finalFrames = 99;
        if (!check(boundaryReader->readFrames(
                       &finalSample, 1, finalFrames, error) &&
                   finalFrames == 0 &&
                   boundaryReader->tellFrame() == expectedFrames,
                   "NCW boundary fixture advanced past EOF"))
            return 1;
        if (!check(!boundaryReader->seekFrame(expectedFrames + 1u, error) &&
                   error.code == "seek-out-of-range" &&
                   boundaryReader->tellFrame() == expectedFrames,
                   "out-of-range NCW boundary seek changed the reader position"))
            return 1;
        boundaryReader.reset();
    }

    auto deltaNcw = AudioFileReader::open(deltaNcwPath, error);
    if (!check(deltaNcw != nullptr,
               "native NCW delta decoder rejected fixture: " + error.message))
        return 1;
    std::vector<double> deltaDecoded(deltaSamples.size());
    if (!deltaNcw->readFrames(
            deltaDecoded.data(), deltaDecoded.size(), framesRead, error))
        return fail("could not decode delta-packed NCW stream: " + error.message);
    if (!check(framesRead == deltaSamples.size(),
               "delta-packed NCW decoder returned the wrong frame count"))
        return 1;
    for (std::size_t i : {0u, 1u, 255u, 510u, 511u, 512u, 513u, 599u}) {
        const double expected = static_cast<double>(deltaSamples[i]) / 32768.0;
        if (!check(std::abs(deltaDecoded[i] - expected) < 1e-12,
                   "delta-packed NCW reconstruction is incorrect at frame " +
                       std::to_string(i)))
            return 1;
    }
    deltaNcw.reset();

    const auto verifyNcwWords = [&](const std::filesystem::path& fixturePath,
                                    const std::vector<std::vector<std::uint32_t>>& words,
                                    std::uint32_t depth,
                                    AudioEncoding expectedEncoding,
                                    std::uint32_t expectedRate,
                                    bool floatingPoint) {
        auto sourceReader = AudioFileReader::open(fixturePath, error);
        if (!check(sourceReader != nullptr,
                   "native NCW reader rejected a valid stereo fixture: " +
                       error.message))
            return false;
        const auto& sourceInfo = sourceReader->info();
        if (!check(sourceInfo.channels == 2 && sourceInfo.bitsPerSample == depth &&
                   sourceInfo.encoding == expectedEncoding &&
                   sourceInfo.sampleRate == expectedRate &&
                   sourceInfo.frames == words.front().size(),
                   "native NCW stereo fixture metadata is incorrect"))
            return false;

        const std::size_t frameCount = words.front().size();
        std::vector<double> decoded(frameCount * 2u);
        // Deliberately use uneven read sizes. The 247-frame request starts
        // at frame 266 and crosses the 512-frame block boundary.
        constexpr std::array<std::uint64_t, 7> readChunks = {
            1u, 7u, 255u, 3u, 247u, 1u, 6u
        };
        std::size_t decodedAt = 0;
        std::size_t chunkAt = 0;
        while (decodedAt < frameCount) {
            const std::uint64_t request = std::min<std::uint64_t>(
                readChunks[chunkAt % readChunks.size()],
                frameCount - decodedAt);
            std::uint64_t decodedFrames = 0;
            if (!sourceReader->readFrames(
                    decoded.data() + decodedAt * 2u,
                    request, decodedFrames, error))
                return fail("could not read valid stereo NCW fixture in chunks: " +
                            error.message), false;
            if (!check(decodedFrames == request,
                       "stereo NCW chunked read returned a short frame count"))
                return false;
            decodedAt += static_cast<std::size_t>(decodedFrames);
            ++chunkAt;
        }
        if (!check(decodedAt == frameCount &&
                   sourceReader->tellFrame() == frameCount,
                   "stereo NCW chunked read returned an incorrect total frame count"))
            return false;

        const std::uint64_t scaleBits = std::uint64_t{1} << (depth - 1u);
        // Check every decoded sample, including all packed bit positions and
        // the transition across the 512-frame block boundary.
        for (std::size_t index = 0; index < frameCount; ++index) {
            for (std::size_t channel = 0; channel < 2; ++channel) {
                double expected = 0.0;
                if (floatingPoint) {
                    float value = 0.0f;
                    const std::uint32_t raw = words[channel][index];
                    std::memcpy(&value, &raw, sizeof(value));
                    expected = static_cast<double>(value);
                } else {
                    const std::uint32_t raw = words[channel][index];
                    std::int64_t signedValue = 0;
                    if (depth == 24) {
                        const std::uint32_t extended =
                            (raw & 0x00800000u) != 0
                                ? (raw | 0xff000000u) : raw;
                        std::int32_t converted = 0;
                        std::memcpy(&converted, &extended, sizeof(converted));
                        signedValue = converted;
                    } else {
                        std::int32_t converted = 0;
                        std::memcpy(&converted, &raw, sizeof(converted));
                        signedValue = converted;
                    }
                    expected = static_cast<double>(signedValue) /
                        static_cast<double>(scaleBits);
                }
                const std::size_t sampleAt = index * 2u + channel;
                const bool zeroSignMatches = expected != 0.0 ||
                    std::signbit(decoded[sampleAt]) == std::signbit(expected);
                if (!check(decoded[sampleAt] == expected && zeroSignMatches,
                           "NCW stereo sample normalization/interleave is not exact at frame " +
                               std::to_string(index) + ", channel " +
                               std::to_string(channel)))
                    return false;
            }
        }

        // Exercise independent seek/read windows at packed-bit offsets and on
        // both sides of the 512-frame NCW block boundary. Compare against the
        // full sequential decode above so every packing width uses one oracle.
        constexpr std::size_t seekWindowFrames = 4;
        const std::array<std::size_t, 9> seekStarts = {
            1u, 7u, 255u, 509u, 510u, 511u, 512u, 513u, 516u
        };
        std::vector<double> seekWindow(seekWindowFrames * 2u);
        for (const std::size_t start : seekStarts) {
            if (!check(start + seekWindowFrames <= frameCount,
                       "NCW random-access test window exceeds the fixture"))
                return false;
            if (!sourceReader->seekFrame(start, error))
                return fail("could not seek within NCW packed fixture: " +
                            error.message), false;
            std::uint64_t seekFramesRead = 0;
            if (!sourceReader->readFrames(
                    seekWindow.data(), seekWindowFrames,
                    seekFramesRead, error))
                return fail("could not read NCW packed seek window: " +
                            error.message), false;
            if (!check(seekFramesRead == seekWindowFrames &&
                       sourceReader->tellFrame() == start + seekWindowFrames,
                       "NCW packed seek returned an incorrect frame count or position"))
                return false;
            for (std::size_t frame = 0; frame < seekWindowFrames; ++frame) {
                for (std::size_t channel = 0; channel < 2; ++channel) {
                    const double expected =
                        decoded[(start + frame) * 2u + channel];
                    const double actual = seekWindow[frame * 2u + channel];
                    if (!check(std::abs(actual - expected) < 1e-12,
                               "NCW packed seek/read mismatch at frame " +
                                   std::to_string(start + frame) +
                                   ", channel " + std::to_string(channel)))
                        return false;
                }
            }
        }

        // Invalid reads and seeks must not disturb the reader's current frame.
        if (!sourceReader->seekFrame(13, error))
            return fail("could not position NCW reader for invalid-read tests: " +
                        error.message), false;
        std::uint64_t zeroFramesRead = 99;
        if (!sourceReader->readFrames(
                nullptr, 0, zeroFramesRead, error))
            return fail("zero-frame NCW read should succeed: " + error.message), false;
        if (!check(zeroFramesRead == 0 && error.code.empty() &&
                   sourceReader->tellFrame() == 13,
                   "zero-frame NCW read changed the reader position"))
            return false;

        std::uint64_t invalidFramesRead = 99;
        if (!check(!sourceReader->readFrames(
                       nullptr, 1, invalidFramesRead, error) &&
                   error.code == "invalid-read-buffer" &&
                   invalidFramesRead == 0 &&
                   sourceReader->tellFrame() == 13,
                   "invalid NCW buffer changed the reader position"))
            return false;

        double afterInvalidRead[2] {};
        std::uint64_t recoveryFramesRead = 0;
        if (!sourceReader->readFrames(
                afterInvalidRead, 1, recoveryFramesRead, error))
            return fail("NCW reader did not recover after invalid read: " +
                        error.message), false;
        if (!check(recoveryFramesRead == 1 &&
                   std::abs(afterInvalidRead[0] - decoded[26]) < 1e-12 &&
                   std::abs(afterInvalidRead[1] - decoded[27]) < 1e-12,
                   "NCW reader returned wrong data after an invalid read"))
            return false;

        std::uint64_t overflowFramesRead = 99;
        double overflowDestination = 0.0;
        if (!check(!sourceReader->readFrames(
                       &overflowDestination,
                       std::numeric_limits<std::uint64_t>::max(),
                       overflowFramesRead, error) &&
                   error.code == "read-size-overflow" &&
                   overflowFramesRead == 0 &&
                   sourceReader->tellFrame() == 14,
                   "oversized NCW read was not rejected without advancing"))
            return false;

        if (!check(!sourceReader->seekFrame(frameCount + 1u, error) &&
                   error.code == "seek-out-of-range" &&
                   sourceReader->tellFrame() == 14,
                   "out-of-range NCW seek changed the current read position"))
            return false;

        if (!sourceReader->seekFrame(frameCount, error))
            return fail("could not seek to end of NCW fixture: " +
                        error.message), false;
        double eofSamples[2] {};
        std::uint64_t eofFramesRead = 99;
        if (!sourceReader->readFrames(
                eofSamples, 1, eofFramesRead, error))
            return fail("NCW read at EOF should succeed: " + error.message), false;
        if (!check(eofFramesRead == 0 && sourceReader->tellFrame() == frameCount,
                   "NCW read at EOF advanced beyond the final frame"))
            return false;
        return true;
    };

    if (!verifyNcwWords(stereo24NcwPath, stereo24, 24,
                        AudioEncoding::Pcm24, 48000, false) ||
        !verifyNcwWords(stereoDelta24NcwPath, stereo24, 24,
                        AudioEncoding::Pcm24, 48000, false) ||
        !verifyNcwWords(stereoDelta24WideNcwPath, stereo24, 24,
                        AudioEncoding::Pcm24, 48000, false) ||
        !verifyNcwWords(stereoDelta7NcwPath, stereoDeltaOdd, 24,
                        AudioEncoding::Pcm24, 48000, false) ||
        !verifyNcwWords(stereoDelta17NcwPath, stereoDeltaOdd, 24,
                        AudioEncoding::Pcm24, 48000, false) ||
        !verifyNcwWords(stereoDelta2NcwPath, stereoDelta2, 16,
                        AudioEncoding::Pcm16, 48000, false) ||
        !verifyNcwWords(stereoDelta31NcwPath, stereoDelta31, 32,
                        AudioEncoding::Pcm32, 48000, false) ||
        !verifyNcwWords(stereo32NcwPath, stereo32, 32,
                        AudioEncoding::Pcm32, 96000, false) ||
        !verifyNcwWords(stereo32DeltaNcwPath, stereo32, 32,
                        AudioEncoding::Pcm32, 96000, false) ||
        !verifyNcwWords(stereoFloatNcwPath, stereoFloat, 32,
                        AudioEncoding::Float32, 44100, true))
        return 1;

    if (!check(allDeltaWidthNcwPaths.size() == 31u &&
               allDeltaWidthNcwSamples.size() == 31u,
               "NCW delta-width fixture matrix is incomplete"))
        return 1;
    for (std::size_t i = 0; i < allDeltaWidthNcwPaths.size(); ++i) {
        if (!verifyNcwWords(
                allDeltaWidthNcwPaths[i], allDeltaWidthNcwSamples[i],
                32, AudioEncoding::Pcm32, 48000, false))
            return 1;
    }

    auto mismatchedFlagsReader =
        AudioFileReader::open(mismatchedChannelFlagsNcwPath, error);
    if (!check(mismatchedFlagsReader == nullptr &&
               error.code == "ncw-channel-format-mismatch",
               "NCW decoder accepted different channel layouts within one block"))
        return 1;

    auto changedLayoutReader =
        AudioFileReader::open(changedMidSideNcwPath, error);
    if (!check(changedLayoutReader != nullptr,
               "NCW reader should defer later block layout validation: " +
                   error.message))
        return 1;
    std::vector<double> changedLayoutSamples(520 * 2u);
    std::uint64_t changedLayoutFrames = 0;
    if (!check(!changedLayoutReader->readFrames(
                   changedLayoutSamples.data(), 520, changedLayoutFrames, error) &&
               error.code == "ncw-channel-layout-changed" &&
               changedLayoutFrames == 512 &&
               changedLayoutReader->tellFrame() == 512,
               "NCW decoder accepted a Mid/Side layout change between block groups"))
        return 1;
    changedLayoutReader.reset();

    auto changedFormatReader =
        AudioFileReader::open(changedSampleFormatNcwPath, error);
    if (!check(changedFormatReader != nullptr,
               "NCW reader rejected PCM32 before the later format transition: " +
                   error.message))
        return 1;
    std::vector<double> changedFormatSamples(520 * 2u);
    std::uint64_t changedFormatFrames = 0;
    if (!check(!changedFormatReader->readFrames(
                   changedFormatSamples.data(), 520, changedFormatFrames, error) &&
               error.code == "ncw-sample-format-changed" &&
               changedFormatFrames == 512 &&
               changedFormatReader->tellFrame() == 512,
               "NCW decoder accepted a PCM-to-float transition between blocks"))
        return 1;
    changedFormatReader.reset();

    auto midSideReader = AudioFileReader::open(stereoMidSide24NcwPath, error);
    if (!check(midSideReader != nullptr,
               "NCW reader rejected a validated stereo Mid/Side fixture: " +
                   error.message))
        return 1;
    std::vector<double> midSideDecoded(520 * 2u);
    std::uint64_t midSideFrames = 0;
    if (!midSideReader->readFrames(
            midSideDecoded.data(), 520, midSideFrames, error) ||
        !check(midSideFrames == 520,
               "NCW Mid/Side fixture returned an incorrect frame count"))
        return fail("could not decode stereo NCW Mid/Side data: " + error.message);
    const auto signedPcm24 = [](std::uint32_t raw) {
        raw &= 0x00ffffffu;
        return (raw & 0x00800000u) != 0
            ? static_cast<std::int64_t>(raw) - 0x01000000ll
            : static_cast<std::int64_t>(raw);
    };
    for (std::size_t index : {0u, 257u, 511u, 512u, 519u}) {
        const std::int64_t mid = signedPcm24(stereo24[0][index]);
        const std::int64_t side = signedPcm24(stereo24[1][index]);
        const double expectedLeft = static_cast<double>(mid + side) / 8388608.0;
        const double expectedRight = static_cast<double>(mid - side) / 8388608.0;
        if (!check(std::abs(midSideDecoded[index * 2u] - expectedLeft) < 1e-12 &&
                   std::abs(midSideDecoded[index * 2u + 1u] - expectedRight) < 1e-12,
                   "NCW Mid/Side reconstruction is incorrect at frame " +
                       std::to_string(index)))
            return 1;
    }
    midSideReader.reset();

    auto midSideOverflowReader =
        AudioFileReader::open(stereoMidSideOverflowNcwPath, error);
    if (!check(midSideOverflowReader == nullptr &&
               error.code == "ncw-mid-side-out-of-range",
               "NCW Mid/Side decoder accepted reconstruction beyond PCM24"))
        return 1;

    auto floatMidSideReader =
        AudioFileReader::open(stereoFloatMidSideNcwPath, error);
    if (!check(floatMidSideReader == nullptr &&
               error.code == "ncw-mid-side-float-unsupported",
               "NCW decoder accepted unvalidated floating-point Mid/Side"))
        return 1;

    auto floatDeltaReader =
        AudioFileReader::open(stereoFloatDeltaNcwPath, error);
    if (!check(floatDeltaReader == nullptr &&
               error.code == "ncw-float-delta-unsupported",
               "NCW decoder accepted an unvalidated 32-bit delta-packed float block"))
        return 1;

    auto nonFiniteFloatReader =
        AudioFileReader::open(nonFiniteFloatNcwPath, error);
    if (!check(nonFiniteFloatReader == nullptr &&
               error.code == "ncw-non-finite-sample",
               "NCW float decoder accepted an infinite stereo sample"))
        return 1;

    auto laterNonFiniteReader =
        AudioFileReader::open(laterNonFiniteFloatNcwPath, error);
    if (!check(laterNonFiniteReader != nullptr,
               "NCW reader rejected a later non-finite block before it was read: " +
                   error.message))
        return 1;
    if (!laterNonFiniteReader->seekFrame(512, error))
        return fail("could not seek to the later non-finite NCW block: " +
                    error.message);
    double invalidLaterFloatSample = 0.0;
    std::uint64_t invalidLaterFloatFrames = 99;
    if (!check(!laterNonFiniteReader->readFrames(
                   &invalidLaterFloatSample, 1, invalidLaterFloatFrames, error) &&
               error.code == "ncw-non-finite-sample" &&
               invalidLaterFloatFrames == 0 &&
               laterNonFiniteReader->tellFrame() == 512,
               "NCW reader did not reject the non-finite sample in the later block"))
        return 1;

    // A failed later-block decode must leave the last good cache usable.
    if (!laterNonFiniteReader->seekFrame(0, error))
        return fail("could not return to the valid NCW cache after a failed block: " +
                    error.message);
    double preservedCacheSamples[3] {};
    std::uint64_t preservedCacheFrames = 0;
    if (!laterNonFiniteReader->readFrames(
            preservedCacheSamples, 3, preservedCacheFrames, error) ||
        !check(preservedCacheFrames == 3 &&
               laterNonFiniteReader->tellFrame() == 3 &&
               std::abs(preservedCacheSamples[0] - 0.125) < 1e-12 &&
               std::abs(preservedCacheSamples[1] - 0.125) < 1e-12 &&
               std::abs(preservedCacheSamples[2] - 0.125) < 1e-12,
               "failed NCW decode damaged the previously valid block cache"))
        return fail("could not read the preserved NCW cache: " + error.message);

    // Reading through the boundary must still return the last valid frame,
    // then fail deterministically at the malformed block without advancing.
    if (!laterNonFiniteReader->seekFrame(511, error))
        return fail("could not seek to the frame before the non-finite NCW block: " +
                    error.message);
    double laterFloatBoundary[2] {};
    std::uint64_t laterFloatBoundaryFrames = 99;
    if (!check(!laterNonFiniteReader->readFrames(
                   laterFloatBoundary, 2, laterFloatBoundaryFrames, error) &&
               error.code == "ncw-non-finite-sample" &&
               laterFloatBoundaryFrames == 1 &&
               std::abs(laterFloatBoundary[0] - 0.125) < 1e-12 &&
               laterNonFiniteReader->tellFrame() == 512,
               "NCW partial read did not preserve the frame before a non-finite block"))
        return 1;
    laterNonFiniteReader.reset();

    auto lateCorruptNcw = AudioFileReader::open(badSecondBlockNcwPath, error);
    if (!check(lateCorruptNcw != nullptr,
               "NCW reader should defer validation of later blocks until read: " +
                   error.message))
        return 1;
    std::vector<double> lateCorruptSamples(600);
    std::uint64_t lateCorruptFrames = 0;
    if (!check(!lateCorruptNcw->readFrames(
                   lateCorruptSamples.data(), lateCorruptSamples.size(),
                   lateCorruptFrames, error) &&
               error.code == "ncw-channel-signature-invalid" &&
               lateCorruptFrames == 512 &&
               lateCorruptNcw->tellFrame() == 512,
               "NCW decoder did not stop at the first malformed later block"))
        return 1;
    lateCorruptNcw.reset();

    auto lateCorruptSeekNcw =
        AudioFileReader::open(badSecondBlockNcwPath, error);
    if (!check(lateCorruptSeekNcw != nullptr,
               "could not reopen NCW fixture for corrupt-block seek tests: " +
                   error.message))
        return 1;
    if (!lateCorruptSeekNcw->seekFrame(512, error))
        return fail("NCW seek to a later, not-yet-decoded block failed early: " +
                    error.message);
    double corruptSeekSample = 0.0;
    std::uint64_t corruptSeekFrames = 99;
    if (!check(!lateCorruptSeekNcw->readFrames(
                   &corruptSeekSample, 1, corruptSeekFrames, error) &&
               error.code == "ncw-channel-signature-invalid" &&
               corruptSeekFrames == 0 &&
               lateCorruptSeekNcw->tellFrame() == 512,
               "NCW read at a corrupt block did not fail without advancing"))
        return 1;

    // Retrying at the same corrupt frame must fail deterministically and keep
    // the file position unchanged rather than consuming or skipping the block.
    corruptSeekFrames = 99;
    if (!check(!lateCorruptSeekNcw->readFrames(
                   &corruptSeekSample, 1, corruptSeekFrames, error) &&
               error.code == "ncw-channel-signature-invalid" &&
               corruptSeekFrames == 0 &&
               lateCorruptSeekNcw->tellFrame() == 512,
               "repeated NCW read advanced past a corrupt block"))
        return 1;

    // A request that starts one frame before the bad block must return the
    // valid frame count, then report the corruption at the exact block edge.
    if (!lateCorruptSeekNcw->seekFrame(511, error))
        return fail("could not seek to the frame before the corrupt NCW block: " +
                    error.message);
    double corruptBoundarySamples[2] {};
    std::uint64_t corruptBoundaryFrames = 99;
    if (!check(!lateCorruptSeekNcw->readFrames(
                   corruptBoundarySamples, 2, corruptBoundaryFrames, error) &&
               error.code == "ncw-channel-signature-invalid" &&
               corruptBoundaryFrames == 1 &&
               std::abs(corruptBoundarySamples[0] -
                   static_cast<double>(ncwSamples[511]) / 32768.0) < 1e-12 &&
               lateCorruptSeekNcw->tellFrame() == 512,
               "NCW partial read did not stop exactly before the corrupt block"))
        return 1;
    lateCorruptSeekNcw.reset();

    auto shortSecondBlockNcw =
        AudioFileReader::open(badSecondBlockSizeNcwPath, error);
    if (!check(shortSecondBlockNcw != nullptr,
               "NCW reader rejected a later block before it was requested: " +
                   error.message))
        return 1;
    if (!shortSecondBlockNcw->seekFrame(512, error))
        return fail("could not seek to the short NCW block: " + error.message);
    double shortBlockSample = 0.0;
    std::uint64_t shortBlockFrames = 99;
    if (!check(!shortSecondBlockNcw->readFrames(
                   &shortBlockSample, 1, shortBlockFrames, error) &&
               error.code == "ncw-block-group-size-invalid" &&
               shortBlockFrames == 0 &&
               shortSecondBlockNcw->tellFrame() == 512,
               "NCW reader did not detect the short later block at its boundary"))
        return 1;

    if (!shortSecondBlockNcw->seekFrame(511, error))
        return fail("could not seek before the short NCW block: " + error.message);
    double shortBoundarySamples[2] {};
    std::uint64_t shortBoundaryFrames = 99;
    if (!check(!shortSecondBlockNcw->readFrames(
                   shortBoundarySamples, 2, shortBoundaryFrames, error) &&
               error.code == "ncw-block-group-size-invalid" &&
               shortBoundaryFrames == 1 &&
               std::abs(shortBoundarySamples[0] -
                   static_cast<double>(ncwSamples[511]) / 32768.0) < 1e-12 &&
               shortSecondBlockNcw->tellFrame() == 512,
               "NCW short-block read did not stop after the valid preceding frame"))
        return 1;
    shortSecondBlockNcw.reset();

    const auto expectNcwOpenFailure =
        [&error](const std::filesystem::path& path,
                 const char* expectedCode,
                 const char* description) {
            auto invalid = AudioFileReader::open(path, error);
            return check(invalid == nullptr && error.code == expectedCode,
                std::string(description) + " (expected " + expectedCode +
                ", got " + (invalid ? "accepted" : error.code) + ")");
        };
    if (!expectNcwOpenFailure(
            badNcwSignaturePath, "ncw-signature-unsupported",
            "NCW decoder accepted an unknown file signature") ||
        !expectNcwOpenFailure(
            badNcwChannelsPath, "ncw-channel-count-unsupported",
            "NCW decoder accepted an unsupported channel count") ||
        !expectNcwOpenFailure(
            badNcwFormatPath, "ncw-sample-format-word-unsupported",
            "NCW decoder accepted an unknown sample-format word") ||
        !expectNcwOpenFailure(
            badNcwOffsetsPath, "ncw-offset-table-nonmonotonic",
            "NCW decoder accepted a non-monotonic block offset table") ||
        !expectNcwOpenFailure(
            outOfRangeNcwOffsetsPath, "ncw-offset-table-out-of-range",
            "NCW decoder accepted an out-of-range block offset") ||
        !expectNcwOpenFailure(
            badNcwGroupSizeOffsetsPath, "ncw-block-group-size-invalid",
            "NCW decoder accepted a monotonic offset table with a wrong group size") ||
        !expectNcwOpenFailure(
            badNcwBlockSignaturePath, "ncw-channel-signature-invalid",
            "NCW decoder accepted a corrupt channel-block signature") ||
        !expectNcwOpenFailure(
            truncatedNcwPath, "ncw-data-region-truncated",
            "NCW decoder accepted a truncated data region") ||
        !expectNcwOpenFailure(
            oversizedNcwPath, "ncw-decoded-size-limit",
            "NCW decoder accepted a stream above the decoded-byte limit") ||
        !expectNcwOpenFailure(
            invalidRateNcwPath, "ncw-audio-metadata-invalid",
            "NCW decoder accepted an out-of-range sample rate") ||
        !expectNcwOpenFailure(
            emptyNcwPath, "ncw-audio-metadata-invalid",
            "NCW decoder accepted an empty frame stream") ||
        !expectNcwOpenFailure(
            unsupportedDepthNcwPath, "ncw-bit-depth-unsupported",
            "NCW decoder accepted an unsupported sample bit depth") ||
        !expectNcwOpenFailure(
            badNcwWidthPath, "ncw-block-width-unsupported",
            "NCW decoder accepted an unsupported packed block width") ||
        !expectNcwOpenFailure(
            badNcwWidthOnePath, "ncw-block-width-unsupported",
            "NCW decoder accepted a 1-bit delta block") ||
        !expectNcwOpenFailure(
            badNcwWidth33Path, "ncw-block-width-unsupported",
            "NCW decoder accepted a 33-bit delta block") ||
        !expectNcwOpenFailure(
            badNcwRawWidthMinus33Path, "ncw-block-width-unsupported",
            "NCW decoder accepted a -33-bit raw block") ||
        !expectNcwOpenFailure(
            badNcwFlagsPath, "ncw-channel-flags-unsupported",
            "NCW decoder accepted reserved channel flag bits"))
        return 1;

    std::filesystem::remove_all(root, filesystemError);
    std::cout << "Native measurement audio reader smoke test passed.\n";
    return 0;
}
