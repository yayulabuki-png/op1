#include "src/measurement/AudioFile.h"

#include <sndfile.h>
#include <FLAC/stream_decoder.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <iterator>
#include <utility>
#include <vector>

#if !defined(_WIN32)
#include <sys/types.h>
#endif

namespace fmvst::measurement {
namespace {

using FileHandle = std::FILE*;

FileHandle openBinaryFile(const std::filesystem::path& path) {
#if defined(_WIN32)
    return _wfopen(path.c_str(), L"rb");
#else
    return std::fopen(path.c_str(), "rb");
#endif
}

sf_count_t fileTell(FileHandle file) {
    if (file == nullptr)
        return -1;
#if defined(_WIN32)
    const auto position = _ftelli64(file);
#else
    const auto position = ftello(file);
#endif
    return position < 0 ? -1 : static_cast<sf_count_t>(position);
}

sf_count_t fileSeek(FileHandle file, sf_count_t offset, int origin) {
    if (file == nullptr)
        return -1;
#if defined(_WIN32)
    if (_fseeki64(file, offset, origin) != 0)
        return -1;
#else
    if (offset > static_cast<sf_count_t>(std::numeric_limits<off_t>::max()) ||
        offset < static_cast<sf_count_t>(std::numeric_limits<off_t>::min()))
        return -1;
    if (fseeko(file, static_cast<off_t>(offset), origin) != 0)
        return -1;
#endif
    return fileTell(file);
}

sf_count_t virtualFileLength(void* userData) {
    auto* file = static_cast<FileHandle>(userData);
    const sf_count_t current = fileTell(file);
    if (current < 0 || fileSeek(file, 0, SEEK_END) < 0)
        return -1;
    const sf_count_t length = fileTell(file);
    if (fileSeek(file, current, SEEK_SET) < 0)
        return -1;
    return length;
}

sf_count_t virtualFileSeek(sf_count_t offset, int origin, void* userData) {
    return fileSeek(static_cast<FileHandle>(userData), offset, origin);
}

sf_count_t virtualFileRead(void* destination, sf_count_t count, void* userData) {
    auto* file = static_cast<FileHandle>(userData);
    if (file == nullptr || destination == nullptr || count <= 0)
        return 0;
    return static_cast<sf_count_t>(
        std::fread(destination, 1, static_cast<std::size_t>(count), file));
}

sf_count_t virtualFileWrite(const void* source, sf_count_t count, void* userData) {
    auto* file = static_cast<FileHandle>(userData);
    if (file == nullptr || source == nullptr || count <= 0)
        return 0;
    return static_cast<sf_count_t>(
        std::fwrite(source, 1, static_cast<std::size_t>(count), file));
}

sf_count_t virtualFileTell(void* userData) {
    return fileTell(static_cast<FileHandle>(userData));
}

SF_VIRTUAL_IO& virtualIo() {
    static SF_VIRTUAL_IO value {
        &virtualFileLength,
        &virtualFileSeek,
        &virtualFileRead,
        &virtualFileWrite,
        &virtualFileTell
    };
    return value;
}

std::string lowerAscii(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(),
        [](unsigned char c) {
            return static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
        });
    return value;
}

bool hasSupportedExtension(const std::filesystem::path& path,
                           std::string& extension) {
    extension = lowerAscii(path.extension().string());
    static const char* supported[] = {
        ".wav", ".wave", ".rf64", ".w64",
        ".aif", ".aiff", ".aifc", ".flac", ".caf", ".au", ".ncw"
    };
    return std::any_of(std::begin(supported), std::end(supported),
        [&extension](const char* item) { return extension == item; });
}

AudioContainer decodeContainer(int format) {
    switch (format & SF_FORMAT_TYPEMASK) {
    case SF_FORMAT_WAV: return AudioContainer::Wav;
    case SF_FORMAT_WAVEX: return AudioContainer::WavEx;
    case SF_FORMAT_RF64: return AudioContainer::Rf64;
    case SF_FORMAT_W64: return AudioContainer::Wave64;
    case SF_FORMAT_AIFF: return AudioContainer::Aiff;
    case SF_FORMAT_AU: return AudioContainer::Au;
    case SF_FORMAT_CAF: return AudioContainer::Caf;
    case SF_FORMAT_FLAC: return AudioContainer::Flac;
    default: return AudioContainer::Unknown;
    }
}

AudioEncoding decodeEncoding(int format) {
    switch (format & SF_FORMAT_SUBMASK) {
    case SF_FORMAT_PCM_U8: return AudioEncoding::PcmUnsigned8;
    case SF_FORMAT_PCM_S8: return AudioEncoding::PcmSigned8;
    case SF_FORMAT_PCM_16: return AudioEncoding::Pcm16;
    case SF_FORMAT_PCM_24: return AudioEncoding::Pcm24;
    case SF_FORMAT_PCM_32: return AudioEncoding::Pcm32;
    case SF_FORMAT_FLOAT: return AudioEncoding::Float32;
    case SF_FORMAT_DOUBLE: return AudioEncoding::Float64;
    default: return AudioEncoding::Unknown;
    }
}

std::uint32_t encodingBits(AudioEncoding encoding) {
    switch (encoding) {
    case AudioEncoding::PcmUnsigned8:
    case AudioEncoding::PcmSigned8: return 8;
    case AudioEncoding::Pcm16: return 16;
    case AudioEncoding::Pcm24: return 24;
    case AudioEncoding::Pcm32:
    case AudioEncoding::Float32: return 32;
    case AudioEncoding::Float64: return 64;
    default: return 0;
    }
}

void setError(AudioFileError& error, const char* code, std::string message) {
    error.code = code;
    error.message = std::move(message);
}

std::string pathForMessage(const std::filesystem::path& path) {
    const auto value = path.u8string();
    return std::string(value.begin(), value.end());
}

constexpr std::uint64_t kNcwFramesPerBlock = 512;
constexpr std::uint64_t kNcwDecodedByteLimit = 4ull * 1024ull * 1024ull * 1024ull;
constexpr unsigned char kNcwFileSignatures[2][8] = {
    {0x01, 0xa8, 0x9e, 0xd6, 0x31, 0x01, 0x00, 0x00},
    {0x01, 0xa8, 0x9e, 0xd6, 0x30, 0x01, 0x00, 0x00}
};
constexpr unsigned char kNcwBlockSignature[4] = {0x16, 0x0c, 0x9a, 0x3e};

std::uint16_t ncwU16(const unsigned char* b) noexcept {
    return static_cast<std::uint16_t>(b[0]) |
        static_cast<std::uint16_t>(static_cast<std::uint16_t>(b[1]) << 8);
}

std::uint32_t ncwU32(const unsigned char* b) noexcept {
    return static_cast<std::uint32_t>(b[0]) |
        (static_cast<std::uint32_t>(b[1]) << 8) |
        (static_cast<std::uint32_t>(b[2]) << 16) |
        (static_cast<std::uint32_t>(b[3]) << 24);
}

std::int32_t ncwI32(const unsigned char* b) noexcept {
    const std::uint32_t bits = ncwU32(b);
    std::int32_t result = 0;
    std::memcpy(&result, &bits, sizeof(result));
    return result;
}

std::int32_t ncwI16(const unsigned char* b) noexcept {
    const std::uint16_t bits = ncwU16(b);
    return (bits & 0x8000u) != 0
        ? static_cast<std::int32_t>(bits) - 65536
        : static_cast<std::int32_t>(bits);
}

bool ncwReadAt(FileHandle file, std::uint64_t offset,
               void* destination, std::size_t size) {
    if (file == nullptr ||
        offset > static_cast<std::uint64_t>(
            std::numeric_limits<sf_count_t>::max()) ||
        fileSeek(file, static_cast<sf_count_t>(offset), SEEK_SET) < 0)
        return false;
    return size == 0 || std::fread(destination, 1, size, file) == size;
}

struct NcwDecoderState {
    std::uint16_t channels = 0;
    std::uint16_t depth = 0;
    std::uint32_t sampleRate = 0;
    std::uint32_t frames = 0;
    std::uint32_t tableOffset = 0;
    std::uint32_t dataOffset = 0;
    std::uint32_t dataSize = 0;
    std::uint32_t blocks = 0;
    std::uint64_t position = 0;
    std::uint64_t cachedBlock = std::numeric_limits<std::uint64_t>::max();
    std::uint32_t cachedFrames = 0;
    bool formatKnown = false;
    bool isFloat = false;
    bool isMidSide = false;
    std::vector<double> cache;
};

bool decodeNcwBlock(FileHandle file, const std::filesystem::path& path,
                    NcwDecoderState& state, std::uint64_t blockIndex,
                    AudioFileError& error) {
    if (blockIndex >= state.blocks) {
        setError(error, "ncw-block-out-of-range",
            "Requested NCW block is outside the declared frame stream: " +
            pathForMessage(path));
        return false;
    }

    unsigned char offsets[8] {};
    const std::uint64_t tableAt =
        static_cast<std::uint64_t>(state.tableOffset) + blockIndex * 4u;
    if (!ncwReadAt(file, tableAt, offsets, sizeof(offsets))) {
        setError(error, "ncw-offset-table-truncated",
            "Could not read NCW block offsets: " + pathForMessage(path));
        return false;
    }
    const std::uint32_t start = ncwU32(offsets);
    const std::uint32_t finish = ncwU32(offsets + 4);
    if (finish <= start || finish > state.dataSize) {
        setError(error, "ncw-offset-table-invalid",
            "NCW block offsets are not strictly increasing.");
        return false;
    }

    const std::uint64_t groupStart =
        static_cast<std::uint64_t>(state.dataOffset) + start;
    const std::uint64_t groupEnd =
        static_cast<std::uint64_t>(state.dataOffset) + finish;
    if (groupStart > static_cast<std::uint64_t>(
            std::numeric_limits<sf_count_t>::max()) ||
        fileSeek(file, static_cast<sf_count_t>(groupStart), SEEK_SET) < 0) {
        setError(error, "ncw-block-seek-failed",
            "Could not seek to an NCW block: " + pathForMessage(path));
        return false;
    }

    std::array<std::array<std::int32_t, kNcwFramesPerBlock>, 2> values {};
    bool groupFloat = false;
    bool groupMidSide = false;

    for (std::uint32_t channel = 0; channel < state.channels; ++channel) {
        unsigned char header[16] {};
        if (std::fread(header, 1, sizeof(header), file) != sizeof(header)) {
            setError(error, "ncw-channel-header-truncated",
                "An NCW channel block header is truncated: " +
                pathForMessage(path));
            return false;
        }
        if (std::memcmp(header, kNcwBlockSignature,
                        sizeof(kNcwBlockSignature)) != 0) {
            setError(error, "ncw-channel-signature-invalid",
                "An NCW channel block has an invalid signature: " +
                pathForMessage(path));
            return false;
        }

        const std::int32_t base = ncwI32(header + 4);
        const std::int32_t bits = ncwI16(header + 8);
        const std::uint16_t flags = ncwU16(header + 10);
        if ((flags & ~0x3u) != 0) {
            setError(error, "ncw-channel-flags-unsupported",
                "An NCW channel uses unsupported flag bits: " +
                pathForMessage(path));
            return false;
        }
        if (bits == 0 || bits == 1 || bits < -32 || bits > 32) {
            setError(error, "ncw-block-width-unsupported",
                "NCW packed bit width is unsupported or unverified: " +
                std::to_string(bits));
            return false;
        }
        const std::uint32_t width = static_cast<std::uint32_t>(
            bits < 0 ? -bits : bits);
        const bool thisFloat = (flags & 0x2u) != 0;
        const bool thisMidSide = (flags & 0x1u) != 0;
        if (thisFloat && bits > 0) {
            setError(error, "ncw-float-delta-unsupported",
                "Delta-coded NCW floating-point samples are not in the validated subset.");
            return false;
        }
        if (thisFloat && (state.depth != 32 || width != 32)) {
            setError(error, "ncw-float-format-invalid",
                "NCW IEEE float requires 32-bit samples and block width.");
            return false;
        }
        if (bits < 0 && width != state.depth) {
            setError(error, "ncw-raw-width-mismatch",
                "NCW raw block width must match the declared sample depth.");
            return false;
        }
        if (channel == 0) {
            groupFloat = thisFloat;
            groupMidSide = thisMidSide;
        } else if (thisFloat != groupFloat || thisMidSide != groupMidSide) {
            setError(error, "ncw-channel-format-mismatch",
                "NCW sample format or mid/side flags differ between channel blocks.");
            return false;
        }

        const std::size_t packedBytes = static_cast<std::size_t>(
            kNcwFramesPerBlock * width / 8u);
        std::vector<unsigned char> packed(packedBytes);
        if (std::fread(packed.data(), 1, packed.size(), file) != packed.size()) {
            setError(error, "ncw-channel-payload-truncated",
                "An NCW packed channel payload is truncated: " +
                pathForMessage(path));
            return false;
        }

        const std::uint64_t mask = (std::uint64_t{1} << width) - 1u;
        const std::uint64_t sign = std::uint64_t{1} << (width - 1u);
        std::uint64_t accumulator = 0;
        unsigned available = 0;
        std::size_t byteAt = 0;
        std::int32_t current = base;
        for (std::uint64_t frame = 0; frame < kNcwFramesPerBlock; ++frame) {
            while (available < width) {
                if (byteAt >= packed.size()) {
                    setError(error, "ncw-packed-payload-short",
                        "NCW packed payload ended before 512 values.");
                    return false;
                }
                accumulator |= static_cast<std::uint64_t>(packed[byteAt++])
                    << available;
                available += 8;
            }
            const std::uint64_t raw = accumulator & mask;
            const std::int64_t decoded = (raw & sign) != 0
                ? static_cast<std::int64_t>(raw) -
                    static_cast<std::int64_t>(std::uint64_t{1} << width)
                : static_cast<std::int64_t>(raw);
            accumulator >>= width;
            available -= width;

            if (bits > 0) {
                values[channel][static_cast<std::size_t>(frame)] = current;
                const std::uint32_t wrapped = static_cast<std::uint32_t>(
                    static_cast<std::int64_t>(current) + decoded);
                std::memcpy(&current, &wrapped, sizeof(current));
            } else {
                values[channel][static_cast<std::size_t>(frame)] =
                    static_cast<std::int32_t>(decoded);
            }
        }
        if (byteAt != packed.size() || available != 0) {
            setError(error, "ncw-packed-payload-framing-invalid",
                "NCW packed block has trailing or non-byte-aligned payload data.");
            return false;
        }

        if (!thisFloat) {
            const std::int64_t lower =
                -(std::int64_t{1} << (state.depth - 1u));
            const std::int64_t upper =
                (std::int64_t{1} << (state.depth - 1u)) - 1;
            for (std::int32_t value : values[channel]) {
                if (value < lower || value > upper) {
                    setError(error, "ncw-sample-out-of-range",
                        "Decoded NCW PCM sample exceeds the declared bit depth.");
                    return false;
                }
            }
        }
    }

    const sf_count_t groupEndPosition = fileTell(file);
    if (groupEndPosition < 0 ||
        static_cast<std::uint64_t>(groupEndPosition) != groupEnd) {
        setError(error, "ncw-block-group-size-invalid",
            "NCW block group has truncated or unconsumed payload bytes: " +
            pathForMessage(path));
        return false;
    }

    if (state.formatKnown && state.isFloat != groupFloat) {
        setError(error, "ncw-sample-format-changed",
            "NCW sample format changes between block groups.");
        return false;
    }
    if (state.formatKnown && state.isMidSide != groupMidSide) {
        setError(error, "ncw-channel-layout-changed",
            "NCW channel layout changes between block groups.");
        return false;
    }
    if (!state.formatKnown) {
        state.formatKnown = true;
        state.isFloat = groupFloat;
        state.isMidSide = groupMidSide;
    }

    if (groupMidSide) {
        if (state.channels != 2) {
            setError(error, "ncw-mid-side-mono",
                "NCW mid/side reconstruction requires exactly two channels.");
            return false;
        }
        if (groupFloat) {
            setError(error, "ncw-mid-side-float-unsupported",
                "NCW float mid/side has not been validated.");
            return false;
        }
        if (state.depth != 16 && state.depth != 24) {
            setError(error, "ncw-mid-side-depth-unsupported",
                "NCW mid/side is enabled only for validated PCM16/PCM24 data.");
            return false;
        }
        const std::int64_t lower =
            -(std::int64_t{1} << (state.depth - 1u));
        const std::int64_t upper =
            (std::int64_t{1} << (state.depth - 1u)) - 1;
        for (std::uint64_t frame = 0; frame < kNcwFramesPerBlock; ++frame) {
            const std::int64_t mid = values[0][static_cast<std::size_t>(frame)];
            const std::int64_t side = values[1][static_cast<std::size_t>(frame)];
            const std::int64_t left = mid + side;
            const std::int64_t right = mid - side;
            if (left < lower || left > upper || right < lower || right > upper) {
                setError(error, "ncw-mid-side-out-of-range",
                    "NCW mid/side reconstruction exceeds the PCM bit depth.");
                return false;
            }
            values[0][static_cast<std::size_t>(frame)] =
                static_cast<std::int32_t>(left);
            values[1][static_cast<std::size_t>(frame)] =
                static_cast<std::int32_t>(right);
        }
    }

    const std::uint64_t firstFrame = blockIndex * kNcwFramesPerBlock;
    const std::uint32_t validFrames = static_cast<std::uint32_t>(
        std::min<std::uint64_t>(
            kNcwFramesPerBlock, state.frames - firstFrame));
    // Build into a temporary buffer so a malformed later block cannot damage
    // the last successfully decoded cache entry. Keep the cache identity and
    // contents in sync until the new block has passed every sample check.
    std::vector<double> decodedCache(
        static_cast<std::size_t>(validFrames) * state.channels);
    for (std::uint32_t frame = 0; frame < validFrames; ++frame) {
        for (std::uint32_t channel = 0; channel < state.channels; ++channel) {
            const std::int32_t value =
                values[channel][static_cast<std::size_t>(frame)];
            double sample = 0.0;
            if (groupFloat) {
                const std::uint32_t raw = static_cast<std::uint32_t>(value);
                float decodedFloat = 0.0f;
                std::memcpy(&decodedFloat, &raw, sizeof(decodedFloat));
                sample = static_cast<double>(decodedFloat);
            } else {
                sample = static_cast<double>(value) /
                    static_cast<double>(std::uint64_t{1} << (state.depth - 1u));
            }
            if (!std::isfinite(sample)) {
                setError(error, "ncw-non-finite-sample",
                    "Decoded NCW audio contains a non-finite sample.");
                return false;
            }
            decodedCache[static_cast<std::size_t>(frame) * state.channels + channel] =
                sample;
        }
    }
    state.cache.swap(decodedCache);
    state.cachedBlock = blockIndex;
    state.cachedFrames = validFrames;
    return true;
}

bool initializeNcw(FileHandle file, const std::filesystem::path& path,
                   NcwDecoderState& state, AudioFileInfo& info,
                   AudioFileError& error) {
    const sf_count_t fileLength = virtualFileLength(file);
    if (fileLength < 120) {
        setError(error, "ncw-header-truncated",
            "NCW header is truncated: " + pathForMessage(path));
        return false;
    }

    std::array<unsigned char, 120> header {};
    if (!ncwReadAt(file, 0, header.data(), header.size())) {
        setError(error, "ncw-header-truncated",
            "Could not read the fixed-size NCW header: " + pathForMessage(path));
        return false;
    }
    if (std::memcmp(header.data(), kNcwFileSignatures[0], 8) != 0 &&
        std::memcmp(header.data(), kNcwFileSignatures[1], 8) != 0) {
        setError(error, "ncw-signature-unsupported",
            "NCW file signature is not in the validated allowlist: " +
            pathForMessage(path));
        return false;
    }

    state.channels = ncwU16(header.data() + 8);
    state.depth = ncwU16(header.data() + 10);
    state.sampleRate = ncwU32(header.data() + 12);
    state.frames = ncwU32(header.data() + 16);
    state.tableOffset = ncwU32(header.data() + 20);
    state.dataOffset = ncwU32(header.data() + 24);
    state.dataSize = ncwU32(header.data() + 28);
    const std::uint32_t formatWord = ncwU32(header.data() + 32);

    if (state.channels != 1 && state.channels != 2) {
        setError(error, "ncw-channel-count-unsupported",
            "Only mono/stereo NCW audio is supported.");
        return false;
    }
    if (state.depth != 16 && state.depth != 24 && state.depth != 32) {
        setError(error, "ncw-bit-depth-unsupported",
            "Only validated 16/24/32-bit NCW audio is supported.");
        return false;
    }
    if (state.sampleRate == 0 || state.sampleRate > 768000 || state.frames == 0) {
        setError(error, "ncw-audio-metadata-invalid",
            "NCW sample rate or frame count is invalid.");
        return false;
    }
    const std::uint64_t decodedBytes =
        static_cast<std::uint64_t>(state.frames) * state.channels * sizeof(double);
    if (decodedBytes > kNcwDecodedByteLimit) {
        setError(error, "ncw-decoded-size-limit",
            "NCW decoded audio exceeds the 4 GiB native reader resource limit.");
        return false;
    }
    if (state.tableOffset != 120 || state.dataOffset < state.tableOffset) {
        setError(error, "ncw-offset-layout-unsupported",
            "NCW variants with an extension gap before the offset table are not supported.");
        return false;
    }
    state.blocks = static_cast<std::uint32_t>(
        (static_cast<std::uint64_t>(state.frames) +
         kNcwFramesPerBlock - 1u) / kNcwFramesPerBlock);
    const std::uint64_t tableBytes =
        (static_cast<std::uint64_t>(state.blocks) + 1u) * 4u;
    if (static_cast<std::uint64_t>(state.dataOffset) - state.tableOffset !=
        tableBytes) {
        setError(error, "ncw-offset-table-size-invalid",
            "NCW offset table length does not match the declared frame count.");
        return false;
    }
    if (static_cast<std::uint64_t>(state.dataOffset) + state.dataSize >
        static_cast<std::uint64_t>(fileLength)) {
        setError(error, "ncw-data-region-truncated",
            "NCW audio data region extends beyond the end of the file.");
        return false;
    }
    if (formatWord != 0 && formatWord != 1) {
        setError(error, "ncw-sample-format-word-unsupported",
            "NCW header contains an unrecognized sample-format word.");
        return false;
    }

    unsigned char firstOffsetBytes[4] {};
    if (!ncwReadAt(file, state.tableOffset, firstOffsetBytes,
                   sizeof(firstOffsetBytes))) {
        setError(error, "ncw-offset-table-truncated",
            "NCW offset table is truncated.");
        return false;
    }
    std::uint32_t current = ncwU32(firstOffsetBytes);
    if (current != 0) {
        setError(error, "ncw-first-offset-invalid",
            "The first NCW block offset must be zero.");
        return false;
    }
    const std::uint64_t minimumGroup =
        static_cast<std::uint64_t>(state.channels) * (16u + 2u * 512u / 8u);
    // The offset table is adjacent and bounded by the validated header, so
    // traverse it sequentially rather than seeking once per 512-frame block.
    for (std::uint32_t index = 0; index < state.blocks; ++index) {
        unsigned char followingBytes[4] {};
        if (std::fread(followingBytes, 1, sizeof(followingBytes), file) !=
            sizeof(followingBytes)) {
            setError(error, "ncw-offset-table-truncated",
                "NCW offset table is truncated.");
            return false;
        }
        const std::uint32_t following = ncwU32(followingBytes);
        if (following <= current) {
            setError(error, "ncw-offset-table-nonmonotonic",
                "NCW block offsets must be strictly increasing.");
            return false;
        }
        if (following > state.dataSize) {
            setError(error, "ncw-offset-table-out-of-range",
                "An NCW block offset exceeds the declared audio data size.");
            return false;
        }
        if (static_cast<std::uint64_t>(following - current) < minimumGroup) {
            setError(error, "ncw-block-group-too-small",
                "An NCW block group is too short for the validated channel framing.");
            return false;
        }
        current = following;
    }
    if (current != state.dataSize) {
        setError(error, "ncw-terminal-offset-invalid",
            "Terminal NCW block offset does not match the declared audio data size.");
        return false;
    }

    if (!decodeNcwBlock(file, path, state, 0, error))
        return false;
    info.frames = state.frames;
    info.sampleRate = state.sampleRate;
    info.channels = state.channels;
    info.bitsPerSample = state.depth;
    info.container = AudioContainer::Ncw;
    if (state.isFloat)
        info.encoding = AudioEncoding::Float32;
    else if (state.depth == 16)
        info.encoding = AudioEncoding::Pcm16;
    else if (state.depth == 24)
        info.encoding = AudioEncoding::Pcm24;
    else
        info.encoding = AudioEncoding::Pcm32;
    return true;
}

bool readNcwFrames(FileHandle file, const std::filesystem::path& path,
                   NcwDecoderState& state, double* destination,
                   std::uint64_t requestedFrames, std::uint64_t& framesRead,
                   AudioFileError& error) {
    framesRead = 0;
    error = {};
    if (requestedFrames == 0)
        return true;
    if (destination == nullptr) {
        setError(error, "invalid-read-buffer",
            "A non-null destination buffer is required for audio decoding.");
        return false;
    }
    if (requestedFrames > std::numeric_limits<std::size_t>::max() /
            state.channels) {
        setError(error, "read-size-overflow",
            "Requested NCW frame block exceeds the addressable buffer size.");
        return false;
    }
    while (framesRead < requestedFrames && state.position < state.frames) {
        const std::uint64_t blockIndex = state.position / kNcwFramesPerBlock;
        if (state.cachedBlock != blockIndex &&
            !decodeNcwBlock(file, path, state, blockIndex, error))
            return false;
        const std::uint32_t offset = static_cast<std::uint32_t>(
            state.position % kNcwFramesPerBlock);
        if (offset >= state.cachedFrames) {
            setError(error, "ncw-block-cache-invalid",
                "NCW block cache does not contain the requested frame.");
            return false;
        }
        const std::uint64_t count = std::min<std::uint64_t>({
            requestedFrames - framesRead,
            state.cachedFrames - offset,
            state.frames - state.position
        });
        const std::size_t sourceAt =
            static_cast<std::size_t>(offset) * state.channels;
        const std::size_t destinationAt =
            static_cast<std::size_t>(framesRead) * state.channels;
        const std::size_t countSamples =
            static_cast<std::size_t>(count) * state.channels;
        std::copy_n(state.cache.data() + sourceAt, countSamples,
                    destination + destinationAt);
        state.position += count;
        framesRead += count;
    }
    return true;
}

struct FlacDecoderState {
    FLAC__StreamDecoder* decoder = nullptr;
    std::uint32_t channels = 0;
    std::uint32_t bitsPerSample = 0;
    std::uint32_t sampleRate = 0;
    std::uint32_t maximumBlockSize = 0;
    std::uint64_t totalFrames = 0;
    std::uint64_t position = 0;
    std::uint64_t seekTarget = 0;
    std::uint64_t lastProgressFrame = 0;
    std::vector<double> samples;
    std::uint32_t cachedFrames = 0;
    std::uint32_t cacheOffset = 0;
    bool streamInfoReceived = false;
    bool seekInProgress = false;
    const std::atomic<bool>* cancel = nullptr;
    std::function<void(std::uint64_t, std::uint64_t)> progress;
    std::string callbackError;
};

FLAC__StreamDecoderWriteStatus flacWriteCallback(
    const FLAC__StreamDecoder*, const FLAC__Frame* frame,
    const FLAC__int32* const channels[], void* clientData) {
    auto* state = static_cast<FlacDecoderState*>(clientData);
    if (state == nullptr || frame == nullptr || channels == nullptr)
        return FLAC__STREAM_DECODER_WRITE_STATUS_ABORT;
    try {
        const std::uint32_t frames = frame->header.blocksize;
        const std::uint32_t channelCount = frame->header.channels;
        const std::uint32_t depth = frame->header.bits_per_sample;
        if (frames == 0 || frames > 65536 ||
            channelCount != state->channels ||
            depth != state->bitsPerSample ||
            channelCount == 0 ||
            frames > std::numeric_limits<std::size_t>::max() / channelCount) {
            state->callbackError =
                "FLAC frame dimensions are inconsistent or exceed the bounded decoder block limit.";
            return FLAC__STREAM_DECODER_WRITE_STATUS_ABORT;
        }
        if (state->cachedFrames != state->cacheOffset) {
            state->callbackError =
                "FLAC decoder returned a second frame before the previous frame was consumed.";
            return FLAC__STREAM_DECODER_WRITE_STATUS_ABORT;
        }

        const std::uint64_t frameStart =
            frame->header.number_type == FLAC__FRAME_NUMBER_TYPE_SAMPLE_NUMBER
                ? frame->header.number.sample_number
                : static_cast<std::uint64_t>(frame->header.number.frame_number) *
                    state->maximumBlockSize;
        const std::uint64_t frameEnd = frameStart + frames;
        if (frameEnd > state->totalFrames) {
            state->callbackError =
                "FLAC frame extends beyond the STREAMINFO sample count.";
            return FLAC__STREAM_DECODER_WRITE_STATUS_ABORT;
        }
        std::uint32_t firstFrame = 0;
        if (state->seekInProgress) {
            if (frameEnd <= state->seekTarget)
                return FLAC__STREAM_DECODER_WRITE_STATUS_CONTINUE;
            if (frameStart > state->seekTarget) {
                state->callbackError =
                    "FLAC seeking skipped past the requested sample position.";
                return FLAC__STREAM_DECODER_WRITE_STATUS_ABORT;
            }
            firstFrame = static_cast<std::uint32_t>(
                state->seekTarget - frameStart);
            state->seekInProgress = false;
        } else if (frameStart != state->position) {
            state->callbackError =
                "FLAC frame sequence is discontinuous at the current sample position.";
            return FLAC__STREAM_DECODER_WRITE_STATUS_ABORT;
        }

        const std::uint32_t outputFrames = frames - firstFrame;
        const std::size_t values =
            static_cast<std::size_t>(outputFrames) * channelCount;
        state->samples.resize(values);
        const double denominator = static_cast<double>(
            std::uint64_t{1} << (depth - 1u));
        for (std::uint32_t frameIndex = 0; frameIndex < outputFrames; ++frameIndex) {
            for (std::uint32_t channel = 0; channel < channelCount; ++channel) {
                if (channels[channel] == nullptr) {
                    state->callbackError = "FLAC decoder returned a null channel buffer.";
                    return FLAC__STREAM_DECODER_WRITE_STATUS_ABORT;
                }
                const std::int32_t value =
                    channels[channel][frameIndex + firstFrame];
                const std::int64_t lower =
                    -(std::int64_t{1} << (depth - 1u));
                const std::int64_t upper =
                    (std::int64_t{1} << (depth - 1u)) - 1;
                if (value < lower || value > upper) {
                    state->callbackError =
                        "FLAC decoder returned a sample outside the declared PCM bit depth.";
                    return FLAC__STREAM_DECODER_WRITE_STATUS_ABORT;
                }
                state->samples[
                    static_cast<std::size_t>(frameIndex) * channelCount + channel] =
                        static_cast<double>(value) / denominator;
            }
        }
        state->cachedFrames = outputFrames;
        state->cacheOffset = 0;
        return FLAC__STREAM_DECODER_WRITE_STATUS_CONTINUE;
    } catch (...) {
        state->callbackError = "Insufficient memory while buffering a FLAC frame.";
        return FLAC__STREAM_DECODER_WRITE_STATUS_ABORT;
    }
}

void flacMetadataCallback(
    const FLAC__StreamDecoder*, const FLAC__StreamMetadata* metadata,
    void* clientData) {
    auto* state = static_cast<FlacDecoderState*>(clientData);
    if (state == nullptr || metadata == nullptr ||
        metadata->type != FLAC__METADATA_TYPE_STREAMINFO)
        return;
    const auto& streamInfo = metadata->data.stream_info;
    state->channels = streamInfo.channels;
    state->bitsPerSample = streamInfo.bits_per_sample;
    state->sampleRate = streamInfo.sample_rate;
    state->maximumBlockSize = streamInfo.max_blocksize;
    state->totalFrames = streamInfo.total_samples;
    state->streamInfoReceived = true;
}

void flacErrorCallback(
    const FLAC__StreamDecoder*, FLAC__StreamDecoderErrorStatus status,
    void* clientData) {
    auto* state = static_cast<FlacDecoderState*>(clientData);
    if (state == nullptr)
        return;
    try {
        const auto index = static_cast<std::size_t>(status);
        if (index < 5)
            state->callbackError = FLAC__StreamDecoderErrorStatusString[index];
        else
            state->callbackError = "Unknown FLAC stream decoder error.";
    } catch (...) {
        state->callbackError = "FLAC stream decoder reported a frame error.";
    }
}

bool readFlacFrames(FlacDecoderState& state, double* destination,
                    std::uint64_t requestedFrames, std::uint64_t& framesRead,
                    AudioFileError& error) {
    framesRead = 0;
    error = {};
    if (requestedFrames == 0)
        return true;
    if (destination == nullptr) {
        setError(error, "invalid-read-buffer",
            "A non-null destination buffer is required for audio decoding.");
        return false;
    }
    if (state.channels == 0 ||
        requestedFrames > std::numeric_limits<std::size_t>::max() / state.channels) {
        setError(error, "read-size-overflow",
            "Requested FLAC frame block exceeds the addressable buffer size.");
        return false;
    }

    while (framesRead < requestedFrames && state.position < state.totalFrames) {
        if (state.cacheOffset >= state.cachedFrames) {
            state.samples.clear();
            state.cachedFrames = 0;
            state.cacheOffset = 0;
            state.callbackError.clear();
            const FLAC__bool processed =
                FLAC__stream_decoder_process_single(state.decoder);
            const auto decoderStatus =
                FLAC__stream_decoder_get_state(state.decoder);
            if (!processed) {
                if (decoderStatus == FLAC__STREAM_DECODER_END_OF_STREAM) {
                    if (state.position == state.totalFrames)
                        break;
                    setError(error, "flac-stream-truncated",
                        "FLAC stream ended before the STREAMINFO sample count.");
                    return false;
                }
                const auto decoderState =
                    FLAC__stream_decoder_get_resolved_state_string(state.decoder);
                setError(error, "flac-decode-failed",
                    state.callbackError.empty()
                        ? (decoderState != nullptr
                            ? std::string("FLAC frame decode failed: ") + decoderState
                            : "FLAC frame decode failed.")
                        : std::string("FLAC frame decode failed: ") + state.callbackError);
                return false;
            }
            if (!state.callbackError.empty()) {
                setError(error, "flac-frame-invalid",
                    "FLAC frame validation failed: " + state.callbackError);
                return false;
            }
            if (state.cachedFrames == 0) {
                if (decoderStatus == FLAC__STREAM_DECODER_END_OF_STREAM) {
                    if (state.position == state.totalFrames)
                        break;
                    setError(error, "flac-stream-truncated",
                        "FLAC stream ended before the STREAMINFO sample count.");
                    return false;
                }
                if (state.seekInProgress)
                    continue;
                const auto decoderState =
                    FLAC__stream_decoder_get_resolved_state_string(state.decoder);
                setError(error, "flac-frame-missing",
                    decoderState != nullptr
                        ? std::string("FLAC decoder made no frame progress: ") + decoderState
                        : "FLAC decoder made no frame progress.");
                return false;
            }
        }

        const std::uint64_t remainingInCache =
            state.cachedFrames - state.cacheOffset;
        const std::uint64_t remainingInFile =
            state.totalFrames - state.position;
        const std::uint64_t count = std::min({
            requestedFrames - framesRead, remainingInCache, remainingInFile
        });
        const std::size_t sourceAt =
            static_cast<std::size_t>(state.cacheOffset) * state.channels;
        const std::size_t destinationAt =
            static_cast<std::size_t>(framesRead) * state.channels;
        const std::size_t sampleCount =
            static_cast<std::size_t>(count) * state.channels;
        std::copy_n(state.samples.data() + sourceAt, sampleCount,
                    destination + destinationAt);
        state.cacheOffset += static_cast<std::uint32_t>(count);
        state.position += count;
        framesRead += count;
    }
    return true;
}


FLAC__StreamDecoderWriteStatus flacVerifyWriteCallback(
    const FLAC__StreamDecoder*, const FLAC__Frame* frame,
    const FLAC__int32* const channels[], void* clientData) {
    auto* state = static_cast<FlacDecoderState*>(clientData);
    if (state != nullptr && state->cancel != nullptr &&
        state->cancel->load(std::memory_order_relaxed)) {
        state->callbackError = "cancelled";
        return FLAC__STREAM_DECODER_WRITE_STATUS_ABORT;
    }
    if (state == nullptr || frame == nullptr || channels == nullptr) {
        if (state != nullptr)
            state->callbackError = "FLAC verification returned invalid frame data.";
        return FLAC__STREAM_DECODER_WRITE_STATUS_ABORT;
    }
    const std::uint32_t frames = frame->header.blocksize;
    if (frames == 0 || frames > 65536 ||
        frame->header.channels != state->channels ||
        frame->header.bits_per_sample != state->bitsPerSample) {
        state->callbackError =
            "FLAC verification encountered inconsistent frame dimensions.";
        return FLAC__STREAM_DECODER_WRITE_STATUS_ABORT;
    }
    for (std::uint32_t channel = 0; channel < state->channels; ++channel) {
        if (channels[channel] == nullptr) {
            state->callbackError =
                "FLAC verification returned a null channel buffer.";
            return FLAC__STREAM_DECODER_WRITE_STATUS_ABORT;
        }
    }
    const std::uint64_t frameStart =
        frame->header.number_type == FLAC__FRAME_NUMBER_TYPE_SAMPLE_NUMBER
            ? frame->header.number.sample_number
            : static_cast<std::uint64_t>(frame->header.number.frame_number) *
                state->maximumBlockSize;
    if (frameStart != state->position ||
        frameStart + frames > state->totalFrames) {
        state->callbackError =
            "FLAC verification detected a discontinuous or out-of-range frame sequence.";
        return FLAC__STREAM_DECODER_WRITE_STATUS_ABORT;
    }
    state->position += frames;
    const std::uint64_t progressInterval =
        std::max<std::uint64_t>(1, state->sampleRate / 4u);
    if (state->progress &&
        (state->position == state->totalFrames ||
         state->position - state->lastProgressFrame >= progressInterval)) {
        try {
            state->lastProgressFrame = state->position;
            state->progress(state->position, state->totalFrames);
        } catch (...) {
            state->callbackError =
                "The FLAC integrity progress callback failed.";
            return FLAC__STREAM_DECODER_WRITE_STATUS_ABORT;
        }
    }
    return FLAC__STREAM_DECODER_WRITE_STATUS_CONTINUE;
}

bool verifyFlacIntegrity(const std::filesystem::path& path,
                        const AudioFileInfo& expectedInfo,
                        AudioFileError& error,
                        const std::atomic<bool>* cancel,
                        const AudioFileReader::IntegrityProgressCallback& progress) {
    error = {};
    FileHandle file = openBinaryFile(path);
    if (file == nullptr) {
        setError(error, "flac-integrity-open-failed",
            "Could not reopen FLAC file for whole-stream integrity validation.");
        return false;
    }
    FLAC__StreamDecoder* decoder = FLAC__stream_decoder_new();
    if (decoder == nullptr) {
        std::fclose(file);
        setError(error, "flac-integrity-allocation-failed",
            "Could not allocate a FLAC integrity-validation decoder.");
        return false;
    }
    FlacDecoderState state;
    state.cancel = cancel;
    state.progress = progress;
    if (!FLAC__stream_decoder_set_md5_checking(decoder, true)) {
        std::fclose(file);
        FLAC__stream_decoder_delete(decoder);
        setError(error, "flac-integrity-config-failed",
            "Could not enable FLAC STREAMINFO MD5 verification.");
        return false;
    }
    const auto initStatus = FLAC__stream_decoder_init_FILE(
        decoder, file, &flacVerifyWriteCallback,
        &flacMetadataCallback, &flacErrorCallback, &state);
    if (initStatus != FLAC__STREAM_DECODER_INIT_STATUS_OK) {
        std::fclose(file);
        FLAC__stream_decoder_delete(decoder);
        setError(error, "flac-integrity-init-failed",
            std::string("Could not initialize FLAC integrity validation: ") +
                FLAC__StreamDecoderInitStatusString[
                    static_cast<std::size_t>(initStatus)]);
        return false;
    }

    const bool processed =
        FLAC__stream_decoder_process_until_end_of_stream(decoder);
    const bool md5Valid = FLAC__stream_decoder_finish(decoder);
    FLAC__stream_decoder_delete(decoder);

    if (!state.streamInfoReceived ||
        state.channels != expectedInfo.channels ||
        state.sampleRate != expectedInfo.sampleRate ||
        state.bitsPerSample != expectedInfo.bitsPerSample ||
        state.totalFrames != expectedInfo.frames) {
        setError(error, "flac-integrity-metadata-changed",
            "FLAC STREAMINFO changed after the audio profile was opened.");
        return false;
    }
    if (state.callbackError == "cancelled") {
        setError(error, "cancelled",
            "FLAC whole-stream integrity validation was cancelled.");
        return false;
    }
    if (!state.callbackError.empty()) {
        setError(error, "flac-integrity-frame-invalid",
            "FLAC whole-stream validation failed: " + state.callbackError);
        return false;
    }
    if (!processed || !state.streamInfoReceived ||
        state.position != state.totalFrames) {
        setError(error, "flac-integrity-incomplete",
            "FLAC stream did not decode to its advertised STREAMINFO sample count.");
        return false;
    }
    if (!md5Valid) {
        setError(error, "flac-md5-mismatch",
            "FLAC decoded audio does not match the STREAMINFO MD5 checksum.");
        return false;
    }
    return true;
}


} // namespace

struct AudioFileReader::Impl {
    std::filesystem::path sourcePath;
    FileHandle file = nullptr;
    SNDFILE* decoder = nullptr;
    std::unique_ptr<NcwDecoderState> ncw;
    std::unique_ptr<FlacDecoderState> flac;
    AudioFileInfo fileInfo;
    sf_count_t position = 0;

    ~Impl() {
        if (flac != nullptr && flac->decoder != nullptr) {
            FLAC__stream_decoder_finish(flac->decoder);
            FLAC__stream_decoder_delete(flac->decoder);
            flac->decoder = nullptr;
        }
        if (decoder != nullptr) {
            sf_close(decoder);
            decoder = nullptr;
        }
        if (file != nullptr) {
            std::fclose(file);
            file = nullptr;
        }
    }
};

const char* audioContainerName(AudioContainer container) noexcept {
    switch (container) {
    case AudioContainer::Wav: return "WAV";
    case AudioContainer::WavEx: return "WAVEFORMATEX";
    case AudioContainer::Rf64: return "RF64";
    case AudioContainer::Wave64: return "Wave64";
    case AudioContainer::Aiff: return "AIFF/AIFF-C";
    case AudioContainer::Au: return "AU";
    case AudioContainer::Caf: return "CAF";
    case AudioContainer::Flac: return "FLAC";
    case AudioContainer::Ncw: return "NCW";
    default: return "unknown container";
    }
}

const char* audioEncodingName(AudioEncoding encoding) noexcept {
    switch (encoding) {
    case AudioEncoding::PcmUnsigned8: return "unsigned 8-bit PCM";
    case AudioEncoding::PcmSigned8: return "signed 8-bit PCM";
    case AudioEncoding::Pcm16: return "16-bit PCM";
    case AudioEncoding::Pcm24: return "24-bit PCM";
    case AudioEncoding::Pcm32: return "32-bit PCM";
    case AudioEncoding::Float32: return "32-bit IEEE float";
    case AudioEncoding::Float64: return "64-bit IEEE float";
    default: return "unsupported encoding";
    }
}

AudioFileReader::AudioFileReader(std::unique_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {}

AudioFileReader::~AudioFileReader() = default;

std::unique_ptr<AudioFileReader> AudioFileReader::open(
    const std::filesystem::path& path, AudioFileError& error) {
    error = {};
    std::string extension;
    if (!hasSupportedExtension(path, extension)) {
        setError(error, "unsupported-extension",
            "Unsupported audio filename extension: " + pathForMessage(path));
        return nullptr;
    }
    auto impl = std::make_unique<Impl>();
    impl->sourcePath = path;
    impl->file = openBinaryFile(path);
    if (impl->file == nullptr) {
        setError(error, "file-open-failed",
            "Could not open audio file: " + pathForMessage(path));
        return nullptr;
    }

    if (extension == ".ncw") {
        impl->ncw = std::make_unique<NcwDecoderState>();
        if (!initializeNcw(impl->file, path, *impl->ncw,
                           impl->fileInfo, error))
            return nullptr;
        return std::unique_ptr<AudioFileReader>(
            new AudioFileReader(std::move(impl)));
    }

    if (extension == ".flac") {
        impl->flac = std::make_unique<FlacDecoderState>();
        impl->flac->decoder = FLAC__stream_decoder_new();
        if (impl->flac->decoder == nullptr) {
            setError(error, "flac-decoder-allocation-failed",
                "Could not allocate the native FLAC stream decoder.");
            return nullptr;
        }
        if (!FLAC__stream_decoder_set_md5_checking(
                impl->flac->decoder, true)) {
            setError(error, "flac-decoder-config-failed",
                "Could not enable FLAC stream integrity checking.");
            return nullptr;
        }
        const auto initStatus = FLAC__stream_decoder_init_FILE(
            impl->flac->decoder, impl->file,
            &flacWriteCallback, &flacMetadataCallback,
            &flacErrorCallback, impl->flac.get());
        if (initStatus != FLAC__STREAM_DECODER_INIT_STATUS_OK) {
            setError(error, "flac-decoder-init-failed",
                std::string("Could not initialize native FLAC decoder: ") +
                    FLAC__StreamDecoderInitStatusString[
                        static_cast<std::size_t>(initStatus)]);
            return nullptr;
        }
        // init_FILE transfers ownership of the FILE handle to libFLAC.
        impl->file = nullptr;
        if (!FLAC__stream_decoder_process_until_end_of_metadata(
                impl->flac->decoder) ||
            !impl->flac->callbackError.empty()) {
            const auto decoderState =
                FLAC__stream_decoder_get_resolved_state_string(impl->flac->decoder);
            setError(error, "flac-metadata-invalid",
                impl->flac->callbackError.empty()
                    ? (decoderState != nullptr
                        ? std::string("Could not read FLAC STREAMINFO metadata: ") + decoderState
                        : "Could not read FLAC STREAMINFO metadata.")
                    : impl->flac->callbackError);
            return nullptr;
        }
        const auto& flac = *impl->flac;
        if (!flac.streamInfoReceived || flac.totalFrames == 0 ||
            flac.channels == 0 || flac.channels > 2 ||
            flac.sampleRate < 8000 || flac.sampleRate > 768000 ||
            flac.maximumBlockSize == 0 || flac.maximumBlockSize > 65536 ||
            (flac.bitsPerSample != 16 && flac.bitsPerSample != 24 &&
             flac.bitsPerSample != 32)) {
            setError(error, "unsupported-flac-streaminfo",
                "FLAC must contain non-empty mono/stereo signed PCM16/PCM24/PCM32 "
                "at a sample rate between 8 kHz and 768 kHz.");
            return nullptr;
        }
        impl->fileInfo.frames = flac.totalFrames;
        impl->fileInfo.sampleRate = flac.sampleRate;
        impl->fileInfo.channels = flac.channels;
        impl->fileInfo.bitsPerSample = flac.bitsPerSample;
        impl->fileInfo.container = AudioContainer::Flac;
        impl->fileInfo.encoding = flac.bitsPerSample == 16
            ? AudioEncoding::Pcm16
            : (flac.bitsPerSample == 24
                ? AudioEncoding::Pcm24 : AudioEncoding::Pcm32);
        return std::unique_ptr<AudioFileReader>(
            new AudioFileReader(std::move(impl)));
    }

    SF_INFO decoded {};
    impl->decoder = sf_open_virtual(
        &virtualIo(), SFM_READ, &decoded, impl->file);
    if (impl->decoder == nullptr) {
        const char* detail = sf_strerror(nullptr);
        setError(error, "audio-header-invalid",
            "Could not decode " + pathForMessage(path) + ": " +
            (detail != nullptr ? detail : "unrecognized or malformed audio header"));
        return nullptr;
    }

    const AudioContainer container = decodeContainer(decoded.format);
    if (container == AudioContainer::Unknown) {
        setError(error, "unsupported-container",
            "The detected audio container is not in the lossless measurement "
            "allowlist: " + pathForMessage(path));
        return nullptr;
    }

    const AudioEncoding encoding = decodeEncoding(decoded.format);
    if (encoding == AudioEncoding::Unknown) {
        const int subtype = decoded.format & SF_FORMAT_SUBMASK;
        const char* detail = sf_error_number(SF_ERR_UNSUPPORTED_ENCODING);
        setError(error, "unsupported-audio-encoding",
            "The file uses a compressed, companded, or unsupported sample "
            "encoding (subtype " + std::to_string(subtype) + "): " +
            pathForMessage(path) + ". Only linear PCM and IEEE float are accepted." +
            (detail != nullptr ? std::string(" Decoder: ") + detail : std::string{}));
        return nullptr;
    }

    if (decoded.frames <= 0 || decoded.samplerate <= 0 ||
        decoded.channels <= 0 || decoded.channels > 32) {
        setError(error, "invalid-audio-metadata",
            "Audio file has an empty frame stream or invalid sample-rate/channel "
            "metadata: " + pathForMessage(path));
        return nullptr;
    }

    impl->fileInfo.frames = static_cast<std::uint64_t>(decoded.frames);
    impl->fileInfo.sampleRate = static_cast<std::uint32_t>(decoded.samplerate);
    impl->fileInfo.channels = static_cast<std::uint32_t>(decoded.channels);
    impl->fileInfo.bitsPerSample = encodingBits(encoding);
    impl->fileInfo.container = container;
    impl->fileInfo.encoding = encoding;

    return std::unique_ptr<AudioFileReader>(
        new AudioFileReader(std::move(impl)));
}

const AudioFileInfo& AudioFileReader::info() const noexcept {
    return impl_->fileInfo;
}

const std::filesystem::path& AudioFileReader::path() const noexcept {
    return impl_->sourcePath;
}

bool AudioFileReader::readFrames(double* interleaved,
                                 std::uint64_t requestedFrames,
                                 std::uint64_t& framesRead,
                                 AudioFileError& error) {
    framesRead = 0;
    error = {};
    if (impl_ == nullptr) {
        setError(error, "reader-not-open", "Audio reader is not open.");
        return false;
    }
    if (impl_->ncw != nullptr) {
        return readNcwFrames(impl_->file, impl_->sourcePath, *impl_->ncw,
            interleaved, requestedFrames, framesRead, error);
    }
    if (impl_->flac != nullptr) {
        return readFlacFrames(*impl_->flac, interleaved,
            requestedFrames, framesRead, error);
    }
    if (impl_->decoder == nullptr) {
        setError(error, "reader-not-open", "Audio reader is not open.");
        return false;
    }
    if (requestedFrames == 0)
        return true;
    if (interleaved == nullptr) {
        setError(error, "invalid-read-buffer",
            "A non-null destination buffer is required for audio decoding.");
        return false;
    }
    if (requestedFrames > static_cast<std::uint64_t>(
            std::numeric_limits<sf_count_t>::max())) {
        setError(error, "read-size-overflow",
            "Requested audio block is larger than the decoder frame-count type.");
        return false;
    }

    const sf_count_t decodedFrames = sf_readf_double(
        impl_->decoder, interleaved, static_cast<sf_count_t>(requestedFrames));
    if (decodedFrames < 0) {
        const char* detail = sf_strerror(impl_->decoder);
        setError(error, "audio-read-failed",
            "Error reading " + pathForMessage(impl_->sourcePath) + ": " +
            (detail != nullptr ? detail : "unknown decoder error"));
        return false;
    }
    if (sf_error(impl_->decoder) != SF_ERR_NO_ERROR) {
        const char* detail = sf_strerror(impl_->decoder);
        setError(error, "audio-read-failed",
            "Error reading " + pathForMessage(impl_->sourcePath) + ": " +
            (detail != nullptr ? detail : "unknown decoder error"));
        return false;
    }
    framesRead = static_cast<std::uint64_t>(decodedFrames);
    impl_->position += decodedFrames;
    return true;
}

bool AudioFileReader::seekFrame(std::uint64_t frame, AudioFileError& error) {
    error = {};
    if (impl_ == nullptr) {
        setError(error, "reader-not-open", "Audio reader is not open.");
        return false;
    }
    if (impl_->ncw != nullptr) {
        if (frame > impl_->fileInfo.frames) {
            setError(error, "seek-out-of-range",
                "Requested frame offset is outside the audio file.");
            return false;
        }
        impl_->ncw->position = frame;
        return true;
    }
    if (impl_->flac != nullptr) {
        auto& flac = *impl_->flac;
        if (frame > impl_->fileInfo.frames) {
            setError(error, "seek-out-of-range",
                "Requested frame offset is outside the audio file.");
            return false;
        }
        flac.samples.clear();
        flac.cachedFrames = 0;
        flac.cacheOffset = 0;
        flac.callbackError.clear();
        if (frame == flac.totalFrames) {
            flac.position = frame;
            flac.seekInProgress = false;
            return true;
        }
        const std::uint64_t previousPosition = flac.position;
        flac.position = frame;
        flac.seekTarget = frame;
        flac.seekInProgress = true;
        if (!FLAC__stream_decoder_seek_absolute(flac.decoder, frame) ||
            !flac.callbackError.empty()) {
            const auto decoderState =
                FLAC__stream_decoder_get_resolved_state_string(flac.decoder);
            setError(error, "flac-seek-failed",
                !flac.callbackError.empty()
                    ? std::string("Could not seek in FLAC stream: ") + flac.callbackError
                    : (decoderState != nullptr
                        ? std::string("Could not seek in FLAC stream: ") + decoderState
                        : "Could not seek in FLAC stream."));
            flac.position = previousPosition;
            flac.seekInProgress = false;
            flac.samples.clear();
            flac.cachedFrames = 0;
            flac.cacheOffset = 0;
            return false;
        }
        return true;
    }
    if (impl_->decoder == nullptr) {
        setError(error, "reader-not-open", "Audio reader is not open.");
        return false;
    }
    if (frame > impl_->fileInfo.frames ||
        frame > static_cast<std::uint64_t>(
            std::numeric_limits<sf_count_t>::max())) {
        setError(error, "seek-out-of-range",
            "Requested frame offset is outside the audio file.");
        return false;
    }
    const sf_count_t position = sf_seek(
        impl_->decoder, static_cast<sf_count_t>(frame), SEEK_SET);
    if (position < 0) {
        const char* detail = sf_strerror(impl_->decoder);
        setError(error, "audio-seek-failed",
            "Could not seek in " + pathForMessage(impl_->sourcePath) + ": " +
            (detail != nullptr ? detail : "unknown decoder error"));
        return false;
    }
    impl_->position = position;
    return true;
}

std::uint64_t AudioFileReader::tellFrame() const noexcept {
    if (impl_ == nullptr)
        return 0;
    if (impl_->ncw != nullptr)
        return impl_->ncw->position;
    if (impl_->flac != nullptr)
        return impl_->flac->position;
    return impl_->position < 0
        ? 0 : static_cast<std::uint64_t>(impl_->position);
}

bool AudioFileReader::verifyIntegrity(
    AudioFileError& error, const std::atomic<bool>* cancel,
    const IntegrityProgressCallback& progress) const {
    error = {};
    if (cancel != nullptr && cancel->load(std::memory_order_relaxed)) {
        setError(error, "cancelled",
            "Audio integrity verification was cancelled.");
        return false;
    }
    if (impl_ == nullptr) {
        setError(error, "reader-not-open",
            "Audio reader is not open for integrity verification.");
        return false;
    }
    if (impl_->fileInfo.container != AudioContainer::Flac)
        return true;
    return verifyFlacIntegrity(
        impl_->sourcePath, impl_->fileInfo, error, cancel, progress);
}

} // namespace fmvst::measurement
