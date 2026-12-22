// Compact PCM24 transient bank for the Meta Piano hybrid attack renderer.
// The first 400 ms preserve the actual sampled hammer/string waveform. The
// additive engine then takes over for sustained partial motion and resonance.
#pragma once

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace fmvst {

class MetaPianoAttackBank {
public:
    static constexpr int kLowestMidi = 21;
    static constexpr int kKeys = 88;
    static constexpr int kLayers = 4;
    static constexpr int kChannels = 2;
    static constexpr int kBits = 24;
    static constexpr int kSampleRate = 48000;
    static constexpr uint32_t kSchemaVersion = 2;

    static std::shared_ptr<const MetaPianoAttackBank> loadShared(
        const std::filesystem::path& path) {
        if (path.empty())
            return {};

        static std::mutex mutex;
        static std::unordered_map<std::wstring,
            std::weak_ptr<const MetaPianoAttackBank>> cache;

        const std::wstring key = path.lexically_normal().wstring();
        std::lock_guard<std::mutex> guard(mutex);
        const auto found = cache.find(key);
        if (found != cache.end()) {
            if (auto existing = found->second.lock())
                return existing;
        }

        auto bank = std::shared_ptr<MetaPianoAttackBank>(new MetaPianoAttackBank());
        if (!bank->load(path))
            return {};
        std::shared_ptr<const MetaPianoAttackBank> immutable = bank;
        cache[key] = immutable;
        return immutable;
    }

    bool valid() const {
        return !pcm_.empty() && frames_ > 0 &&
               sourceOnsetFrames_.size() == size_t(kKeys * kLayers);
    }
    int frames() const { return frames_; }

    const int32_t* sample(int midi, int layer) const {
        if (!valid() || midi < kLowestMidi || midi >= kLowestMidi + kKeys ||
            layer < 1 || layer > kLayers)
            return nullptr;
        const size_t sampleIndex =
            size_t(midi - kLowestMidi) * size_t(kLayers) + size_t(layer - 1);
        const size_t offset = sampleIndex * size_t(frames_) * size_t(kChannels);
        if (offset + size_t(frames_) * size_t(kChannels) > pcm_.size())
            return nullptr;
        return pcm_.data() + offset;
    }

    uint32_t sourceOnsetFrame(int midi, int layer) const {
        if (midi < kLowestMidi || midi >= kLowestMidi + kKeys ||
            layer < 1 || layer > kLayers || sourceOnsetFrames_.empty())
            return 0;
        const size_t index =
            size_t(midi - kLowestMidi) * size_t(kLayers) + size_t(layer - 1);
        return sourceOnsetFrames_[index];
    }

    static float toFloat(int32_t sample24) {
        return float(sample24) * (1.0f / 8388608.0f);
    }

private:
    std::vector<int32_t> pcm_;
    std::vector<uint32_t> sourceOnsetFrames_;
    int frames_ = 0;

    bool load(const std::filesystem::path& path) {
        std::ifstream stream(path, std::ios::binary);
        if (!stream)
            return false;

        char magic[4] {};
        uint32_t fields[7] {};
        stream.read(magic, sizeof(magic));
        stream.read(reinterpret_cast<char*>(fields), sizeof(fields));
        if (!stream || magic[0] != 'M' || magic[1] != 'T' ||
            magic[2] != 'P' || magic[3] != 'A')
            return false;

        const uint32_t version = fields[0];
        const uint32_t sampleRate = fields[1];
        const uint32_t frameCount = fields[2];
        const uint32_t keyCount = fields[3];
        const uint32_t layerCount = fields[4];
        const uint32_t channelCount = fields[5];
        const uint32_t bitDepth = fields[6];
        if (version != kSchemaVersion || sampleRate != kSampleRate ||
            keyCount != kKeys || layerCount != kLayers ||
            channelCount != kChannels || bitDepth != kBits ||
            frameCount == 0 || frameCount > sampleRate)
            return false;

        const uint64_t valueCount = uint64_t(keyCount) * layerCount *
                                    frameCount * channelCount;
        if (valueCount > uint64_t(std::numeric_limits<size_t>::max()) ||
            valueCount > uint64_t(std::numeric_limits<std::streamsize>::max() / 3))
            return false;

        const size_t sampleCount = static_cast<size_t>(valueCount);
        const size_t sourceCount = size_t(keyCount) * size_t(layerCount);
        sourceOnsetFrames_.resize(sourceCount);
        stream.read(reinterpret_cast<char*>(sourceOnsetFrames_.data()),
                    static_cast<std::streamsize>(sourceCount * sizeof(uint32_t)));
        if (!stream)
            return false;
        for (uint32_t offset : sourceOnsetFrames_) {
            if (offset >= sampleRate * 2u)
                return false;
        }

        std::vector<uint8_t> packed(sampleCount * 3u);
        stream.read(reinterpret_cast<char*>(packed.data()),
                    static_cast<std::streamsize>(packed.size()));
        if (!stream || stream.peek() != std::ifstream::traits_type::eof())
            return false;

        pcm_.resize(sampleCount);
        for (size_t i = 0; i < sampleCount; ++i) {
            const size_t offset = i * 3u;
            uint32_t value = uint32_t(packed[offset]) |
                             (uint32_t(packed[offset + 1]) << 8) |
                             (uint32_t(packed[offset + 2]) << 16);
            if ((value & 0x00800000u) != 0)
                value |= 0xFF000000u;
            pcm_[i] = static_cast<int32_t>(value);
        }
        frames_ = static_cast<int>(frameCount);
        return true;
    }
};

} // namespace fmvst
