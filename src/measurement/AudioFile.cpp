#include "src/measurement/AudioFile.h"

#include <sndfile.h>

#include <algorithm>
#include <cstdio>
#include <limits>
#include <memory>
#include <string>
#include <iterator>
#include <utility>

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
    static const SF_VIRTUAL_IO value {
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
        ".aif", ".aiff", ".aifc", ".flac", ".caf", ".au"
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

} // namespace

struct AudioFileReader::Impl {
    std::filesystem::path sourcePath;
    FileHandle file = nullptr;
    SNDFILE* decoder = nullptr;
    AudioFileInfo fileInfo;
    sf_count_t position = 0;

    ~Impl() {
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
        if (lowerAscii(path.extension().string()) == ".ncw") {
            setError(error, "native-ncw-not-ported",
                "NCW is recognized but its validated block decoder has not yet "
                "been ported to the native measurement engine.");
        } else {
            setError(error, "unsupported-extension",
                "Unsupported audio filename extension: " + pathForMessage(path));
        }
        return nullptr;
    }
    if (extension == ".flac") {
        setError(error, "native-flac-codec-pending",
            "FLAC is recognized by the library scanner, but this build has not "
            "yet enabled the native FLAC codec. Use a linear PCM/IEEE-float "
            "recording until the codec-enabled native build is available.");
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
    if (impl_ == nullptr || impl_->decoder == nullptr) {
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
    if (impl_ == nullptr || impl_->decoder == nullptr) {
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
    return impl_ == nullptr || impl_->position < 0
        ? 0 : static_cast<std::uint64_t>(impl_->position);
}

} // namespace fmvst::measurement
