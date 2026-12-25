// Runtime measured-preset loader. The binary format stores model parameters only;
// the real-time synthesis algorithms and their data layout remain unchanged.
#pragma once

#include "MetaPianoData.h"
#include "ParametricAcoustics.h"
#include "KontaktPlayback.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <sstream>
#include <thread>
#include <vector>

namespace fmvst {
namespace detail {

// Covers the stiff-string model ceiling (B=0.25) through partial 128,
// whose theoretical frequency ratio is approximately 64.006.
inline constexpr float kMinPartialFrequencyRatio = 0.25f;
inline constexpr float kMaxPartialFrequencyRatio = 65.0f;

struct RuntimePresetBank {
    struct VelocityProfile {
        std::uint8_t midi = 21;
        std::uint8_t velocity = 1;
        pianodata::Note note {};
    };
    std::vector<pianodata::Note> notes;
    std::array<bool, pianodata::kKeys * pianodata::kLayers> measuredProfiles {};
    std::vector<VelocityProfile> velocityProfiles;
    std::array<std::vector<size_t>, pianodata::kKeys> velocityProfileIndices {};
    std::vector<AcousticEventRecord> acousticEvents;
    std::vector<AcousticMicrophoneProfile> microphones;
    size_t referenceMicrophoneIndex = 0;
    std::array<float, pianodata::kBodyModes> bodyHz {};
    std::array<float, pianodata::kBodyModes> bodyTau {};
    float referenceRms = pianodata::kReferenceRms;
    bool factoryBodyModes = true;
    bool variableVelocityProfiles = false;
};

class RuntimePresetStore {
    struct Slot {
        std::unique_ptr<RuntimePresetBank> bank;
        std::atomic<unsigned int> readers {0};
    };

public:
    class ReadView {
    public:
        explicit ReadView(RuntimePresetStore& store) noexcept : store_(&store) {
            for (;;) {
                const int index = store_->activeSlot_.load(std::memory_order_acquire);
                if (index < 0)
                    return;
                auto& slot = store_->slots_[static_cast<size_t>(index)];
                slot.readers.fetch_add(1, std::memory_order_acq_rel);
                // A writer only fills the inactive slot. Validate the active
                // index after pinning so a reader that raced a swap never
                // dereferences a slot that is being prepared.
                if (store_->activeSlot_.load(std::memory_order_acquire) == index &&
                    slot.bank != nullptr) {
                    index_ = index;
                    bank_ = slot.bank.get();
                    return;
                }
                slot.readers.fetch_sub(1, std::memory_order_release);
            }
        }

        ReadView(const ReadView&) = delete;
        ReadView& operator=(const ReadView&) = delete;

        ReadView(ReadView&& other) noexcept
            : store_(other.store_), index_(other.index_), bank_(other.bank_) {
            other.store_ = nullptr;
            other.index_ = -1;
            other.bank_ = nullptr;
        }

        ~ReadView() {
            release();
        }

        const pianodata::Note& note(int key, int layer) const noexcept {
            if (bank_ == nullptr || bank_->variableVelocityProfiles)
                return pianodata::kNotes[key][layer];
            return bank_->notes[static_cast<size_t>(
                key * pianodata::kLayers + layer)];
        }

        struct VelocitySelection {
            const pianodata::Note* lower = nullptr;
            const pianodata::Note* upper = nullptr;
            float fraction = 0.0f;
        };

        VelocitySelection velocitySelection(int key, int velocity) const noexcept {
            key = std::clamp(key, 0, pianodata::kKeys - 1);
            velocity = std::clamp(velocity, 1, 127);
            if (bank_ != nullptr && bank_->variableVelocityProfiles) {
                const auto& indices = bank_->velocityProfileIndices[
                    static_cast<size_t>(key)];
                if (!indices.empty()) {
                    const auto upper = std::lower_bound(
                        indices.begin(), indices.end(), velocity,
                        [this](size_t index, int value) {
                            return bank_->velocityProfiles[index].velocity < value;
                        });
                    if (upper == indices.begin()) {
                        const auto& profile = bank_->velocityProfiles[*upper];
                        return {&profile.note, &profile.note, 0.0f};
                    }
                    if (upper == indices.end()) {
                        const auto& profile = bank_->velocityProfiles[indices.back()];
                        return {&profile.note, &profile.note, 0.0f};
                    }
                    const auto& high = bank_->velocityProfiles[*upper];
                    if (high.velocity == velocity)
                        return {&high.note, &high.note, 0.0f};
                    const auto& low = bank_->velocityProfiles[*(upper - 1)];
                    const float span = float(high.velocity - low.velocity);
                    const float fraction = span > 0.0f
                        ? std::clamp((velocity - low.velocity) / span, 0.0f, 1.0f)
                        : 0.0f;
                    return {&low.note, &high.note, fraction};
                }
            }

            int lower = 0, upper = 0;
            float fraction = 0.0f;
            if (velocity < 24) {
                lower = upper = 0;
            } else if (velocity < 40) {
                lower = 0; upper = 1; fraction = (velocity - 24) / 16.0f;
            } else if (velocity < 56) {
                lower = upper = 1;
            } else if (velocity < 72) {
                lower = 1; upper = 2; fraction = (velocity - 56) / 16.0f;
            } else if (velocity < 88) {
                lower = upper = 2;
            } else if (velocity < 104) {
                lower = 2; upper = 3; fraction = (velocity - 88) / 16.0f;
            } else {
                lower = upper = 3;
            }
            return {&note(key, lower), &note(key, upper), fraction};
        }

        float bodyModeHz(int index) const noexcept {
            return bank_ == nullptr ? pianodata::kBodyHz[index] : bank_->bodyHz[index];
        }

        float bodyModeTau(int index) const noexcept {
            return bank_ == nullptr ? pianodata::kBodyTau[index] : bank_->bodyTau[index];
        }

        float referenceRms() const noexcept {
            return bank_ == nullptr ? pianodata::kReferenceRms : bank_->referenceRms;
        }

        const pianodata::Note& sympatheticNote(int key) const noexcept {
            if (bank_ == nullptr)
                return pianodata::kNotes[key][2];
            if (bank_->variableVelocityProfiles) {
                const auto& indices = bank_->velocityProfileIndices[
                    static_cast<size_t>(std::clamp(key, 0, pianodata::kKeys - 1))];
                if (indices.empty())
                    return pianodata::kNotes[key][2];
                const size_t closest = *std::min_element(
                    indices.begin(), indices.end(), [this](size_t a, size_t b) {
                        return std::abs(int(bank_->velocityProfiles[a].velocity) - 80) <
                               std::abs(int(bank_->velocityProfiles[b].velocity) - 80);
                    });
                return bank_->velocityProfiles[closest].note;
            }
            constexpr int preference[] = {2, 1, 3, 0};
            for (int layer : preference) {
                const size_t index = static_cast<size_t>(
                    key * pianodata::kLayers + layer);
                if (bank_->measuredProfiles[index])
                    return bank_->notes[index];
            }
            return pianodata::kNotes[key][2];
        }


        bool findAcousticEvent(std::uint32_t eventId, int midi, int velocity,
                               std::uint32_t variant,
                               AcousticEventModel& output) const noexcept {
            if (bank_ == nullptr)
                return false;
            const AcousticEventRecord* selected = nullptr;
            int bestMidiRank = 2;
            int bestVelocityDistance = 1000;
            const int requestedVelocity = std::clamp(velocity, 1, 127);
            for (const auto& record : bank_->acousticEvents) {
                if (record.eventId != eventId || record.variant != variant ||
                    (record.midi != 0 && record.midi != static_cast<std::uint32_t>(midi)))
                    continue;
                const int midiRank = record.midi == static_cast<std::uint32_t>(midi) ? 0 : 1;
                const int velocityDistance = record.velocity == 0 ? 128 :
                    std::abs(int(record.velocity) - requestedVelocity);
                if (midiRank < bestMidiRank ||
                    (midiRank == bestMidiRank && velocityDistance < bestVelocityDistance)) {
                    bestMidiRank = midiRank;
                    bestVelocityDistance = velocityDistance;
                    selected = &record;
                }
            }
            if (selected == nullptr)
                return false;
            output = selected->model;
            return true;
        }

        std::uint32_t acousticEventVariantCount(
            std::uint32_t eventId, int midi, int velocity) const noexcept {
            if (bank_ == nullptr)
                return 0;
            int bestMidiRank = 2;
            int bestVelocityDistance = 1000;
            std::uint32_t count = 0;
            const int requestedVelocity = std::clamp(velocity, 1, 127);
            for (const auto& record : bank_->acousticEvents) {
                if (record.eventId != eventId ||
                    (record.midi != 0 && record.midi != static_cast<std::uint32_t>(midi)))
                    continue;
                const int midiRank = record.midi == static_cast<std::uint32_t>(midi) ? 0 : 1;
                const int velocityDistance = record.velocity == 0 ? 128 :
                    std::abs(int(record.velocity) - requestedVelocity);
                if (midiRank < bestMidiRank ||
                    (midiRank == bestMidiRank && velocityDistance < bestVelocityDistance)) {
                    bestMidiRank = midiRank;
                    bestVelocityDistance = velocityDistance;
                    count = record.variant + 1;
                } else if (midiRank == bestMidiRank &&
                           velocityDistance == bestVelocityDistance) {
                    count = std::max(count, record.variant + 1);
                }
            }
            return count;
        }

        size_t microphoneCount() const noexcept {
            return bank_ == nullptr ? 0 : bank_->microphones.size();
        }

        size_t referenceMicrophoneIndex() const noexcept {
            return bank_ == nullptr || bank_->microphones.empty()
                ? 0 : bank_->referenceMicrophoneIndex;
        }

        bool microphoneTransfer(size_t index,
                                MicrophoneTransferModel& output) const noexcept {
            if (bank_ == nullptr || index >= bank_->microphones.size())
                return false;
            output = bank_->microphones[index].transfer;
            return true;
        }

        bool microphoneProfile(size_t index,
                               AcousticMicrophoneProfile& output) const {
            if (bank_ == nullptr || index >= bank_->microphones.size())
                return false;
            output = bank_->microphones[index];
            return true;
        }

        bool hasPreset() const noexcept { return bank_ != nullptr; }

    private:
        void release() noexcept {
            if (index_ >= 0) {
                store_->slots_[static_cast<size_t>(index_)].readers.fetch_sub(
                    1, std::memory_order_release);
                index_ = -1;
                bank_ = nullptr;
            }
        }

        RuntimePresetStore* store_ = nullptr;
        int index_ = -1;
        const RuntimePresetBank* bank_ = nullptr;
    };

    // Standalone uses the default store. Each VST3 instance establishes a
    // thread-local scope around its audio processing and state/UI operations,
    // so loading a preset in one DAW instance cannot alter another instance.
    class Scope {
    public:
        explicit Scope(RuntimePresetStore& store) noexcept
            : previous_(scopedStore()) {
            scopedStore() = &store;
        }
        ~Scope() { scopedStore() = previous_; }
        Scope(const Scope&) = delete;
        Scope& operator=(const Scope&) = delete;
    private:
        RuntimePresetStore* previous_ = nullptr;
    };

    static RuntimePresetStore& defaultStore() {
        static RuntimePresetStore value;
        return value;
    }

    static RuntimePresetStore& current() noexcept {
        RuntimePresetStore* selected = scopedStore();
        return selected != nullptr ? *selected : defaultStore();
    }

    static ReadView acquire() noexcept {
        return ReadView(current());
    }

    static bool load(const std::filesystem::path& path, std::string* error) {
        auto& store = current();
        if (!store.loadFile(path, error))
            return false;
        auto bankPath = path;
        bankPath.replace_extension(".kontaktbank");
        std::error_code ec;
        if (!std::filesystem::exists(bankPath, ec) || ec) {
            store.clearKontaktPlaybackBankInstance();
            if (error != nullptr) error->clear();
            return true;
        }
        return store.loadKontaktPlaybackBankFile(bankPath, error);
    }

    static bool loadKontaktPlaybackBankBytes(const void* bytes, size_t size,
                                              std::string* error) {
        return current().loadKontaktPlaybackBankMemory(bytes, size, error);
    }

    static std::shared_ptr<const KontaktPlaybackBank> kontaktPlaybackBank() noexcept {
        return current().kontaktPlaybackBankInstance();
    }

    static void clearKontaktPlaybackBank() noexcept {
        current().clearKontaktPlaybackBankInstance();
    }

    static bool loadBytes(const void* bytes, size_t size, std::string* error) {
        return current().loadMemory(bytes, size, error);
    }

    static bool readFileBytes(const std::filesystem::path& path,
                              std::vector<char>& bytes,
                              std::string* error) {
        return current().readFileBytesInstance(path, bytes, error);
    }

    static void reset() noexcept {
        current().resetInstance();
    }

    static uint64_t generation() noexcept {
        return current().generation_.load(std::memory_order_acquire);
    }

private:
    bool loadKontaktPlaybackBankMemory(const void* bytes, size_t size,
                                       std::string* error) {
        auto parsed = KontaktPlaybackBank::load(bytes, size, error);
        if (!parsed)
            return false;
        std::shared_ptr<const KontaktPlaybackBank> immutable = std::move(parsed);
        try {
            replaceKontaktPlaybackBank(std::move(immutable));
        } catch (...) {
            setError(error, "Not enough memory to retire the previous Kontakt playback bank.");
            return false;
        }
        return true;
    }

    bool loadKontaktPlaybackBankFile(const std::filesystem::path& path,
                                     std::string* error) {
        std::error_code ec;
        const auto fileSize = std::filesystem::file_size(path, ec);
        if (ec || fileSize == 0 || fileSize > KontaktPlaybackBank::kMaximumBytes) {
            setError(error, "The Kontakt playback bank is unavailable, empty, or exceeds 1 GiB.");
            return false;
        }
        std::ifstream input(path, std::ios::binary);
        if (!input) {
            setError(error, "Could not open the Kontakt playback bank.");
            return false;
        }
        std::vector<char> bytes;
        try {
            bytes.resize(static_cast<size_t>(fileSize));
        } catch (...) {
            setError(error, "Not enough memory to read the Kontakt playback bank.");
            return false;
        }
        input.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        if (!input || static_cast<std::uint64_t>(input.gcount()) != fileSize) {
            setError(error, "The Kontakt playback bank is truncated or changed while reading.");
            return false;
        }
        return loadKontaktPlaybackBankMemory(bytes.data(), bytes.size(), error);
    }

    std::shared_ptr<const KontaktPlaybackBank> kontaktPlaybackBankInstance() const noexcept {
        return std::atomic_load_explicit(
            &kontaktPlaybackBank_, std::memory_order_acquire);
    }

    void clearKontaktPlaybackBankInstance() noexcept {
        try {
            replaceKontaktPlaybackBank({});
        } catch (...) {
            // Keep the previous bank pinned rather than destroying sample
            // vectors from a voice's final audio callback.
        }
    }

    void replaceKontaktPlaybackBank(
        std::shared_ptr<const KontaktPlaybackBank> replacement) {
        std::lock_guard<std::mutex> guard(kontaktBankMutex_);
        auto previous = std::atomic_load_explicit(
            &kontaktPlaybackBank_, std::memory_order_acquire);
        // A voice can finish on the audio thread after the active bank is
        // replaced. Keep retired banks pinned until no voice references
        // them, then reclaim them on this non-audio loading/control path.
        auto it = retiredKontaktPlaybackBanks_.begin();
        while (it != retiredKontaktPlaybackBanks_.end()) {
            if (it->use_count() == 1)
                it = retiredKontaktPlaybackBanks_.erase(it);
            else
                ++it;
        }
        if (previous)
            retiredKontaktPlaybackBanks_.push_back(std::move(previous));
        std::atomic_store_explicit(
            &kontaktPlaybackBank_, std::move(replacement),
            std::memory_order_release);
    }

    bool readFileBytesInstance(const std::filesystem::path& path,
                               std::vector<char>& bytes,
                               std::string* error) {
        bytes.clear();
        std::error_code sizeError;
        const auto fileSize = std::filesystem::file_size(path, sizeError);
        if (sizeError || fileSize == 0 || fileSize > 256u * 1024u * 1024u) {
            setError(error, "The measured preset file is unavailable, empty, or exceeds 256 MiB.");
            return false;
        }
        std::ifstream input(path, std::ios::binary);
        if (!input) {
            setError(error, "Could not open the measured preset file.");
            return false;
        }
        bytes.reserve(static_cast<size_t>(fileSize));
        bytes.assign(std::istreambuf_iterator<char>(input),
                     std::istreambuf_iterator<char>());
        if (bytes.size() != fileSize) {
            bytes.clear();
            setError(error, "The measured preset file changed or could not be read completely.");
            return false;
        }
        if (error != nullptr)
            error->clear();
        return true;
    }

    bool loadFile(const std::filesystem::path& path, std::string* error) {
        std::ifstream input(path, std::ios::binary);
        if (!input) {
            setError(error, "Could not open the measured preset file.");
            return false;
        }
        return loadStream(input, error);
    }

    bool loadMemory(const void* bytes, size_t size, std::string* error) {
        if (bytes == nullptr || size == 0 || size > 256u * 1024u * 1024u) {
            setError(error, "The measured preset data is empty or too large.");
            return false;
        }
        const std::string storage(static_cast<const char*>(bytes), size);
        std::istringstream input(storage, std::ios::in | std::ios::binary);
        return loadStream(input, error);
    }

    bool loadStream(std::istream& input, std::string* error) {
        std::lock_guard<std::mutex> guard(writerMutex_);
        char magic[8] {};
        input.read(magic, sizeof(magic));
        static constexpr char expectedV1[8] = {'F','M','V','S','T','P','1','\0'};
        static constexpr char expectedV2[8] = {'F','M','V','S','T','P','2','\0'};
        static constexpr char expectedV3[8] = {'F','M','V','S','T','P','3','\0'};
        static constexpr char expectedV4[8] = {'F','M','V','S','T','P','4','\0'};
        const bool magicV1 = input && std::memcmp(
            magic, expectedV1, sizeof(magic)) == 0;
        const bool magicV2 = input && std::memcmp(
            magic, expectedV2, sizeof(magic)) == 0;
        const bool magicV3 = input && std::memcmp(
            magic, expectedV3, sizeof(magic)) == 0;
        const bool magicV4 = input && std::memcmp(
            magic, expectedV4, sizeof(magic)) == 0;
        if (!magicV1 && !magicV2 && !magicV3 && !magicV4) {
            setError(error, "This is not a supported Fmvst .fmpreset file.");
            return false;
        }

        std::uint32_t header[9] {};
        for (auto& value : header) {
            if (!readU32(input, value)) {
                setError(error, "The preset header is truncated.");
                return false;
            }
        }
        const std::uint32_t version = header[0];
        const std::uint32_t keyCount = header[1];
        const std::uint32_t layerCount = header[2];
        const std::uint32_t partialCount = header[3];
        const std::uint32_t envelopePoints = header[4];
        const std::uint32_t partialPoints = header[5];
        const std::uint32_t noiseBands = header[6];
        const std::uint32_t bodyModes = header[7];
        const std::uint32_t profileCount = header[8];
        const bool signatureMatches =
            (version == 1 && magicV1) ||
            (version == 2 && magicV2) ||
            (version == 3 && magicV3) ||
            (version == 4 && magicV4);
        const bool velocityDimensionsValid = version >= 3
            ? (layerCount >= 1 && layerCount <= 127 &&
               profileCount <= pianodata::kKeys * layerCount)
            : (layerCount == pianodata::kLayers &&
               profileCount <= pianodata::kKeys * pianodata::kLayers);
        if (!signatureMatches || (version < 1 || version > 4) ||
            keyCount != pianodata::kKeys || !velocityDimensionsValid ||
            partialCount != pianodata::kPartials ||
            envelopePoints != pianodata::kEnvelopePoints ||
            partialPoints != pianodata::kPartialPoints ||
            noiseBands != pianodata::kNoiseBands ||
            bodyModes != pianodata::kBodyModes ||
            profileCount == 0) {
            setError(error, "The preset version or measurement dimensions are incompatible.");
            return false;
        }

        std::uint32_t acousticEventCount = 0;
        std::uint32_t microphoneCount = 0;
        if (version == 4 &&
            (!readU32(input, acousticEventCount) ||
             !readU32(input, microphoneCount) ||
             acousticEventCount > 65536 || microphoneCount > 64)) {
            setError(error, "The acoustic event/microphone counts are invalid.");
            return false;
        }

        std::uint32_t nameLength = 0;
        std::uint32_t factoryBodyModes = 0;
        if (!readU32(input, nameLength) || nameLength > 128 ||
            !readU32(input, factoryBodyModes) || factoryBodyModes > 1) {
            setError(error, "The preset metadata is invalid.");
            return false;
        }
        std::string presetName(nameLength, '\0');
        if (nameLength != 0)
            input.read(presetName.data(), static_cast<std::streamsize>(nameLength));
        if (!input) {
            setError(error, "The preset name is truncated.");
            return false;
        }

        const int currentIndex = activeSlot_.load(std::memory_order_acquire);
        const int target = currentIndex == 0 ? 1 : 0;
        auto& targetSlot = slots_[static_cast<size_t>(target)];
        // Wait only on the UI/loader thread. The audio thread never waits for
        // disk I/O, a mutex, or this slot-reuse barrier.
        while (targetSlot.readers.load(std::memory_order_acquire) != 0)
            std::this_thread::yield();

        auto bank = std::make_unique<RuntimePresetBank>();
        bank->factoryBodyModes = factoryBodyModes != 0;
        bank->referenceRms = pianodata::kReferenceRms;
        bank->variableVelocityProfiles = version >= 3;
        try {
            if (version == 4) {
                bank->acousticEvents.reserve(acousticEventCount);
                bank->microphones.reserve(microphoneCount);
            }
            if (bank->variableVelocityProfiles) {
                bank->velocityProfiles.reserve(profileCount);
            } else {
                bank->notes.resize(pianodata::kKeys * pianodata::kLayers);
                for (int key = 0; key < pianodata::kKeys; ++key) {
                    for (int layer = 0; layer < pianodata::kLayers; ++layer) {
                        auto& destination = bank->notes[static_cast<size_t>(
                            key * pianodata::kLayers + layer)];
                        destination = pianodata::kNotes[key][layer];
                        if (!bank->factoryBodyModes) {
                            std::fill(std::begin(destination.bodyAmp),
                                      std::end(destination.bodyAmp), 0.0f);
                            std::fill(std::begin(destination.bodyPan),
                                      std::end(destination.bodyPan), 0.0f);
                        }
                    }
                }
            }
        } catch (...) {
            setError(error, "Could not allocate memory for the measured preset bank.");
            return false;
        }

        float referenceRms = 0.0f;
        if (!readFloat(input, referenceRms) || referenceRms <= 0.0f) {
            setError(error, "The preset reference level is invalid.");
            return false;
        }
        bank->referenceRms = referenceRms;
        for (size_t i = 0; i < bank->bodyHz.size(); ++i) {
            if (!readFloat(input, bank->bodyHz[i]) ||
                bank->bodyHz[i] < 1.0f || bank->bodyHz[i] >= 22000.0f) {
                setError(error, "The preset contains an invalid body-mode frequency.");
                return false;
            }
        }
        for (size_t i = 0; i < bank->bodyTau.size(); ++i) {
            if (!readFloat(input, bank->bodyTau[i]) ||
                bank->bodyTau[i] <= 0.0f || bank->bodyTau[i] > 10.0f) {
                setError(error, "The preset contains an invalid body-mode decay.");
                return false;
            }
        }

        const float maximumPartialFrequencyRatio = version == 1
            ? 32.0f : kMaxPartialFrequencyRatio;

        std::array<bool, pianodata::kKeys * pianodata::kLayers> seenLegacy {};
        std::array<std::array<bool, 128>, pianodata::kKeys> seenVelocity {};
        std::array<unsigned int, pianodata::kKeys> profilesPerKey {};
        for (std::uint32_t profile = 0; profile < profileCount; ++profile) {
            std::uint32_t midi = 0, layerOrVelocity = 0;
            if (!readU32(input, midi) || !readU32(input, layerOrVelocity) ||
                midi < 21 || midi > 108) {
                setError(error, "The preset contains an invalid key/velocity record.");
                return false;
            }
            const size_t keyIndex = static_cast<size_t>(midi - 21);
            pianodata::Note* notePointer = nullptr;
            if (version >= 3) {
                if (layerOrVelocity < 1 || layerOrVelocity > 127 ||
                    seenVelocity[keyIndex][layerOrVelocity]) {
                    setError(error, "The preset contains an invalid or duplicate MIDI/velocity profile.");
                    return false;
                }
                seenVelocity[keyIndex][layerOrVelocity] = true;
                ++profilesPerKey[keyIndex];
                if (profilesPerKey[keyIndex] > layerCount) {
                    setError(error, "A key contains more velocity profiles than declared in the header.");
                    return false;
                }
                bank->velocityProfiles.emplace_back();
                auto& record = bank->velocityProfiles.back();
                record.midi = static_cast<std::uint8_t>(midi);
                record.velocity = static_cast<std::uint8_t>(layerOrVelocity);
                bank->velocityProfileIndices[keyIndex].push_back(
                    bank->velocityProfiles.size() - 1);
                notePointer = &record.note;
            } else {
                if (layerOrVelocity >= pianodata::kLayers) {
                    setError(error, "The preset contains an invalid key/layer record.");
                    return false;
                }
                const size_t recordIndex =
                    keyIndex * pianodata::kLayers + layerOrVelocity;
                if (seenLegacy[recordIndex]) {
                    setError(error, "The preset contains a duplicate key/layer record.");
                    return false;
                }
                seenLegacy[recordIndex] = true;
                bank->measuredProfiles[recordIndex] = true;
                notePointer = &bank->notes[recordIndex];
            }
            auto& note = *notePointer;
            float* scalarFields[] = {
                &note.cents, &note.inharmonicity, &note.attack, &note.decayT20,
                &note.rms, &note.sustainGain, &note.stereoCorr, &note.stereoWidthDb
            };
            for (float* value : scalarFields) {
                if (!readFloat(input, *value)) {
                    setError(error, "A note profile contains invalid scalar data.");
                    return false;
                }
            }
            for (float& value : note.envelope) {
                if (!readFloat(input, value)) {
                    setError(error, "A note envelope is truncated or invalid.");
                    return false;
                }
                value = std::clamp(value, 0.0f, 8.0f);
            }
            for (auto& band : note.noise)
                for (float& value : band) {
                    if (!readFloat(input, value)) {
                        setError(error, "A residual-noise band is truncated or invalid.");
                        return false;
                    }
                    value = std::clamp(value, 0.0f, 0.18f);
                }
            for (auto& band : note.noisePan)
                for (float& value : band) {
                    if (!readFloat(input, value)) {
                        setError(error, "A noise-stereo band is truncated or invalid.");
                        return false;
                    }
                    value = std::clamp(value, -0.85f, 0.85f);
                }
            for (float& value : note.bodyAmp) {
                if (!readFloat(input, value)) {
                    setError(error, "A body excitation profile is truncated or invalid.");
                    return false;
                }
                value = std::clamp(value, 0.0f, 0.30f);
            }
            for (float& value : note.bodyPan) {
                if (!readFloat(input, value)) {
                    setError(error, "A body stereo profile is truncated or invalid.");
                    return false;
                }
                value = std::clamp(value, -0.85f, 0.85f);
            }

            for (auto& partial : note.partial) {
                float* fields[] = {
                    &partial.phase, &partial.secondaryPhase, &partial.beatCents,
                    &partial.unisonLevel, &partial.decayT20
                };
                for (float* value : fields)
                    if (!readFloat(input, *value)) {
                        setError(error, "A partial scalar is truncated or invalid.");
                        return false;
                    }
                partial.phase = std::clamp(partial.phase, -3.141593f, 3.141593f);
                partial.secondaryPhase = std::clamp(
                    partial.secondaryPhase, -3.141593f, 3.141593f);
                partial.beatCents = std::clamp(partial.beatCents, -12.0f, 12.0f);
                partial.unisonLevel = std::clamp(partial.unisonLevel, 0.0f, 0.95f);
                partial.decayT20 = std::clamp(partial.decayT20, 0.15f, 18.0f);
                for (float& value : partial.amplitude) {
                    if (!readFloat(input, value)) {
                        setError(error, "A partial amplitude curve is truncated or invalid.");
                        return false;
                    }
                    value = std::clamp(value, 0.0f, 4.0f);
                }
                for (float& value : partial.ratio) {
                    if (!readFloat(input, value)) {
                        setError(error, "A partial frequency curve is truncated or invalid.");
                        return false;
                    }
                    value = std::clamp(value, kMinPartialFrequencyRatio,
                                       maximumPartialFrequencyRatio);
                }
                for (float& value : partial.stereo) {
                    if (!readFloat(input, value)) {
                        setError(error, "A partial stereo curve is truncated or invalid.");
                        return false;
                    }
                    value = std::clamp(value, -0.85f, 0.85f);
                }
                std::uint32_t hasAmplitude = 0;
                if (!readU32(input, hasAmplitude) || hasAmplitude > 1) {
                    setError(error, "A partial validity flag is invalid.");
                    return false;
                }
                partial.hasAmplitude = hasAmplitude != 0;
            }

            note.cents = std::clamp(note.cents, -100.0f, 100.0f);
            note.inharmonicity = std::clamp(note.inharmonicity, 1e-7f, 0.25f);
            note.attack = std::clamp(note.attack, 0.003f, 0.18f);
            note.decayT20 = std::clamp(note.decayT20, 0.15f, 18.0f);
            note.sustainGain = std::clamp(note.sustainGain, 0.5f, 2.0f);
            note.rms = std::clamp(note.rms, 1e-6f, 4.0f);
            note.stereoCorr = std::clamp(note.stereoCorr, -1.0f, 1.0f);
            note.stereoWidthDb = std::clamp(note.stereoWidthDb, -48.0f, 24.0f);
        }

        if (version >= 3) {
            for (auto& indices : bank->velocityProfileIndices) {
                std::sort(indices.begin(), indices.end(),
                    [&bank](size_t a, size_t b) {
                        return bank->velocityProfiles[a].velocity <
                               bank->velocityProfiles[b].velocity;
                    });
            }
        }


        if (version == 4) {
            for (std::uint32_t index = 0; index < acousticEventCount; ++index) {
                AcousticEventRecord record;
                std::uint32_t envelopeCount = 0, bandCount = 0, modeCount = 0;
                if (!readU32(input, record.eventId) || !readU32(input, record.midi) ||
                    !readU32(input, record.velocity) || !readU32(input, record.variant) ||
                    record.eventId > kAcousticRelease ||
                    (record.midi != 0 && (record.midi < 21 || record.midi > 108)) ||
                    record.midi > 108 ||
                    (record.velocity != 0 && record.velocity > 127) ||
                    !readFloat(input, record.model.masterGain) ||
                    !readFloat(input, record.model.onsetDelaySeconds) ||
                    !readFloat(input, record.model.durationSeconds) ||
                    !readFloat(input, record.model.decayT20Seconds) ||
                    !readU32(input, envelopeCount) ||
                    envelopeCount > kAcousticEnvelopePoints) {
                    setError(error, "The acoustic event header or dimensions are invalid.");
                    return false;
                }
                record.model.masterGain = std::clamp(record.model.masterGain, 0.0f, 4.0f);
                record.model.onsetDelaySeconds = std::clamp(
                    record.model.onsetDelaySeconds, 0.0f, 3.0f);
                record.model.durationSeconds = std::clamp(record.model.durationSeconds, 0.001f, 12.0f);
                record.model.decayT20Seconds = std::clamp(record.model.decayT20Seconds, 0.01f, 8.0f);
                record.model.envelopeCount = static_cast<int>(envelopeCount);
                float previousTime = -1.0f;
                for (std::uint32_t i = 0; i < envelopeCount; ++i) {
                    float& time = record.model.envelopeTimes[i];
                    if (!readFloat(input, time) || time < 0.0f || time <= previousTime) {
                        setError(error, "An acoustic event envelope time is invalid.");
                        return false;
                    }
                    previousTime = time;
                }
                for (std::uint32_t i = 0; i < envelopeCount; ++i) {
                    float& value = record.model.envelope[i];
                    if (!readFloat(input, value)) {
                        setError(error, "An acoustic event envelope is truncated.");
                        return false;
                    }
                    value = std::clamp(value, 0.0f, 8.0f);
                }
                if (!readU32(input, bandCount) || bandCount > kAcousticBands) {
                    setError(error, "An acoustic event band count is invalid.");
                    return false;
                }
                record.model.bandCount = static_cast<int>(bandCount);
                for (std::uint32_t i = 0; i < bandCount; ++i) {
                    auto& band = record.model.bands[i];
                    if (!readFloat(input, band.centerHz) || !readFloat(input, band.gain) ||
                        !readFloat(input, band.decayT20Seconds) || !readFloat(input, band.pan)) {
                        setError(error, "An acoustic event band is truncated or invalid.");
                        return false;
                    }
                    band.centerHz = std::clamp(band.centerHz, 20.0f, 86000.0f);
                    band.gain = std::clamp(band.gain, 0.0f, 4.0f);
                    band.decayT20Seconds = std::clamp(band.decayT20Seconds, 0.01f, 8.0f);
                    band.pan = std::clamp(band.pan, -0.95f, 0.95f);
                }
                if (!readU32(input, modeCount) || modeCount > kAcousticModes) {
                    setError(error, "An acoustic event mode count is invalid.");
                    return false;
                }
                record.model.modeCount = static_cast<int>(modeCount);
                for (std::uint32_t i = 0; i < modeCount; ++i) {
                    auto& mode = record.model.modes[i];
                    if (!readFloat(input, mode.frequencyHz) ||
                        !readFloat(input, mode.relativeAmplitude) ||
                        !readFloat(input, mode.q) || !readFloat(input, mode.pan)) {
                        setError(error, "An acoustic event mode is truncated or invalid.");
                        return false;
                    }
                    mode.frequencyHz = std::clamp(mode.frequencyHz, 20.0f, 86000.0f);
                    mode.relativeAmplitude = std::clamp(mode.relativeAmplitude, 0.0f, 1.0f);
                    mode.q = std::clamp(mode.q, 0.5f, 120.0f);
                    mode.pan = std::clamp(mode.pan, -0.95f, 0.95f);
                }
                bank->acousticEvents.push_back(std::move(record));
            }

            bool referenceFound = false;
            for (std::uint32_t index = 0; index < microphoneCount; ++index) {
                AcousticMicrophoneProfile microphone;
                auto readString = [&input](std::string& value, std::uint32_t limit) {
                    std::uint32_t length = 0;
                    if (!RuntimePresetStore::readU32(input, length) || length > limit)
                        return false;
                    value.assign(length, '\0');
                    if (length != 0)
                        input.read(value.data(), static_cast<std::streamsize>(length));
                    return static_cast<bool>(input);
                };
                std::uint32_t reference = 0, bandCount = 0;
                if (!readString(microphone.id, 64) ||
                    !readString(microphone.type, 64) ||
                    !readString(microphone.model, 128) ||
                    !readString(microphone.directivity, 64) ||
                    !readString(microphone.position, 128) ||
                    microphone.id.empty() ||
                    !readFloat(input, microphone.distanceM) ||
                    !readFloat(input, microphone.azimuthDeg) ||
                    !readFloat(input, microphone.elevationDeg) ||
                    !readU32(input, reference) || reference > 1 ||
                    !readFloat(input, microphone.transfer.relativeGainDb) ||
                    !readFloat(input, microphone.transfer.relativeDelayMs) ||
                    !readU32(input, bandCount) || bandCount > kAcousticBands) {
                    setError(error, "A microphone profile header or dimensions are invalid.");
                    return false;
                }
                microphone.distanceM = std::clamp(microphone.distanceM, 0.0f, 1000.0f);
                microphone.azimuthDeg = std::clamp(microphone.azimuthDeg, -360.0f, 360.0f);
                microphone.elevationDeg = std::clamp(microphone.elevationDeg, -90.0f, 90.0f);
                microphone.reference = reference != 0;
                microphone.transfer.relativeGainDb = std::clamp(
                    microphone.transfer.relativeGainDb, -48.0f, 24.0f);
                microphone.transfer.relativeDelayMs = std::clamp(
                    microphone.transfer.relativeDelayMs, -1000.0f, 1000.0f);
                microphone.transfer.bandCount = static_cast<int>(bandCount);
                for (std::uint32_t i = 0; i < bandCount; ++i) {
                    if (!readFloat(input, microphone.transfer.bandCenterHz[i]) ||
                        !readFloat(input, microphone.transfer.bandGainDb[i])) {
                        setError(error, "A microphone transfer curve is truncated or invalid.");
                        return false;
                    }
                    microphone.transfer.bandCenterHz[i] = std::clamp(
                        microphone.transfer.bandCenterHz[i], 20.0f, 86000.0f);
                    microphone.transfer.bandGainDb[i] = std::clamp(
                        microphone.transfer.bandGainDb[i], -36.0f, 36.0f);
                }
                if (microphone.reference) {
                    if (referenceFound) {
                        setError(error, "Only one reference microphone may be declared.");
                        return false;
                    }
                    referenceFound = true;
                    bank->referenceMicrophoneIndex = index;
                }
                bank->microphones.push_back(std::move(microphone));
            }
            if (microphoneCount > 0 && !referenceFound) {
                setError(error, "A v4 microphone bank must declare one reference microphone.");
                return false;
            }
        }

        if (input.peek() != std::char_traits<char>::eof()) {
            setError(error, "The preset contains unexpected trailing data.");
            return false;
        }
        targetSlot.bank = std::move(bank);
        activeSlot_.store(target, std::memory_order_release);
        generation_.fetch_add(1, std::memory_order_acq_rel);
        if (error != nullptr)
            error->clear();
        return true;
    }

    void resetInstance() noexcept {
        activeSlot_.store(-1, std::memory_order_release);
        generation_.fetch_add(1, std::memory_order_acq_rel);
    }

    static RuntimePresetStore*& scopedStore() noexcept {
        static thread_local RuntimePresetStore* value = nullptr;
        return value;
    }

    static bool readU32(std::istream& input, std::uint32_t& value) {
        unsigned char bytes[4] {};
        input.read(reinterpret_cast<char*>(bytes), 4);
        if (!input)
            return false;
        value = static_cast<std::uint32_t>(bytes[0]) |
                (static_cast<std::uint32_t>(bytes[1]) << 8) |
                (static_cast<std::uint32_t>(bytes[2]) << 16) |
                (static_cast<std::uint32_t>(bytes[3]) << 24);
        return true;
    }

    static bool readFloat(std::istream& input, float& value) {
        std::uint32_t bits = 0;
        if (!readU32(input, bits))
            return false;
        std::memcpy(&value, &bits, sizeof(value));
        return std::isfinite(value);
    }

    static void setError(std::string* error, const char* message) {
        if (error != nullptr)
            *error = message;
    }

    std::array<Slot, 2> slots_ {};
    std::atomic<int> activeSlot_ {-1};
    std::atomic<uint64_t> generation_ {0};
    std::mutex writerMutex_;
    mutable std::shared_ptr<const KontaktPlaybackBank> kontaktPlaybackBank_;
    std::mutex kontaktBankMutex_;
    std::vector<std::shared_ptr<const KontaktPlaybackBank>>
        retiredKontaktPlaybackBanks_;
};

} // namespace detail
} // namespace fmvst
