#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <filesystem>
#include <memory>
#include <string>

namespace fmvst::measurement {

enum class AudioContainer {
    Unknown, Wav, WavEx, Rf64, Wave64, Aiff, Au, Caf, Flac, Ncw
};

enum class AudioEncoding {
    Unknown, PcmUnsigned8, PcmSigned8, Pcm16, Pcm24, Pcm32, Float32, Float64
};

struct AudioFileInfo {
    std::uint64_t frames = 0;
    std::uint32_t sampleRate = 0;
    std::uint32_t channels = 0;
    std::uint32_t bitsPerSample = 0;
    AudioContainer container = AudioContainer::Unknown;
    AudioEncoding encoding = AudioEncoding::Unknown;
};

struct AudioFileError {
    std::string code;
    std::string message;
    explicit operator bool() const noexcept { return !code.empty(); }
};

// Bounded-memory, forward/seekable audio input. Samples are returned as
// interleaved double values normalized by libsndfile's PCM conversion rules.
// The wrapper accepts only the project's lossless PCM/IEEE-float allowlist;
// lossy/companded subtypes are rejected even if the decoder can read them.
class AudioFileReader final {
public:
    static std::unique_ptr<AudioFileReader> open(
        const std::filesystem::path& path, AudioFileError& error);
    ~AudioFileReader();

    AudioFileReader(const AudioFileReader&) = delete;
    AudioFileReader& operator=(const AudioFileReader&) = delete;

    const AudioFileInfo& info() const noexcept;
    const std::filesystem::path& path() const noexcept;

    // Returns false only for invalid arguments or decoder errors. A successful
    // read may return fewer frames at end-of-file, including zero.
    bool readFrames(double* interleaved, std::uint64_t requestedFrames,
                    std::uint64_t& framesRead, AudioFileError& error);
    bool seekFrame(std::uint64_t frame, AudioFileError& error);
    std::uint64_t tellFrame() const noexcept;

    // Performs a separate bounded whole-file pass for container-level checksums.
    // WAV/AIFF/NCW currently have no additional whole-stream checksum contract.
    using IntegrityProgressCallback =
        std::function<void(std::uint64_t processedFrames, std::uint64_t totalFrames)>;

    bool verifyIntegrity(AudioFileError& error,
                         const std::atomic<bool>* cancel = nullptr,
                         const IntegrityProgressCallback& progress = {}) const;

private:
    struct Impl;
    explicit AudioFileReader(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

const char* audioContainerName(AudioContainer container) noexcept;
const char* audioEncodingName(AudioEncoding encoding) noexcept;

} // namespace fmvst::measurement
