// Optional native Kontakt-zone sample playback layer.
// The parametric engine remains the default path; this module is used only
// when a matching authorized Kontakt playback bank is loaded.
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <vector>

namespace fmvst {

struct KontaktLoopData {
    std::uint32_t mode = 0;       // 0=off, 1/3=forward, 2/4=ping-pong
    std::uint32_t start = 0;      // source frames
    std::uint32_t length = 0;     // source frames
    std::uint32_t crossfadeUs = 0;
    std::uint32_t count = 0;      // 0=infinite
    float tuningCents = 0.0f;
};

struct KontaktSampleData {
    std::uint32_t sampleRate = 0;
    std::uint32_t channels = 0;
    std::uint64_t frames = 0;
    std::vector<float> interleaved;
};

struct KontaktZoneData {
    std::uint32_t zoneId = 0;
    std::uint32_t sampleIndex = 0;
    std::uint32_t groupIndex = 0;
    std::uint32_t roundRobinClass = 0;   // 0=no RR, otherwise class + 1
    std::uint32_t roundRobinPosition = 0;
    std::uint32_t lowKey = 0, highKey = 127, rootKey = 60;
    std::uint32_t lowVelocity = 1, highVelocity = 127;
    std::uint32_t fadeLowKey = 0, fadeHighKey = 0;
    std::uint32_t fadeLowVelocity = 0, fadeHighVelocity = 0;
    std::uint32_t sampleStart = 0, sampleEnd = 0, sampleModRange = 0;
    std::uint32_t zoneSampleRate = 0;
    float tuneCents = 0.0f;
    float volumeDb = 0.0f;
    float panPercent = 0.0f;
    std::array<KontaktLoopData, 8> loops {};
    std::uint32_t loopCount = 0;
};

class KontaktPlaybackBank {
public:
    KontaktPlaybackBank() noexcept {
        for (auto& counter : counters_)
            counter.store(0, std::memory_order_relaxed);
    }

    static constexpr std::size_t kMaximumBytes = 1024u * 1024u * 1024u;
    static constexpr std::uint32_t kMaximumZones = 262144;
    static constexpr std::uint32_t kMaximumSamples = 65536;
    static constexpr std::uint32_t kMaximumRoundRobinClasses = 4097;

    std::vector<KontaktZoneData> zones;
    std::vector<KontaktSampleData> samples;

    static std::shared_ptr<KontaktPlaybackBank> load(
        const void* bytes, std::size_t size, std::string* error = nullptr) {
        auto fail = [error](const char* message) {
            if (error != nullptr) *error = message;
            return std::shared_ptr<KontaktPlaybackBank>{};
        };
        if (bytes == nullptr || size < 20 || size > kMaximumBytes)
            return fail("Kontakt playback bank is empty or exceeds the 1 GiB limit.");

        const auto* data = static_cast<const std::uint8_t*>(bytes);
        static constexpr char magic[8] = {'P','P','K','T','B','K','1','\0'};
        if (std::memcmp(data, magic, sizeof(magic)) != 0)
            return fail("Unsupported PURE PIANO Kontakt playback bank signature.");

        struct Reader {
            const std::uint8_t* data = nullptr;
            std::size_t size = 0;
            std::size_t offset = 0;
            bool readU32(std::uint32_t& value) {
                if (offset > size || size - offset < 4) return false;
                value = std::uint32_t(data[offset]) |
                    (std::uint32_t(data[offset + 1]) << 8) |
                    (std::uint32_t(data[offset + 2]) << 16) |
                    (std::uint32_t(data[offset + 3]) << 24);
                offset += 4;
                return true;
            }
            bool readF32(float& value) {
                std::uint32_t bits = 0;
                if (!readU32(bits)) return false;
                std::memcpy(&value, &bits, sizeof(value));
                return std::isfinite(value);
            }
            bool readFloats(std::vector<float>& values, std::size_t count) {
                if (count > (size - std::min(size, offset)) / 4) return false;
                values.resize(count);
                for (float& value : values)
                    if (!readF32(value)) return false;
                return true;
            }
        } reader {data, size, 8};

        std::uint32_t version = 0, sampleCount = 0, zoneCount = 0;
        if (!reader.readU32(version) || version != 1 ||
            !reader.readU32(sampleCount) || !reader.readU32(zoneCount) ||
            sampleCount == 0 || sampleCount > kMaximumSamples ||
            zoneCount == 0 || zoneCount > kMaximumZones)
            return fail("Kontakt playback bank header or dimensions are invalid.");

        auto bank = std::make_shared<KontaktPlaybackBank>();
        try {
            bank->zones.reserve(zoneCount);
            bank->samples.reserve(sampleCount);
            for (std::uint32_t i = 0; i < zoneCount; ++i) {
                KontaktZoneData zone;
                std::uint32_t* fields[] = {
                    &zone.zoneId, &zone.sampleIndex, &zone.groupIndex,
                    &zone.roundRobinClass, &zone.roundRobinPosition,
                    &zone.lowKey, &zone.highKey, &zone.rootKey,
                    &zone.lowVelocity, &zone.highVelocity,
                    &zone.fadeLowKey, &zone.fadeHighKey,
                    &zone.fadeLowVelocity, &zone.fadeHighVelocity,
                    &zone.sampleStart, &zone.sampleEnd, &zone.sampleModRange,
                    &zone.zoneSampleRate
                };
                for (auto* field : fields)
                    if (!reader.readU32(*field))
                        return fail("A Kontakt zone record is truncated.");
                if (!reader.readF32(zone.tuneCents) ||
                    !reader.readF32(zone.volumeDb) ||
                    !reader.readF32(zone.panPercent) ||
                    !reader.readU32(zone.loopCount) || zone.loopCount > 8)
                    return fail("A Kontakt zone playback field is invalid.");
                if (zone.sampleIndex >= sampleCount ||
                    zone.lowKey > zone.highKey || zone.highKey > 127 ||
                    zone.rootKey > 127 || zone.lowVelocity < 1 ||
                    zone.lowVelocity > zone.highVelocity || zone.highVelocity > 127 ||
                    zone.roundRobinClass >= kMaximumRoundRobinClasses ||
                    (zone.roundRobinClass == 0 && zone.roundRobinPosition != 0) ||
                    (zone.roundRobinClass != 0 && zone.roundRobinPosition == 0))
                    return fail("A Kontakt zone contains an out-of-range mapping value.");
                zone.panPercent = std::clamp(zone.panPercent, -100.0f, 100.0f);
                zone.volumeDb = std::clamp(zone.volumeDb, -36.0f, 36.0f);
                zone.tuneCents = std::clamp(zone.tuneCents, -3600.0f, 3600.0f);
                for (std::uint32_t loopIndex = 0; loopIndex < zone.loopCount; ++loopIndex) {
                    auto& loop = zone.loops[loopIndex];
                    if (!reader.readU32(loop.mode) ||
                        !reader.readU32(loop.start) ||
                        !reader.readU32(loop.length) ||
                        !reader.readU32(loop.crossfadeUs) ||
                        !reader.readU32(loop.count) ||
                        !reader.readF32(loop.tuningCents) ||
                        loop.mode > 4)
                        return fail("A Kontakt loop record is invalid or truncated.");
                    loop.tuningCents = std::clamp(loop.tuningCents, -3600.0f, 3600.0f);
                }
                bank->zones.push_back(zone);
            }

            std::uint64_t totalFrames = 0;
            for (std::uint32_t i = 0; i < sampleCount; ++i) {
                KontaktSampleData sample;
                std::uint32_t frameCount = 0;
                if (!reader.readU32(sample.sampleRate) ||
                    !reader.readU32(sample.channels) ||
                    !reader.readU32(frameCount) ||
                    sample.sampleRate < 8000 || sample.sampleRate > 384000 ||
                    sample.channels < 1 || sample.channels > 2 || frameCount == 0)
                    return fail("A Kontakt sample header is invalid.");
                sample.frames = frameCount;
                if (sample.frames > 100000000u ||
                    totalFrames > 200000000u - sample.frames)
                    return fail("Kontakt playback bank exceeds the 200-million-frame safety limit.");
                totalFrames += sample.frames;
                const std::uint64_t values = sample.frames * sample.channels;
                if (values > std::numeric_limits<std::size_t>::max() ||
                    values > (reader.size - std::min(reader.size, reader.offset)) / 4)
                    return fail("A Kontakt sample payload is truncated or too large.");
                if (!reader.readFloats(sample.interleaved, static_cast<std::size_t>(values)))
                    return fail("A Kontakt sample contains invalid or non-finite PCM.");
                bank->samples.push_back(std::move(sample));
            }
        } catch (...) {
            return fail("Insufficient memory to load the Kontakt playback bank.");
        }

        if (reader.offset != reader.size)
            return fail("Kontakt playback bank contains unexpected trailing bytes.");
        for (const auto& zone : bank->zones) {
            const auto& sample = bank->samples[zone.sampleIndex];
            const std::uint64_t end = zone.sampleEnd == 0
                ? sample.frames : std::min<std::uint64_t>(zone.sampleEnd, sample.frames);
            if (zone.sampleStart >= end)
                return fail("A Kontakt zone sample start/end range is invalid.");
            for (std::uint32_t i = 0; i < zone.loopCount; ++i) {
                const auto& loop = zone.loops[i];
                if (loop.mode == 0) continue;
                if (loop.length == 0 || loop.start >= end ||
                    std::uint64_t(loop.start) + loop.length > end)
                    return fail("A Kontakt loop lies outside its zone sample range.");
            }
        }
        if (error != nullptr) error->clear();
        return bank;
    }

    bool serialize(std::vector<char>& output,
                   std::string* error = nullptr) const {
        auto fail = [error](const char* message) {
            if (error != nullptr) *error = message;
            return false;
        };
        output.clear();
        auto writeBytes = [&output](const void* bytes, std::size_t count) {
            if (count > kMaximumBytes - std::min(kMaximumBytes, output.size()))
                return false;
            const auto* first = static_cast<const char*>(bytes);
            output.insert(output.end(), first, first + count);
            return true;
        };
        auto writeU32 = [&writeBytes](std::uint32_t value) {
            const std::uint8_t bytes[4] = {
                static_cast<std::uint8_t>(value & 0xffu),
                static_cast<std::uint8_t>((value >> 8) & 0xffu),
                static_cast<std::uint8_t>((value >> 16) & 0xffu),
                static_cast<std::uint8_t>((value >> 24) & 0xffu)
            };
            return writeBytes(bytes, sizeof(bytes));
        };
        auto writeF32 = [&writeU32](float value) {
            if (!std::isfinite(value))
                return false;
            std::uint32_t bits = 0;
            std::memcpy(&bits, &value, sizeof(bits));
            return writeU32(bits);
        };

        try {
            static constexpr char magic[8] = {'P','P','K','T','B','K','1','\0'};
            if (!writeBytes(magic, sizeof(magic)) ||
                !writeU32(1) ||
                !writeU32(static_cast<std::uint32_t>(samples.size())) ||
                !writeU32(static_cast<std::uint32_t>(zones.size())))
                return fail("Kontakt playback bank exceeds the 1 GiB serialization limit.");

            for (const auto& zone : zones) {
                const std::uint32_t fields[] = {
                    zone.zoneId, zone.sampleIndex, zone.groupIndex,
                    zone.roundRobinClass, zone.roundRobinPosition,
                    zone.lowKey, zone.highKey, zone.rootKey,
                    zone.lowVelocity, zone.highVelocity,
                    zone.fadeLowKey, zone.fadeHighKey,
                    zone.fadeLowVelocity, zone.fadeHighVelocity,
                    zone.sampleStart, zone.sampleEnd, zone.sampleModRange,
                    zone.zoneSampleRate
                };
                for (const auto value : fields)
                    if (!writeU32(value))
                        return fail("Kontakt playback bank exceeds the 1 GiB serialization limit.");
                if (zone.loopCount > 8 ||
                    !writeF32(zone.tuneCents) ||
                    !writeF32(zone.volumeDb) ||
                    !writeF32(zone.panPercent) ||
                    !writeU32(zone.loopCount))
                    return fail("Kontakt playback metadata cannot be serialized.");
                for (std::uint32_t i = 0; i < zone.loopCount; ++i) {
                    const auto& loop = zone.loops[i];
                    if (loop.mode > 4 || !writeU32(loop.mode) ||
                        !writeU32(loop.start) || !writeU32(loop.length) ||
                        !writeU32(loop.crossfadeUs) || !writeU32(loop.count) ||
                        !writeF32(loop.tuningCents))
                        return fail("Kontakt loop metadata cannot be serialized.");
                }
            }

            for (const auto& sample : samples) {
                if (sample.frames == 0 ||
                    sample.frames > std::numeric_limits<std::uint32_t>::max() ||
                    sample.channels < 1 || sample.channels > 2 ||
                    sample.interleaved.size() !=
                        static_cast<std::size_t>(sample.frames * sample.channels))
                    return fail("Kontakt PCM sample dimensions cannot be serialized.");
                if (!writeU32(sample.sampleRate) || !writeU32(sample.channels) ||
                    !writeU32(static_cast<std::uint32_t>(sample.frames)))
                    return fail("Kontakt playback bank exceeds the 1 GiB serialization limit.");
                for (const float value : sample.interleaved)
                    if (!writeF32(value))
                        return fail("Kontakt PCM contains non-finite samples.");
            }
        } catch (...) {
            output.clear();
            return fail("Insufficient memory to serialize the Kontakt playback bank.");
        }
        if (error != nullptr) error->clear();
        return true;
    }

    // Per-instrument sequence counters. The bank is immutable apart from these
    // atomics and can be shared safely by all voices in one plug-in instance.
    std::uint32_t nextRoundRobin(std::uint32_t rrClass,
                                 std::uint32_t positions) const noexcept {
        if (rrClass == 0 || positions == 0) return 0;
        const std::size_t index = static_cast<std::size_t>(
            rrClass % kMaximumRoundRobinClasses);
        return counters_[index].fetch_add(1, std::memory_order_relaxed) % positions + 1;
    }

private:
    mutable std::array<std::atomic<std::uint32_t>, kMaximumRoundRobinClasses> counters_ {};
};

class KontaktPlaybackVoice {
    struct Layer {
        const KontaktSampleData* sample = nullptr;
        const KontaktZoneData* zone = nullptr;
        double position = 0.0;
        double rate = 1.0;
        double loopStart = 0.0;
        double loopEnd = 0.0;
        double crossfadeFrames = 0.0;
        float weight = 0.0f;
        float gain = 1.0f;
        float panLeft = 0.70710678f;
        float panRight = 0.70710678f;
        int direction = 1;
        std::uint32_t loopMode = 0;
        std::uint32_t loopCount = 0;
        std::uint32_t repeats = 0;
        float loopTuningCents = 0.0f;
        bool released = false;
        bool active = false;
    };

public:
    static constexpr std::size_t kMaximumLayers = 16;
    static constexpr std::size_t kMaximumRoundRobinPositions = 128;

    bool start(std::shared_ptr<const KontaktPlaybackBank> bank,
               int midi, int velocity, double outputRate,
               float sampleStartModulation = 0.0f) noexcept {
        reset();
        if (!bank || bank->zones.empty() || !std::isfinite(outputRate) ||
            outputRate < 8000.0 || outputRate > 384000.0)
            return false;
        bank_ = std::move(bank);
        midi = std::clamp(midi, 0, 127);
        velocity = std::clamp(velocity, 1, 127);
        const float modulation = std::isfinite(sampleStartModulation)
            ? std::clamp(sampleStartModulation, 0.0f, 1.0f) : 0.0f;

        struct RoundRobinSelection {
            std::uint32_t classId = 0;
            std::array<std::uint32_t, kMaximumRoundRobinPositions> positions {};
            std::size_t count = 0;
        };
        std::array<RoundRobinSelection, kMaximumLayers> rrSelections {};
        std::size_t rrSelectionCount = 0;
        std::array<std::uint32_t, KontaktPlaybackBank::kMaximumRoundRobinClasses>
            selectedPositions {};
        for (const auto& zone : bank_->zones) {
            if (midi < int(zone.lowKey) || midi > int(zone.highKey) ||
                velocity < int(zone.lowVelocity) || velocity > int(zone.highVelocity) ||
                zone.roundRobinClass == 0)
                continue;
            const float weight = axisWeight(
                midi, zone.lowKey, zone.highKey,
                zone.fadeLowKey, zone.fadeHighKey) *
                axisWeight(velocity, zone.lowVelocity, zone.highVelocity,
                zone.fadeLowVelocity, zone.fadeHighVelocity);
            if (weight <= 1.0e-6f)
                continue;
            std::size_t selectionIndex = 0;
            while (selectionIndex < rrSelectionCount &&
                   rrSelections[selectionIndex].classId != zone.roundRobinClass)
                ++selectionIndex;
            if (selectionIndex == rrSelectionCount) {
                if (rrSelectionCount >= rrSelections.size())
                    return false;
                rrSelections[rrSelectionCount].classId = zone.roundRobinClass;
                ++rrSelectionCount;
            }
            auto& selection = rrSelections[selectionIndex];
            bool alreadyPresent = false;
            for (std::size_t i = 0; i < selection.count; ++i)
                alreadyPresent = alreadyPresent ||
                    selection.positions[i] == zone.roundRobinPosition;
            if (!alreadyPresent) {
                if (selection.count >= selection.positions.size())
                    return false;
                selection.positions[selection.count++] = zone.roundRobinPosition;
            }
        }
        for (std::size_t i = 0; i < rrSelectionCount; ++i) {
            auto& selection = rrSelections[i];
            std::sort(selection.positions.begin(),
                      selection.positions.begin() + selection.count);
            if (selection.count != 0) {
                const std::uint32_t selected = bank_->nextRoundRobin(
                    selection.classId, static_cast<std::uint32_t>(selection.count));
                selectedPositions[selection.classId] =
                    selection.positions[selected - 1];
            }
        }

        std::array<const KontaktZoneData*, kMaximumLayers> selectedZones {};
        std::array<float, kMaximumLayers> selectedWeights {};
        std::size_t selectedCount = 0;
        for (const auto& zone : bank_->zones) {
            if (midi < int(zone.lowKey) || midi > int(zone.highKey) ||
                velocity < int(zone.lowVelocity) || velocity > int(zone.highVelocity))
                continue;
            if (zone.roundRobinClass != 0 &&
                selectedPositions[zone.roundRobinClass] != zone.roundRobinPosition)
                continue;
            const float keyWeight = axisWeight(
                midi, zone.lowKey, zone.highKey,
                zone.fadeLowKey, zone.fadeHighKey);
            const float velocityWeight = axisWeight(
                velocity, zone.lowVelocity, zone.highVelocity,
                zone.fadeLowVelocity, zone.fadeHighVelocity);
            const float weight = keyWeight * velocityWeight;
            if (weight <= 1.0e-6f)
                continue;
            if (selectedCount < kMaximumLayers) {
                selectedZones[selectedCount] = &zone;
                selectedWeights[selectedCount++] = weight;
            } else {
                std::size_t weakest = 0;
                for (std::size_t i = 1; i < selectedCount; ++i)
                    if (selectedWeights[i] < selectedWeights[weakest]) weakest = i;
                if (weight > selectedWeights[weakest]) {
                    selectedZones[weakest] = &zone;
                    selectedWeights[weakest] = weight;
                }
            }
        }
        if (selectedCount == 0) {
            bank_.reset();
            return false;
        }

        float squaredWeights = 0.0f;
        for (std::size_t i = 0; i < selectedCount; ++i)
            squaredWeights += selectedWeights[i] * selectedWeights[i];
        const float normalization = squaredWeights > 1.0e-12f
            ? 1.0f / std::sqrt(squaredWeights) : 1.0f;

        for (std::size_t i = 0; i < selectedCount; ++i) {
            const auto& zone = *selectedZones[i];
            const auto& sample = bank_->samples[zone.sampleIndex];
            auto& layer = layers_[i];
            layer.zone = &zone;
            layer.sample = &sample;
            const std::int64_t modulationFrames = static_cast<std::int64_t>(
                std::llround(double(zone.sampleModRange) * modulation));
            const std::int64_t startFrame = std::int64_t(zone.sampleStart) + modulationFrames;
            const std::uint64_t sampleEnd = zone.sampleEnd == 0
                ? sample.frames : std::min<std::uint64_t>(zone.sampleEnd, sample.frames);
            const std::uint64_t start = static_cast<std::uint64_t>(
                std::clamp<std::int64_t>(startFrame, 0, static_cast<std::int64_t>(sampleEnd - 1)));
            layer.position = double(start);
            const double semitones = double(midi) - double(zone.rootKey) +
                                     double(zone.tuneCents) / 100.0;
            layer.rate = double(sample.sampleRate) / outputRate *
                         std::pow(2.0, semitones / 12.0);
            layer.rate = std::clamp(layer.rate, 1.0 / 64.0, 64.0);
            const float volume = std::pow(10.0f, zone.volumeDb / 20.0f);
            const float pan = std::clamp(zone.panPercent / 100.0f, -1.0f, 1.0f);
            const float angle = (pan + 1.0f) * 0.7853981633974483f;
            layer.gain = volume;
            layer.panLeft = std::cos(angle);
            layer.panRight = std::sin(angle);
            layer.weight = selectedWeights[i] * normalization;
            layer.direction = 1;
            layer.released = false;
            layer.active = true;

            for (std::uint32_t loopIndex = 0; loopIndex < zone.loopCount; ++loopIndex) {
                const auto& loop = zone.loops[loopIndex];
                if (loop.mode == 0 || loop.length == 0)
                    continue;
                layer.loopMode = loop.mode;
                layer.loopStart = double(loop.start);
                layer.loopEnd = double(loop.start + loop.length);
                layer.crossfadeFrames = std::min(
                    double(loop.crossfadeUs) * double(sample.sampleRate) / 1000000.0,
                    double(loop.length) * 0.5);
                layer.loopCount = loop.count;
                layer.loopTuningCents = loop.tuningCents;
                break; // One active Kontakt sustain loop is selected per zone.
            }
        }
        sampleRate_ = outputRate;
        fadeGain_ = 1.0f;
        fadeStep_ = 0.0f;
        killing_ = false;
        layerCount_ = selectedCount;
        return true;
    }

    void noteOff() noexcept {
        for (std::size_t i = 0; i < layerCount_; ++i)
            layers_[i].released = true;
    }

    void kill() noexcept {
        if (!active() || killing_)
            return;
        killing_ = true;
        fadeGain_ = 1.0f;
        fadeStep_ = float(1.0 / std::max(1.0, 0.006 * sampleRate_));
    }

    bool active() const noexcept {
        for (std::size_t i = 0; i < layerCount_; ++i)
            if (layers_[i].active) return true;
        return false;
    }

    void reset() noexcept {
        for (auto& layer : layers_) layer = {};
        layerCount_ = 0;
        bank_.reset();
        sampleRate_ = 48000.0;
        fadeGain_ = 1.0f;
        fadeStep_ = 0.0f;
        killing_ = false;
    }

    void render(float* left, float* right, int frames) noexcept {
        if (left == nullptr || right == nullptr || frames <= 0)
            return;
        for (int frame = 0; frame < frames; ++frame) {
            float outLeft = 0.0f, outRight = 0.0f;
            for (std::size_t i = 0; i < layerCount_; ++i) {
                auto& layer = layers_[i];
                if (!layer.active) continue;
                float sampleLeft = 0.0f, sampleRight = 0.0f;
                if (!readLayer(layer, sampleLeft, sampleRight)) {
                    layer.active = false;
                    continue;
                }
                outLeft += sampleLeft * layer.weight * layer.gain * layer.panLeft;
                outRight += sampleRight * layer.weight * layer.gain * layer.panRight;
                advanceLayer(layer);
            }
            left[frame] += outLeft * fadeGain_;
            right[frame] += outRight * fadeGain_;
            if (killing_) {
                fadeGain_ = std::max(0.0f, fadeGain_ - fadeStep_);
                if (fadeGain_ <= 0.0f) {
                    for (std::size_t i = 0; i < layerCount_; ++i)
                        layers_[i].active = false;
                    break;
                }
            }
        }
        if (!active())
            bank_.reset();
    }

private:
    static float axisWeight(int value, std::uint32_t low, std::uint32_t high,
                            std::uint32_t fadeLow, std::uint32_t fadeHigh) noexcept {
        if (value < int(low) || value > int(high)) return 0.0f;
        constexpr float halfPi = 1.5707963267948966f;
        float weight = 1.0f;
        if (fadeLow > 0 && value < int(low + fadeLow)) {
            const float t = std::clamp(
                float(value - int(low)) / float(fadeLow), 0.0f, 1.0f);
            weight *= std::sin(t * halfPi);
        }
        if (fadeHigh > 0 && value > int(high) - int(fadeHigh)) {
            const float t = std::clamp(
                float(int(high) - value) / float(fadeHigh), 0.0f, 1.0f);
            weight *= std::sin(t * halfPi);
        }
        return weight;
    }

    static float channelAt(const Layer& layer, double position,
                           std::uint32_t channel) noexcept {
        const auto& sample = *layer.sample;
        const double clamped = std::clamp(
            position, 0.0, double(sample.frames > 0 ? sample.frames - 1 : 0));
        const auto first = static_cast<std::uint64_t>(clamped);
        const auto second = std::min<std::uint64_t>(first + 1, sample.frames - 1);
        const float fraction = float(clamped - double(first));
        const std::size_t baseA = static_cast<std::size_t>(first * sample.channels);
        const std::size_t baseB = static_cast<std::size_t>(second * sample.channels);
        const std::uint32_t sourceChannel = std::min(channel, sample.channels - 1);
        const float a = sample.interleaved[baseA + sourceChannel];
        const float b = sample.interleaved[baseB + sourceChannel];
        return a + (b - a) * fraction;
    }

    static void readAt(const Layer& layer, double position,
                       float& left, float& right) noexcept {
        if (layer.sample->channels == 1) {
            left = right = channelAt(layer, position, 0);
        } else {
            left = channelAt(layer, position, 0);
            right = channelAt(layer, position, 1);
        }
    }

    static bool readLayer(Layer& layer, float& left, float& right) noexcept {
        const auto& sample = *layer.sample;
        const double sampleEnd = layer.zone->sampleEnd == 0
            ? double(sample.frames)
            : std::min(double(layer.zone->sampleEnd), double(sample.frames));
        if (layer.position < 0.0 || layer.position >= sampleEnd)
            return false;
        readAt(layer, layer.position, left, right);

        const bool loopUntilRelease = layer.loopMode == 3 || layer.loopMode == 4;
        const bool loopEnabled = layer.loopMode != 0 &&
            !(loopUntilRelease && layer.released);
        if (loopEnabled && layer.loopEnd > layer.loopStart &&
            layer.crossfadeFrames > 1.0) {
            if (layer.direction > 0 &&
                layer.position >= layer.loopEnd - layer.crossfadeFrames) {
                const double progress = std::clamp(
                    (layer.position - (layer.loopEnd - layer.crossfadeFrames)) /
                        layer.crossfadeFrames, 0.0, 1.0);
                float nextLeft = 0.0f, nextRight = 0.0f;
                const double nextPosition = layer.loopStart +
                    (layer.position - (layer.loopEnd - layer.crossfadeFrames));
                readAt(layer, nextPosition, nextLeft, nextRight);
                const float outGain = std::cos(float(progress) * 1.5707963267948966f);
                const float inGain = std::sin(float(progress) * 1.5707963267948966f);
                left = left * outGain + nextLeft * inGain;
                right = right * outGain + nextRight * inGain;
            } else if (layer.direction < 0 &&
                       layer.position <= layer.loopStart + layer.crossfadeFrames) {
                const double progress = std::clamp(
                    (layer.loopStart + layer.crossfadeFrames - layer.position) /
                        layer.crossfadeFrames, 0.0, 1.0);
                float nextLeft = 0.0f, nextRight = 0.0f;
                const double nextPosition = layer.loopEnd -
                    (layer.loopStart + layer.crossfadeFrames - layer.position);
                readAt(layer, nextPosition, nextLeft, nextRight);
                const float outGain = std::cos(float(progress) * 1.5707963267948966f);
                const float inGain = std::sin(float(progress) * 1.5707963267948966f);
                left = left * outGain + nextLeft * inGain;
                right = right * outGain + nextRight * inGain;
            }
        }
        return true;
    }

    static void advanceLayer(Layer& layer) noexcept {
        if (layer.loopMode == 0) {
            layer.position += layer.rate;
            return;
        }
        const bool loopUntilRelease = layer.loopMode == 3 || layer.loopMode == 4;
        if (loopUntilRelease && layer.released) {
            layer.position += layer.rate;
            return;
        }
        const bool pingPong = layer.loopMode == 2 || layer.loopMode == 4;
        const double loopRate = layer.repeats > 0
            ? layer.rate * std::pow(2.0, double(layer.loopTuningCents) / 1200.0)
            : layer.rate;
        const double step = std::clamp(loopRate, 1.0 / 64.0, 64.0);
        const double lastLoopFrame = layer.loopEnd - 1.0;
        const bool loopingForward = layer.direction > 0 &&
            layer.position + step > lastLoopFrame;
        const bool loopingBackward = layer.direction < 0 &&
            layer.position - step < layer.loopStart;
        if (pingPong) {
            if (loopingForward) {
                if (layer.loopCount != 0 && layer.repeats >= layer.loopCount) {
                    layer.loopMode = 0;
                    layer.position += step;
                } else {
                    ++layer.repeats;
                    layer.direction = -1;
                    layer.position = 2.0 * lastLoopFrame -
                        (layer.position + step);
                }
            } else if (loopingBackward) {
                layer.direction = 1;
                layer.position = 2.0 * layer.loopStart -
                    (layer.position - step);
            } else {
                layer.position += step * double(layer.direction);
            }
            return;
        }
        if (loopingForward) {
            if (layer.loopCount != 0 && layer.repeats >= layer.loopCount) {
                layer.loopMode = 0;
                layer.position += layer.rate;
            } else {
                ++layer.repeats;
                const double overshoot = layer.position + step - layer.loopEnd;
                layer.position = layer.loopStart + layer.crossfadeFrames + overshoot;
            }
        } else {
            layer.position += step;
        }
    }

    std::shared_ptr<const KontaktPlaybackBank> bank_;
    std::array<Layer, kMaximumLayers> layers_ {};
    std::size_t layerCount_ = 0;
    double sampleRate_ = 48000.0;
    float fadeGain_ = 1.0f;
    float fadeStep_ = 0.0f;
    bool killing_ = false;
};

} // namespace fmvst
