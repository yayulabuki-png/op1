// Windows VST 3 instrument wrapper for the PURE PIANO engine.
#include "public.sdk/source/vst/vstsinglecomponenteffect.h"
#include "public.sdk/source/main/pluginfactory.h"
#include "pluginterfaces/base/funknownimpl.h"
#include "pluginterfaces/vst/ivstevents.h"
#include "pluginterfaces/vst/ivstparameterchanges.h"
#include "pluginterfaces/vst/ivsteditcontroller.h"
#include "pluginterfaces/vst/ivstmidicontrollers.h"
#include "pluginterfaces/gui/iplugview.h"
#include "base/source/fstreamer.h"
#include "base/source/fobject.h"
#include "pluginterfaces/base/ustring.h"

#include "src/engine/Piano.h"
#include "src/dsp/Effects.h"
#include "src/ui/MeasurementPicker.h"
#include "src/ui/MeasurementProgressWindow.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <iterator>
#include <mutex>
#include <vector>
#include <string>
#include <cstring>
#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <commdlg.h>
#include <shlobj.h>
#include <objbase.h>

namespace Steinberg {
namespace Vst {
namespace {

using namespace fmvst;

enum ParameterId : ParamID {
    kBrightnessId = 1001,
    kWarmthId     = 1002,
    kResonanceId  = 1003,
    kSpaceId      = 1004,
    kOutputId     = 1005,
    kSustainId    = 1006,
    kSoftPedalId  = 1007,
    kMicrophoneId = 1008,
    kMicrophoneMixId = 1009
};

constexpr int kVoiceCount = 128;
constexpr int32 kStateMagicV1 = 0x4F503150; // "OP1P"
constexpr int32 kStateMagic = 0x4F503250;   // "OP2P", measured preset data
constexpr int32 kStateMagicV3 = 0x4F503350; // "OP3P", microphone selection and blend
constexpr int32 kStateMagicV4 = 0x4F503450; // "OP4P", Kontakt playback bank assets

struct ParameterCursor {
    IParamValueQueue* queue = nullptr;
    ParamID id = 0;
    int32 index = 0;
    int32 count = 0;
    int32 offset = 0;
    ParamValue value = 0.0;
    bool hasPoint = false;
};

class PurePiano final : public SingleComponentEffect, public IMidiMapping {
public:
    PurePiano() = default;

    static FUnknown* createInstance(void*) {
        return static_cast<IAudioProcessor*>(new PurePiano());
    }

    IPlugView* PLUGIN_API createView(FIDString name) SMTG_OVERRIDE;

    tresult PLUGIN_API initialize(FUnknown* context) SMTG_OVERRIDE {
        const auto result = SingleComponentEffect::initialize(context);
        if (result != kResultOk)
            return result;

        addAudioOutput(STR16("Stereo Out"), SpeakerArr::kStereo);
        addEventInput(STR16("MIDI In"), 16);

        const int32 flags = ParameterInfo::kCanAutomate;
        parameters.addParameter(USTRING("Brightness"), nullptr,
                                kStepCountContinuous, 0.50, flags, kBrightnessId);
        parameters.addParameter(USTRING("Warmth"), nullptr,
                                kStepCountContinuous, 0.65, flags, kWarmthId);
        parameters.addParameter(USTRING("String Resonance"), nullptr,
                                kStepCountContinuous, 0.50, flags, kResonanceId);
        parameters.addParameter(USTRING("Room"), nullptr,
                                kStepCountContinuous, 0.45, flags, kSpaceId);
        parameters.addParameter(USTRING("Output"), USTRING("%"),
                                kStepCountContinuous, 0.80, flags, kOutputId);
        parameters.addParameter(USTRING("Sustain Pedal"), USTRING("%"),
                                kStepCountContinuous, 0.0, flags, kSustainId);
        parameters.addParameter(USTRING("Soft Pedal"), nullptr,
                                kStepCountToggle, 0.0, flags, kSoftPedalId);
        parameters.addParameter(USTRING("Microphone Profile"), nullptr,
                                kStepCountContinuous, 0.0, flags, kMicrophoneId);
        parameters.addParameter(USTRING("Microphone Blend"), USTRING("%"),
                                kStepCountContinuous, 0.0, flags, kMicrophoneMixId);

        {
            PianoModel::PresetScope presetScope(presetStore);
            resetEngine();
        }
        return kResultOk;
    }

    tresult PLUGIN_API setActive(TBool state) SMTG_OVERRIDE {
        if (state) {
            PianoModel::PresetScope presetScope(presetStore);
            resetEngine();
        }
        return kResultOk;
    }

    tresult PLUGIN_API setupProcessing(ProcessSetup& setup) SMTG_OVERRIDE {
        const auto result = SingleComponentEffect::setupProcessing(setup);
        if (result != kResultOk)
            return result;

        if (!std::isfinite(setup.sampleRate) ||
            setup.sampleRate < 8000.0 || setup.sampleRate > 384000.0)
            return kResultFalse;

        sampleRate = setup.sampleRate;
        PianoModel::PresetScope presetScope(presetStore);
        resetEngine();
        return kResultOk;
    }

    tresult PLUGIN_API canProcessSampleSize(int32 symbolicSampleSize) SMTG_OVERRIDE {
        return symbolicSampleSize == kSample32 ? kResultTrue : kResultFalse;
    }

    tresult PLUGIN_API setBusArrangements(SpeakerArrangement* inputs, int32 numIns,
                                          SpeakerArrangement* outputs,
                                          int32 numOuts) SMTG_OVERRIDE {
        if (numIns != 0 || numOuts != 1 || outputs == nullptr)
            return kResultFalse;
        if (outputs[0] != SpeakerArr::kStereo && outputs[0] != SpeakerArr::kMono)
            return kResultFalse;
        return SingleComponentEffect::setBusArrangements(inputs, numIns, outputs, numOuts);
    }

    uint32 PLUGIN_API getTailSamples() SMTG_OVERRIDE {
        return static_cast<uint32>(sampleRate * 5.0);
    }

    tresult PLUGIN_API getMidiControllerAssignment(int32 busIndex, int16,
                                                    CtrlNumber midiControllerNumber,
                                                    ParamID& tag) SMTG_OVERRIDE {
        if (busIndex != 0)
            return kResultFalse;
        if (midiControllerNumber == kCtrlSustainOnOff) {
            tag = kSustainId;
            return kResultTrue;
        }
        if (midiControllerNumber == kCtrlSoftPedalOnOff) {
            tag = kSoftPedalId;
            return kResultTrue;
        }
        return kResultFalse;
    }

    tresult PLUGIN_API process(ProcessData& data) SMTG_OVERRIDE {
        PianoModel::PresetScope presetScope(presetStore);
        const uint64_t currentPresetGeneration = PianoModel::presetGeneration();
        const size_t requestedMicrophone =
            selectedMicrophoneProfile.load(std::memory_order_relaxed);
        const float requestedBlend = microphoneBlend.load(std::memory_order_relaxed);
        if (currentPresetGeneration != preparedPresetGeneration ||
            requestedMicrophone != preparedMicrophoneProfile) {
            if (currentPresetGeneration != preparedPresetGeneration)
                strings.prepare(sampleRate, 1.7);
            configureMicrophoneProfile();
            preparedPresetGeneration = currentPresetGeneration;
        } else if (std::fabs(requestedBlend - preparedMicrophoneBlend) > 1.0e-5f) {
            microphoneMixer.setBlend(requestedBlend);
            preparedMicrophoneBlend = requestedBlend;
        }
        consumeUiNoteEvents();
        if (data.numSamples <= 0 || data.numOutputs <= 0 || data.outputs == nullptr)
            return kResultOk;
        if (data.symbolicSampleSize != kSample32)
            return kResultFalse;

        auto& output = data.outputs[0];
        if (output.numChannels < 1 || output.channelBuffers32 == nullptr)
            return kResultFalse;

        for (int32 channel = 0; channel < output.numChannels; ++channel) {
            if (output.channelBuffers32[channel] == nullptr)
                return kResultFalse;
            std::fill_n(output.channelBuffers32[channel], data.numSamples, 0.0f);
        }
        output.silenceFlags = 0;

        float* outLeft = output.channelBuffers32[0];
        float* outRight = output.numChannels > 1 ? output.channelBuffers32[1] : nullptr;

        std::array<ParameterCursor, 16> parameterCursors {};
        int32 parameterCursorCount = 0;
        if (data.inputParameterChanges != nullptr) {
            const int32 queueCount = std::min<int32>(
                data.inputParameterChanges->getParameterCount(),
                static_cast<int32>(parameterCursors.size()));
            for (int32 i = 0; i < queueCount; ++i) {
                auto* queue = data.inputParameterChanges->getParameterData(i);
                if (queue == nullptr)
                    continue;
                auto& cursor = parameterCursors[static_cast<size_t>(parameterCursorCount++)];
                cursor.queue = queue;
                cursor.id = queue->getParameterId();
                cursor.count = queue->getPointCount();
                loadNextParameterPoint(cursor, data.numSamples);
            }
        }

        IEventList* events = data.inputEvents;
        const int32 eventCount = events != nullptr ? events->getEventCount() : 0;
        int32 eventIndex = 0;
        Event nextEvent {};
        bool hasEvent = readNextEvent(events, eventCount, eventIndex, nextEvent);

        int32 position = 0;
        while (position < data.numSamples) {
            while (hasEvent && eventOffset(nextEvent, data.numSamples) <= position) {
                handleEvent(nextEvent);
                hasEvent = readNextEvent(events, eventCount, eventIndex, nextEvent);
            }

            for (int32 i = 0; i < parameterCursorCount; ++i) {
                auto& cursor = parameterCursors[static_cast<size_t>(i)];
                while (cursor.hasPoint && cursor.offset <= position) {
                    applyParameter(cursor.id, cursor.value);
                    ++cursor.index;
                    loadNextParameterPoint(cursor, data.numSamples);
                }
            }

            int32 end = std::min<int32>(data.numSamples, position + fmvst::kChunk);
            if (hasEvent) {
                const int32 offset = eventOffset(nextEvent, data.numSamples);
                if (offset > position)
                    end = std::min(end, offset);
            }
            for (int32 i = 0; i < parameterCursorCount; ++i) {
                const auto& cursor = parameterCursors[static_cast<size_t>(i)];
                if (cursor.hasPoint && cursor.offset > position)
                    end = std::min(end, cursor.offset);
            }

            if (end <= position)
                end = std::min<int32>(data.numSamples, position + 1);

            renderSegment(outLeft, outRight, position, end - position);
            position = end;
        }

        while (hasEvent && eventOffset(nextEvent, data.numSamples) <= data.numSamples) {
            handleEvent(nextEvent);
            hasEvent = readNextEvent(events, eventCount, eventIndex, nextEvent);
        }
        for (int32 i = 0; i < parameterCursorCount; ++i) {
            auto& cursor = parameterCursors[static_cast<size_t>(i)];
            while (cursor.hasPoint && cursor.offset <= data.numSamples) {
                applyParameter(cursor.id, cursor.value);
                ++cursor.index;
                loadNextParameterPoint(cursor, data.numSamples);
            }
        }

        return kResultOk;
    }

    tresult PLUGIN_API setState(IBStream* state) SMTG_OVERRIDE {
        if (state == nullptr)
            return kInvalidArgument;

        IBStreamer streamer(state, kLittleEndian);
        int32 magic = 0;
        float values[9] {};
        if (!streamer.readInt32(magic) ||
            (magic != kStateMagicV1 && magic != kStateMagic &&
             magic != kStateMagicV3 && magic != kStateMagicV4))
            return kResultFalse;
        const int stateValueCount =
            (magic == kStateMagicV3 || magic == kStateMagicV4) ? 9 : 7;
        for (int i = 0; i < stateValueCount; ++i) {
            if (!streamer.readFloat(values[i]) || !std::isfinite(values[i]))
                return kResultFalse;
        }

        std::vector<char> presetBytes;
        if (magic == kStateMagic || magic == kStateMagicV3 ||
            magic == kStateMagicV4) {
            int32 presetSize = 0;
            if (!streamer.readInt32(presetSize) || presetSize < 0 ||
                presetSize > 256 * 1024 * 1024)
                return kResultFalse;
            presetBytes.resize(static_cast<size_t>(presetSize));
            if (presetSize > 0 &&
                !streamer.readRaw(presetBytes.data(), presetSize))
                return kResultFalse;
        }

        std::vector<char> kontaktBytes;
        if (magic == kStateMagicV4) {
            int32 kontaktSize = 0;
            if (!streamer.readInt32(kontaktSize) || kontaktSize < 0 ||
                static_cast<uint64_t>(kontaktSize) >
                    KontaktPlaybackBank::kMaximumBytes)
                return kResultFalse;
            kontaktBytes.resize(static_cast<size_t>(kontaktSize));
            if (kontaktSize > 0 &&
                !streamer.readRaw(kontaktBytes.data(), kontaktSize))
                return kResultFalse;
        }

        PianoModel::PresetScope presetScope(presetStore);
        std::string presetError;
        if ((magic == kStateMagic || magic == kStateMagicV3 ||
             magic == kStateMagicV4) &&
            !presetBytes.empty()) {
            if (!PianoModel::loadPresetFromBytes(
                    presetBytes.data(), presetBytes.size(), &presetError))
                return kResultFalse;
        } else {
            PianoModel::resetPreset();
        }
        if (!kontaktBytes.empty()) {
            if (!PianoModel::loadKontaktPlaybackBankFromBytes(
                    kontaktBytes.data(), kontaktBytes.size(), &presetError))
                return kResultFalse;
        } else {
            PianoModel::clearKontaktPlaybackBank();
        }

        const ParamValue brightness = std::clamp<double>(values[0], 0.0, 1.0);
        const ParamValue warmth = std::clamp<double>(values[1], 0.0, 1.0);
        const ParamValue resonance = std::clamp<double>(values[2], 0.0, 1.0);
        const ParamValue room = std::clamp<double>(values[3], 0.0, 1.0);
        const ParamValue output = std::clamp<double>(values[4], 0.0, 1.0);
        const ParamValue sustainValue = std::clamp<ParamValue>(values[5], 0.0, 1.0);
        const ParamValue softValue = values[6] >= 0.5f ? 1.0 : 0.0;
        const bool hasMicrophoneState =
            magic == kStateMagicV3 || magic == kStateMagicV4;
        const ParamValue microphoneValue = hasMicrophoneState
            ? std::clamp<ParamValue>(values[7], 0.0, 1.0) : 0.0;
        const ParamValue microphoneMixValue = hasMicrophoneState
            ? std::clamp<ParamValue>(values[8], 0.0, 1.0) : 0.0;

        setParamNormalized(kBrightnessId, brightness);
        setParamNormalized(kWarmthId, warmth);
        setParamNormalized(kResonanceId, resonance);
        setParamNormalized(kSpaceId, room);
        setParamNormalized(kOutputId, output);
        setParamNormalized(kSustainId, sustainValue);
        setParamNormalized(kSoftPedalId, softValue);
        setParamNormalized(kMicrophoneId, microphoneValue);
        setParamNormalized(kMicrophoneMixId, microphoneMixValue);

        applyParameter(kBrightnessId, brightness);
        applyParameter(kWarmthId, warmth);
        applyParameter(kResonanceId, resonance);
        applyParameter(kSpaceId, room);
        applyParameter(kOutputId, output);
        applyParameter(kSustainId, sustainValue);
        applyParameter(kSoftPedalId, softValue);
        applyParameter(kMicrophoneId, microphoneValue);
        applyParameter(kMicrophoneMixId, microphoneMixValue);
        {
            std::lock_guard<std::mutex> guard(presetStateMutex);
            activePresetBytes = std::move(presetBytes);
        }
        resetEngine();
        return kResultOk;
    }

    tresult PLUGIN_API getState(IBStream* state) SMTG_OVERRIDE {
        if (state == nullptr)
            return kInvalidArgument;

        IBStreamer streamer(state, kLittleEndian);
        streamer.writeInt32(kStateMagicV4);
        streamer.writeFloat(tone.brightness);
        streamer.writeFloat(tone.warmth);
        streamer.writeFloat(tone.resonance);
        streamer.writeFloat(tone.space);
        streamer.writeFloat(outputGain);
        streamer.writeFloat(globalSustain);
        streamer.writeFloat(globalSoftPedal ? 1.0f : 0.0f);
        const size_t microphoneCount = microphoneProfileCount();
        const size_t selectedMicrophone = selectedMicrophoneProfile.load(
            std::memory_order_relaxed);
        streamer.writeFloat(microphoneCount > 1
            ? double(std::min(selectedMicrophone, microphoneCount - 1)) /
              double(microphoneCount - 1)
            : 0.0);
        streamer.writeFloat(microphoneBlend.load(std::memory_order_relaxed));
        std::vector<char> presetBytes;
        {
            std::lock_guard<std::mutex> guard(presetStateMutex);
            presetBytes = activePresetBytes;
        }
        std::vector<char> kontaktBytes;
        {
            PianoModel::PresetScope presetScope(presetStore);
            const auto bank = PianoModel::kontaktPlaybackBank();
            std::string serializationError;
            if (bank && !bank->serialize(kontaktBytes, &serializationError))
                return kResultFalse;
        }
        if (presetBytes.size() > 256u * 1024u * 1024u ||
            kontaktBytes.size() > KontaktPlaybackBank::kMaximumBytes)
            return kResultFalse;
        streamer.writeInt32(static_cast<int32>(presetBytes.size()));
        if (!presetBytes.empty() &&
            !streamer.writeRaw(presetBytes.data(), static_cast<int32>(presetBytes.size())))
            return kResultFalse;
        streamer.writeInt32(static_cast<int32>(kontaktBytes.size()));
        if (!kontaktBytes.empty() &&
            !streamer.writeRaw(kontaktBytes.data(), static_cast<int32>(kontaktBytes.size())))
            return kResultFalse;
        return kResultOk;
    }

    size_t microphoneProfileCount() {
        PianoModel::PresetScope scope(presetStore);
        return PianoModel::microphoneCount();
    }

    size_t selectedMicrophoneProfileIndex() const noexcept {
        return selectedMicrophoneProfile.load(std::memory_order_relaxed);
    }

    bool microphoneProfileInfo(size_t index, AcousticMicrophoneProfile& profile) {
        PianoModel::PresetScope scope(presetStore);
        return PianoModel::microphoneProfile(index, profile);
    }

    // Preset management is called by the embedded editor on the UI thread.
    // Preset bytes are also embedded in the VST3 component state so DAW projects
    // remain portable when the original .fmpreset file is moved or renamed.
    bool loadMeasuredPresetFromFile(const std::filesystem::path& path,
                                    std::string* error = nullptr) {
        std::vector<char> bytes;
        if (!PianoModel::readPresetBytes(path, bytes, error))
            return false;
        PianoModel::PresetScope presetScope(presetStore);
        auto bankPath = path;
        bankPath.replace_extension(".kontaktbank");
        std::vector<char> kontaktBytes;
        std::error_code bankError;
        if (std::filesystem::exists(bankPath, bankError) && !bankError) {
            const auto bankSize = std::filesystem::file_size(bankPath, bankError);
            if (bankError || bankSize == 0 ||
                bankSize > KontaktPlaybackBank::kMaximumBytes) {
                if (error != nullptr)
                    *error = "The Kontakt playback bank is unavailable, empty, or exceeds 1 GiB.";
                return false;
            }
            std::ifstream bankStream(bankPath, std::ios::binary);
            if (!bankStream) {
                if (error != nullptr) *error = "Could not open the Kontakt playback bank.";
                return false;
            }
            kontaktBytes.resize(static_cast<size_t>(bankSize));
            bankStream.read(kontaktBytes.data(),
                            static_cast<std::streamsize>(kontaktBytes.size()));
            if (!bankStream ||
                static_cast<std::uint64_t>(bankStream.gcount()) != bankSize)
                return false;
        }
        if (!PianoModel::loadPresetFromBytes(bytes.data(), bytes.size(), error))
            return false;
        if (!kontaktBytes.empty()) {
            if (!PianoModel::loadKontaktPlaybackBankFromBytes(
                    kontaktBytes.data(), kontaktBytes.size(), error))
                return false;
        } else {
            PianoModel::clearKontaktPlaybackBank();
        }
        {
            std::lock_guard<std::mutex> guard(presetStateMutex);
            activePresetBytes = std::move(bytes);
        }
        return true;
    }

    void restoreFactoryMeasuredPreset() {
        PianoModel::PresetScope presetScope(presetStore);
        PianoModel::resetPreset();
        std::lock_guard<std::mutex> guard(presetStateMutex);
        activePresetBytes.clear();
        PianoModel::clearKontaktPlaybackBank();
    }

    bool postUiNoteOn(int note, int velocity) noexcept {
        return postUiNoteEvent(1, note, velocity);
    }

    bool postUiNoteOff(int note) noexcept {
        return postUiNoteEvent(0, note, 0);
    }

    OBJ_METHODS(PurePiano, SingleComponentEffect)
    tresult PLUGIN_API queryInterface(const TUID _iid, void** obj) SMTG_OVERRIDE {
        DEF_INTERFACE(IMidiMapping)
        return SingleComponentEffect::queryInterface(_iid, obj);
    }
    REFCOUNT_METHODS(SingleComponentEffect)

private:
    struct UiNoteEvent {
        uint8_t type = 0; // 1 = note-on, 0 = note-off
        uint8_t note = 0;
        uint8_t velocity = 0;
    };

    bool postUiNoteEvent(uint8_t type, int note, int velocity) noexcept {
        if (note < 21 || note > 108)
            return false;
        const uint32_t write = uiWriteIndex.load(std::memory_order_relaxed);
        const uint32_t read = uiReadIndex.load(std::memory_order_acquire);
        if (write - read >= uiNoteEvents.size()) {
            uiQueueOverflow.store(true, std::memory_order_release);
            return false;
        }
        uiNoteEvents[write % uiNoteEvents.size()] = {
            type, static_cast<uint8_t>(note),
            static_cast<uint8_t>(std::clamp(velocity, 1, 127))
        };
        uiWriteIndex.store(write + 1, std::memory_order_release);
        return true;
    }

    void consumeUiNoteEvents() {
        if (uiQueueOverflow.exchange(false, std::memory_order_acq_rel)) {
            for (auto& voice : voices)
                if (voice.active)
                    voice.kill();
        }
        uint32_t read = uiReadIndex.load(std::memory_order_relaxed);
        const uint32_t write = uiWriteIndex.load(std::memory_order_acquire);
        while (read != write) {
            const UiNoteEvent event = uiNoteEvents[read % uiNoteEvents.size()];
            if (event.type == 1)
                startVoice(0, event.note, event.velocity);
            else
                noteOff(0, event.note);
            ++read;
        }
        uiReadIndex.store(read, std::memory_order_release);
    }

    void triggerPedalEvent(int channel, std::uint32_t eventId,
                           int intensity) noexcept {
        if (channel < 0 || channel >= 16 ||
            eventId < kAcousticPedalSustainDown || eventId > kAcousticRelease)
            return;
        const size_t channelIndex = static_cast<size_t>(channel);
        const size_t slot = static_cast<size_t>(eventId - kAcousticPedalSustainDown);
        const std::uint32_t count =
            PianoModel::acousticEventVariantCount(eventId, 0, intensity);
        const std::uint32_t seed = ++pedalEventSequence *
            0x9e3779b9u ^ (std::uint32_t(channel + 1) << 16) ^ eventId;
        const std::uint32_t variant = count > 0 ? seed % count : 0;
        AcousticEventModel model;
        if (!PianoModel::acousticEvent(eventId, 0, intensity, model, variant))
            return;
        pedalEventVoices[channelIndex][slot].trigger(
            model, std::clamp(float(intensity) / 100.0f, 0.05f, 1.2f), seed);
    }

    void configureMicrophoneProfile() noexcept {
        const size_t count = PianoModel::microphoneCount();
        const size_t requested = count > 0
            ? std::min(selectedMicrophoneProfile.load(std::memory_order_relaxed), count - 1)
            : 0;
        MicrophoneTransferModel reference {}, target {};
        if (count > 0)
            PianoModel::microphoneTransfer(
                PianoModel::referenceMicrophoneIndex(), reference);
        if (count > 0)
            PianoModel::microphoneTransfer(requested, target);
        if (target.relativeDelayMs < 0.0f) {
            reference.relativeDelayMs += -target.relativeDelayMs;
            target.relativeDelayMs = 0.0f;
        }
        preparedMicrophoneBlend = microphoneBlend.load(std::memory_order_relaxed);
        microphoneMixer.configure(reference, target, preparedMicrophoneBlend);
        preparedMicrophoneProfile = requested;
    }

    void startVoice(int channel, int note, int velocity) {
        PianoVoice* voice = nullptr;
        for (auto& candidate : voices) {
            if (!candidate.active) {
                voice = &candidate;
                break;
            }
        }
        if (voice == nullptr) {
            for (auto& candidate : voices) {
                if (!candidate.held && !candidate.sustained &&
                    (voice == nullptr || candidate.level < voice->level))
                    voice = &candidate;
            }
        }
        if (voice == nullptr) {
            voice = &voices[0];
            for (auto& candidate : voices) {
                if (candidate.age < voice->age)
                    voice = &candidate;
            }
        }
        voice->start(channel, note, std::clamp(velocity, 1, 127),
                     tone, ++voiceStamp, softPedal[static_cast<size_t>(channel)],
                     sampleStartModulation[static_cast<size_t>(channel)]);
        if (sustain[static_cast<size_t>(channel)] > 0.005f)
            voice->setSustainAmount(sustain[static_cast<size_t>(channel)]);
    }

    static int32 eventOffset(const Event& event, int32 numSamples) {
        return std::clamp<int32>(event.sampleOffset, 0, numSamples);
    }

    static bool readNextEvent(IEventList* events, int32 count, int32& index, Event& event) {
        while (events != nullptr && index < count) {
            if (events->getEvent(index++, event) == kResultOk)
                return true;
        }
        return false;
    }

    static void loadNextParameterPoint(ParameterCursor& cursor, int32 numSamples) {
        cursor.hasPoint = false;
        while (cursor.queue != nullptr && cursor.index < cursor.count) {
            if (cursor.queue->getPoint(cursor.index, cursor.offset, cursor.value) == kResultTrue) {
                cursor.offset = std::clamp<int32>(cursor.offset, 0, numSamples);
                cursor.hasPoint = true;
                return;
            }
            ++cursor.index;
        }
    }

    void applyParameter(ParamID id, ParamValue normalized) {
        const float value = static_cast<float>(std::clamp<ParamValue>(normalized, 0.0, 1.0));
        switch (id) {
            case kBrightnessId: tone.brightness = value; break;
            case kWarmthId:     tone.warmth = value; break;
            case kResonanceId:  tone.resonance = value; break;
            case kSpaceId:      tone.space = value; break;
            case kOutputId:     outputGain = value; break;
            case kSustainId:    setGlobalSustain(value); break;
            case kSoftPedalId: setGlobalSoftPedal(value >= 0.5f); break;
            case kMicrophoneId: {
                const size_t count = PianoModel::microphoneCount();
                const size_t index = count > 1
                    ? static_cast<size_t>(std::lround(value * double(count - 1))) : 0;
                selectedMicrophoneProfile.store(index, std::memory_order_relaxed);
                break;
            }
            case kMicrophoneMixId:
                microphoneBlend.store(value, std::memory_order_relaxed);
                break;
            default: break;
        }
    }

    void setGlobalSustain(float amount) {
        const float next = std::clamp(amount, 0.f, 1.f);
        const bool wasDown = globalSustain > 0.005f;
        const bool isDown = next > 0.005f;
        globalSustain = next;
        if (wasDown != isDown) {
            triggerPedalEvent(0, isDown ? kAcousticPedalSustainDown
                                        : kAcousticPedalSustainUp,
                              isDown ? 127 : 96);
            triggerPedalEvent(0, isDown ? kAcousticDamperLift
                                        : kAcousticDamperReturn,
                              isDown ? 127 : 96);
        }
        for (size_t channel = 0; channel < sustain.size(); ++channel) {
            sustain[channel] = globalSustain;
            for (auto& voice : voices) {
                if (voice.active && voice.channel == static_cast<int>(channel))
                    voice.setSustainAmount(sustain[channel]);
            }
        }
    }

    void setGlobalSoftPedal(bool down) {
        if (globalSoftPedal != down)
            triggerPedalEvent(0, down ? kAcousticPedalSoftDown
                                      : kAcousticPedalSoftUp, 96);
        globalSoftPedal = down;
        softPedal.fill(down ? 1.0f : 0.0f);
    }

    void handleEvent(const Event& event) {
        if (event.busIndex != 0)
            return;

        if (event.type == Event::kNoteOnEvent) {
            const int channel = std::clamp<int>(event.noteOn.channel, 0, 15);
            const int note = event.noteOn.pitch;
            if (note < 21 || note > 108)
                return;
            const float velocity = std::clamp(event.noteOn.velocity, 0.0f, 1.0f);
            if (velocity <= 0.0f) {
                noteOff(channel, note);
                return;
            }

            startVoice(channel, note,
                       std::max(1, static_cast<int>(velocity * 127.0f + 0.5f)));
            return;
        }

        if (event.type == Event::kNoteOffEvent) {
            const int note = event.noteOff.pitch;
            if (note >= 21 && note <= 108) {
                noteOff(std::clamp<int>(event.noteOff.channel, 0, 15), note);
            }
            return;
        }

        if (event.type == Event::kLegacyMIDICCOutEvent) {
            const int channel = std::clamp<int>(event.midiCCOut.channel, 0, 15);
            const int controller = event.midiCCOut.controlNumber;
            const int value = std::clamp<int>(event.midiCCOut.value, 0, 127);
            const size_t ch = static_cast<size_t>(channel);

            if (controller == 1) {
                sampleStartModulation[ch] = float(value) / 127.0f;
            } else if (controller == 64) {
                const float previous = sustain[ch];
                sustain[ch] = float(value) / 127.f;
                if ((previous > 0.005f) != (sustain[ch] > 0.005f)) {
                    const bool down = sustain[ch] > 0.005f;
                    const int intensity = down ? value :
                        std::clamp(127 - int(previous * 127.0f), 1, 127);
                    triggerPedalEvent(channel,
                        down ? kAcousticPedalSustainDown : kAcousticPedalSustainUp,
                        intensity);
                    triggerPedalEvent(channel,
                        down ? kAcousticDamperLift : kAcousticDamperReturn,
                        intensity);
                }
                for (auto& voice : voices) {
                    if (voice.active && voice.channel == channel)
                        voice.setSustainAmount(sustain[ch]);
                }
            } else if (controller == 66) {
                const bool down = value >= 64;
                if (sostenuto[ch] != down) {
                    sostenuto[ch] = down;
                    triggerPedalEvent(channel,
                        down ? kAcousticPedalSostenutoDown
                             : kAcousticPedalSostenutoUp,
                        down ? value : 96);
                    for (auto& voice : voices) {
                        if (voice.active && voice.channel == channel)
                            voice.setSostenuto(down);
                    }
                }
            } else if (controller == 67) {
                const bool down = value >= 64;
                const bool wasDown = softPedal[ch] > 0.5f;
                if (wasDown != down)
                    triggerPedalEvent(channel,
                        down ? kAcousticPedalSoftDown : kAcousticPedalSoftUp,
                        down ? value : 96);
                softPedal[ch] = down ? 1.0f : 0.0f;
            } else if (controller == 120) {
                for (auto& voice : voices) {
                    if (voice.active && voice.channel == channel)
                        voice.kill();
                }
            } else if (controller == 123) {
                for (auto& voice : voices) {
                    if (voice.active && voice.channel == channel)
                        voice.release();
                }
            }
        }
    }

    void noteOff(int channel, int note) {
        PianoVoice* oldest = nullptr;
        for (auto& voice : voices) {
            if (voice.active && voice.held && voice.channel == channel && voice.note == note &&
                (oldest == nullptr || voice.age < oldest->age))
                oldest = &voice;
        }
        if (oldest != nullptr)
            oldest->release();
    }

    void resetEngine() {
        for (auto& voice : voices)
            voice.prepare(sampleRate);
        for (auto& channelEvents : pedalEventVoices)
            for (auto& eventVoice : channelEvents)
                eventVoice.prepare(sampleRate);
        sustain.fill(globalSustain);
        softPedal.fill(globalSoftPedal ? 1.0f : 0.0f);
        sampleStartModulation.fill(0.0f);
        sostenuto.fill(false);
        microphoneMixer.prepare(sampleRate, 1.0);
        voiceStamp = 0;
        pedalEventSequence = 0;
        strings.prepare(sampleRate, 1.7);
        preparedPresetGeneration = PianoModel::presetGeneration();
        configureMicrophoneProfile();
        reverb.prepare(sampleRate, 2.4, 4800.0);
    }

    void renderSegment(float* outLeft, float* outRight, int32 offset, int32 samples) {
        if (samples <= 0 || samples > fmvst::kChunk)
            return;

        float left[fmvst::kChunk] {};
        float right[fmvst::kChunk] {};
        for (auto& voice : voices) {
            if (!voice.active)
                continue;
            float voiceLeft[fmvst::kChunk] {};
            float voiceRight[fmvst::kChunk] {};
            voice.render(voiceLeft, voiceRight, samples);
            for (int32 i = 0; i < samples; ++i) {
                left[i] += voiceLeft[i] * 0.20f;
                right[i] += voiceRight[i] * 0.20f;
            }
        }

        // Resolve global pedal lift and per-key held/sustained overrides once.
        std::array<float, Sympathetic::kStrings> damperLift {};
        float globalLift = 0.f;
        for (float pedal : sustain)
            globalLift = std::max(globalLift, pedal);
        damperLift.fill(globalLift);
        for (const auto& voice : voices) {
            if (!voice.active || voice.note < Sympathetic::kLowest ||
                voice.note >= Sympathetic::kLowest + Sympathetic::kStrings)
                continue;
            float& lift = damperLift[static_cast<size_t>(
                voice.note - Sympathetic::kLowest)];
            if (voice.held)
                lift = 1.f;
            else if (voice.sustained)
                lift = std::max(lift, voice.sustainPedalAmount());
        }
        strings.update([&damperLift](int note) {
            const int index = note - Sympathetic::kLowest;
            return index >= 0 && index < Sympathetic::kStrings
                ? damperLift[static_cast<size_t>(index)] : 0.f;
        });
        strings.process(tone.resonance * 3.6f, left, right, samples);
        for (auto& channelEvents : pedalEventVoices)
            for (auto& eventVoice : channelEvents)
                if (eventVoice.active())
                    eventVoice.render(left, right, samples);

        for (int32 i = 0; i < samples; ++i) {
            const float send = (left[i] + right[i]) * 0.5f * tone.space * 0.85f;
            reverb.process(send, left[i], right[i]);
        }
        microphoneMixer.process(left, right, samples);
        for (int32 i = 0; i < samples; ++i) {
            if (outRight != nullptr) {
                outLeft[offset + i] = left[i] * outputGain;
                outRight[offset + i] = right[i] * outputGain;
            } else {
                outLeft[offset + i] = (left[i] + right[i]) * 0.5f * outputGain;
            }
        }
    }

    double sampleRate = 48000.0;
    uint64_t voiceStamp = 0;
    PianoTone tone {};
    float outputGain = 0.80f;
    float globalSustain = 0.f;
    bool globalSoftPedal = false;
    std::array<PianoVoice, kVoiceCount> voices {};
    std::array<float, 16> sustain {};
    std::array<float, 16> softPedal {};
    std::array<float, 16> sampleStartModulation {};
    std::array<bool, 16> sostenuto {};
    std::array<std::array<ParametricTransientVoice, 12>, 16> pedalEventVoices {};
    std::uint64_t pedalEventSequence = 0;
    ParametricMicrophoneMixer microphoneMixer;
    std::atomic<size_t> selectedMicrophoneProfile {0};
    std::atomic<float> microphoneBlend {0.0f};
    size_t preparedMicrophoneProfile = std::numeric_limits<size_t>::max();
    float preparedMicrophoneBlend = -1.0f;
    Sympathetic strings;
    Reverb reverb;
    detail::RuntimePresetStore presetStore;
    uint64_t preparedPresetGeneration = 0;
    std::mutex presetStateMutex;
    std::vector<char> activePresetBytes;
    std::array<UiNoteEvent, 256> uiNoteEvents {};
    std::atomic<uint32_t> uiWriteIndex {0};
    std::atomic<uint32_t> uiReadIndex {0};
    std::atomic<bool> uiQueueOverflow {false};
};

// Native Win32 editor view for the VST3 build.
// This file is included from pure_piano.cpp inside its private implementation
// namespace so the editor can talk to the matching processor instance.
class PurePianoView final : public FObject, public IPlugView {
public:
    PurePianoView(PurePiano* processor)
        : processor_(processor) {
        rect_ = {0, 0, kEditorWidth, kEditorHeight};
    }

    ~PurePianoView() override {
        releaseKeyboardNotes();
        if (measurementProcess_ != nullptr) {
            if (WaitForSingleObject(measurementProcess_, 0) == WAIT_TIMEOUT)
                TerminateProcess(measurementProcess_, 1);
            CloseHandle(measurementProcess_);
            measurementProcess_ = nullptr;
        }
        if (hwnd_ != nullptr)
            DestroyWindow(hwnd_);
        if (font_ != nullptr)
            DeleteObject(font_);
        if (titleFont_ != nullptr)
            DeleteObject(titleFont_);
    }

    OBJ_METHODS(PurePianoView, FObject)
    REFCOUNT_METHODS(FObject)

    tresult PLUGIN_API queryInterface(const TUID iid, void** obj) SMTG_OVERRIDE {
        QUERY_INTERFACE(iid, obj, IPlugView::iid, IPlugView)
        return FObject::queryInterface(iid, obj);
    }

    tresult PLUGIN_API isPlatformTypeSupported(FIDString type) SMTG_OVERRIDE {
        return type != nullptr && std::strcmp(type, "HWND") == 0
            ? kResultOk : kResultFalse;
    }

    tresult PLUGIN_API attached(void* parent, FIDString type) SMTG_OVERRIDE {
        if (parent == nullptr || isPlatformTypeSupported(type) != kResultOk)
            return kResultFalse;
        if (hwnd_ != nullptr)
            return kResultOk;
        if (!registerWindowClass())
            return kResultFalse;

        INITCOMMONCONTROLSEX controls {};
        controls.dwSize = sizeof(controls);
        controls.dwICC = ICC_BAR_CLASSES;
        InitCommonControlsEx(&controls);

        hwnd_ = CreateWindowExW(
            0, windowClassName(), L"",
            WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | WS_CLIPCHILDREN,
            0, 0, kEditorWidth, kEditorHeight,
            static_cast<HWND>(parent), nullptr, GetModuleHandleW(nullptr), this);
        if (hwnd_ == nullptr)
            return kResultFalse;

        createControls();
        layoutControls();
        syncParameters();
        SetTimer(hwnd_, kEditorTimer, 100, nullptr);
        return kResultOk;
    }

    tresult PLUGIN_API removed() SMTG_OVERRIDE {
        releaseKeyboardNotes();
        if (hwnd_ != nullptr) {
            KillTimer(hwnd_, kEditorTimer);
            DestroyWindow(hwnd_);
            hwnd_ = nullptr;
        }
        return kResultOk;
    }

    tresult PLUGIN_API onWheel(float) SMTG_OVERRIDE { return kResultFalse; }
    tresult PLUGIN_API onKeyDown(char16, int16, int16) SMTG_OVERRIDE {
        return kResultFalse;
    }
    tresult PLUGIN_API onKeyUp(char16, int16, int16) SMTG_OVERRIDE {
        return kResultFalse;
    }

    tresult PLUGIN_API getSize(ViewRect* size) SMTG_OVERRIDE {
        if (size == nullptr)
            return kInvalidArgument;
        *size = rect_;
        return kResultOk;
    }

    tresult PLUGIN_API onSize(ViewRect* newSize) SMTG_OVERRIDE {
        if (newSize == nullptr || hwnd_ == nullptr)
            return kResultFalse;
        if (newSize->right - newSize->left < kEditorWidth ||
            newSize->bottom - newSize->top < kEditorHeight)
            return kResultFalse;
        rect_ = *newSize;
        MoveWindow(hwnd_, 0, 0, newSize->right - newSize->left, newSize->bottom - newSize->top, TRUE);
        layoutControls();
        return kResultOk;
    }

    tresult PLUGIN_API onFocus(TBool state) SMTG_OVERRIDE {
        if (!state)
            releaseKeyboardNotes();
        return kResultOk;
    }

    tresult PLUGIN_API setFrame(IPlugFrame* frame) SMTG_OVERRIDE {
        frame_ = frame;
        return kResultOk;
    }

    tresult PLUGIN_API canResize() SMTG_OVERRIDE { return kResultFalse; }

    tresult PLUGIN_API checkSizeConstraint(ViewRect* size) SMTG_OVERRIDE {
        if (size == nullptr)
            return kInvalidArgument;
        size->right = size->left + kEditorWidth;
        size->bottom = size->top + kEditorHeight;
        return kResultOk;
    }

private:
    static constexpr int kEditorWidth = 820;
    static constexpr int kEditorHeight = 600;
    static constexpr int kKeyboardLeft = 22;
    static constexpr int kKeyboardTop = 450;
    static constexpr int kKeyboardWidth = 776;
    static constexpr int kKeyboardHeight = 126;
    static constexpr int kEditorTimer = 0x5F31;
    static constexpr int kPresetsButton = 8101;
    static constexpr int kMeasurementButton = 8102;
    static constexpr int kSoftButton = 8103;
    static constexpr int kStatusLabel = 8104;
    static constexpr int kMicrophoneCombo = 8105;
    static constexpr UINT kLoadPresetCommand = 8201;
    static constexpr UINT kRestoreFactoryCommand = 8202;
    static constexpr UINT kMeasureFolderCommand = 8203;

    struct Slider {
        ParamID parameter = 0;
        const wchar_t* title = L"";
        HWND label = nullptr;
        HWND value = nullptr;
        HWND track = nullptr;
        int x = 0;
        int y = 0;
    };

    static const wchar_t* windowClassName() {
        return L"PurePianoVst3EditorWindow";
    }

    static bool registerWindowClass() {
        static std::once_flag once;
        static bool registered = false;
        std::call_once(once, [] {
            WNDCLASSEXW wc {};
            wc.cbSize = sizeof(wc);
            wc.style = CS_HREDRAW | CS_VREDRAW;
            wc.lpfnWndProc = &PurePianoView::windowProc;
            wc.hInstance = GetModuleHandleW(nullptr);
            wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
            wc.lpszClassName = windowClassName();
            registered = RegisterClassExW(&wc) != 0 ||
                         GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
        });
        return registered;
    }

    static LRESULT CALLBACK windowProc(HWND window, UINT message,
                                       WPARAM wParam, LPARAM lParam) {
        PurePianoView* self = reinterpret_cast<PurePianoView*>(
            GetWindowLongPtrW(window, GWLP_USERDATA));
        if (message == WM_NCCREATE) {
            const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lParam);
            self = static_cast<PurePianoView*>(create->lpCreateParams);
            if (self != nullptr) {
                self->hwnd_ = window;
                SetWindowLongPtrW(window, GWLP_USERDATA,
                                  reinterpret_cast<LONG_PTR>(self));
            }
        }
        if (self != nullptr)
            return self->handleMessage(message, wParam, lParam);
        return DefWindowProcW(window, message, wParam, lParam);
    }

    HWND makeControl(const wchar_t* klass, const wchar_t* text,
                     DWORD style, int id, DWORD exStyle = 0) {
        HWND control = CreateWindowExW(
            exStyle, klass, text, WS_CHILD | WS_VISIBLE | style,
            0, 0, 1, 1, hwnd_,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
            GetModuleHandleW(nullptr), nullptr);
        if (control != nullptr && font_ != nullptr)
            SendMessageW(control, WM_SETFONT,
                         reinterpret_cast<WPARAM>(font_), TRUE);
        return control;
    }

    void createControls() {
        font_ = CreateFontW(-14, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                            CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                            DEFAULT_PITCH, L"Segoe UI");
        titleFont_ = CreateFontW(-23, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
                                 DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                                 CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                 DEFAULT_PITCH, L"Segoe UI");

        presetsButton_ = makeControl(L"BUTTON", L"PRESETS  ▾",
                                     BS_PUSHBUTTON | BS_OWNERDRAW | WS_TABSTOP, kPresetsButton);
        measurementButton_ = makeControl(L"BUTTON", L"MEASURE LIBRARY  ▾",
                                          BS_PUSHBUTTON | BS_OWNERDRAW | WS_TABSTOP,
                                          kMeasurementButton);
        hostLabel_ = makeControl(L"STATIC", L"MIDI INPUT  |  FROM HOST",
                                 SS_LEFT | SS_CENTERIMAGE, 8110);
        statusLabel_ = makeControl(L"STATIC", L"Factory piano ready  ·  Select Measure Library to import samples",
                                   SS_LEFT | SS_CENTERIMAGE, kStatusLabel);
        microphoneCombo_ = makeControl(
            L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP,
            kMicrophoneCombo);

        sliders_ = {{
            {kBrightnessId, L"BRIGHTNESS", nullptr, nullptr, nullptr, 24, 142},
            {kWarmthId, L"WARMTH", nullptr, nullptr, nullptr, 410, 142},
            {kResonanceId, L"STRING RESONANCE", nullptr, nullptr, nullptr, 24, 222},
            {kSpaceId, L"ROOM", nullptr, nullptr, nullptr, 410, 222},
            {kOutputId, L"OUTPUT", nullptr, nullptr, nullptr, 24, 302},
            {kSustainId, L"SUSTAIN DEPTH", nullptr, nullptr, nullptr, 410, 302},
            {kMicrophoneMixId, L"MICROPHONE BLEND", nullptr, nullptr, nullptr, 24, 382}
        }};

        for (auto& slider : sliders_) {
            slider.label = makeControl(L"STATIC", slider.title,
                                       SS_LEFT | SS_CENTERIMAGE, slider.parameter + 20);
            slider.value = makeControl(L"STATIC", L"0%",
                                       SS_RIGHT | SS_CENTERIMAGE, slider.parameter + 40);
            slider.track = makeControl(TRACKBAR_CLASSW, L"",
                TBS_HORZ | TBS_NOTICKS | WS_TABSTOP, slider.parameter);
            SendMessageW(slider.track, TBM_SETRANGE, TRUE, MAKELONG(0, 100));
            SendMessageW(slider.track, TBM_SETLINESIZE, 0, 1);
            SendMessageW(slider.track, TBM_SETPAGESIZE, 0, 10);
        }

        softButton_ = makeControl(L"BUTTON", L"Soft pedal",
            BS_AUTOCHECKBOX | WS_TABSTOP, kSoftButton);
        if (titleFont_ != nullptr && hwnd_ != nullptr)
            SendMessageW(hostLabel_, WM_SETFONT,
                         reinterpret_cast<WPARAM>(titleFont_), TRUE);
        refreshMicrophoneProfiles();
    }

    void layoutControls() {
        if (hwnd_ == nullptr)
            return;
        const auto place = [](HWND control, int x, int y, int width, int height) {
            if (control != nullptr)
                MoveWindow(control, x, y, width, height, TRUE);
        };
        place(presetsButton_, 22, 18, 116, 30);
        place(measurementButton_, 148, 18, 154, 30);
        place(hostLabel_, 330, 18, 250, 30);
        place(microphoneCombo_, 590, 18, 208, 220);
        place(statusLabel_, 292, 72, 506, 34);

        for (auto& slider : sliders_) {
            place(slider.label, slider.x, slider.y, 290, 18);
            place(slider.value, slider.x + 300, slider.y, 66, 18);
            place(slider.track, slider.x, slider.y + 22, 366, 28);
        }
        place(softButton_, 650, 330, 148, 30);
        InvalidateRect(hwnd_, nullptr, TRUE);
    }

    void syncParameters() {
        if (processor_ == nullptr)
            return;
        refreshMicrophoneProfiles();
        for (auto& slider : sliders_) {
            const int value = static_cast<int>(std::lround(
                std::clamp(processor_->getParamNormalized(slider.parameter),
                           0.0, 1.0) * 100.0));
            if (slider.track != nullptr)
                SendMessageW(slider.track, TBM_SETPOS, TRUE, value);
            updateSliderValue(slider, value);
        }
        const bool soft = processor_->getParamNormalized(kSoftPedalId) >= 0.5;
        if (softButton_ != nullptr)
            SendMessageW(softButton_, BM_SETCHECK, soft ? BST_CHECKED : BST_UNCHECKED, 0);
        if (microphoneCombo_ != nullptr)
            SendMessageW(microphoneCombo_, CB_SETCURSEL,
                         processor_->selectedMicrophoneProfileIndex(), 0);
    }

    void refreshMicrophoneProfiles() {
        if (processor_ == nullptr || microphoneCombo_ == nullptr)
            return;
        const size_t count = processor_->microphoneProfileCount();
        std::vector<std::wstring> labels;
        labels.reserve(count);
        std::wstring signature;
        for (size_t i = 0; i < count; ++i) {
            AcousticMicrophoneProfile profile;
            if (!processor_->microphoneProfileInfo(i, profile))
                continue;
            const auto widen = [](const std::string& value) {
                if (value.empty()) return std::wstring {};
                const int needed = MultiByteToWideChar(
                    CP_UTF8, 0, value.data(), static_cast<int>(value.size()),
                    nullptr, 0);
                std::wstring result(static_cast<size_t>(std::max(needed, 0)), L'\0');
                if (needed > 0)
                    MultiByteToWideChar(CP_UTF8, 0, value.data(),
                        static_cast<int>(value.size()), result.data(), needed);
                return result;
            };
            std::wstring label = widen(profile.id);
            if (!profile.type.empty()) label += L" | " + widen(profile.type);
            if (!profile.model.empty()) label += L" | " + widen(profile.model);
            if (!profile.directivity.empty()) label += L" | " + widen(profile.directivity);
            if (!profile.position.empty()) label += L" | " + widen(profile.position);
            if (profile.distanceM > 0.0f) {
                wchar_t distance[32] {};
                swprintf_s(distance, L" | %.2fm", profile.distanceM);
                label += distance;
            }
            signature += label;
            signature.push_back(L'\n');
            labels.push_back(std::move(label));
        }
        if (signature != microphoneSignature_) {
            SendMessageW(microphoneCombo_, CB_RESETCONTENT, 0, 0);
            for (const auto& label : labels)
                SendMessageW(microphoneCombo_, CB_ADDSTRING, 0,
                             reinterpret_cast<LPARAM>(label.c_str()));
            microphoneSignature_ = std::move(signature);
        }
        const size_t selected = processor_->selectedMicrophoneProfileIndex();
        SendMessageW(microphoneCombo_, CB_SETCURSEL,
                     count > 0 ? std::min(selected, count - 1) : -1, 0);
        EnableWindow(microphoneCombo_, count > 0);
    }

    void updateSliderValue(Slider& slider, int value) {
        if (slider.value == nullptr)
            return;
        wchar_t text[24] {};
        swprintf_s(text, L"%d%%", value);
        SetWindowTextW(slider.value, text);
    }

    void performParameterEdit(ParamID id, double value) {
        if (processor_ == nullptr)
            return;
        const double normalized = std::clamp(value, 0.0, 1.0);
        processor_->beginEdit(id);
        processor_->setParamNormalized(id, normalized);
        processor_->performEdit(id, normalized);
        processor_->endEdit(id);
    }

    void showPopupMenu(bool presets) {
        HMENU menu = CreatePopupMenu();
        if (menu == nullptr)
            return;
        if (presets) {
            AppendMenuW(menu, MF_STRING, kLoadPresetCommand,
                        L"Load measured tone preset...");
            AppendMenuW(menu, MF_STRING, kRestoreFactoryCommand,
                        L"Restore factory piano");
        } else {
            AppendMenuW(menu, MF_STRING, kMeasureFolderCommand,
                        L"Measure sample library...");
        }
        HWND button = presets ? presetsButton_ : measurementButton_;
        RECT bounds {};
        GetWindowRect(button, &bounds);
        const UINT command = TrackPopupMenu(
            menu, TPM_RETURNCMD | TPM_LEFTALIGN | TPM_TOPALIGN,
            bounds.left, bounds.bottom, 0, hwnd_, nullptr);
        DestroyMenu(menu);
        if (command == kLoadPresetCommand)
            loadPresetDialog();
        else if (command == kRestoreFactoryCommand)
            restoreFactoryPreset();
        else if (command == kMeasureFolderCommand)
            beginMeasurement();
    }

    static bool choosePresetInput(std::filesystem::path& path, HWND owner) {
        wchar_t fileName[32768] {};
        OPENFILENAMEW dialog {};
        dialog.lStructSize = sizeof(dialog);
        dialog.hwndOwner = owner;
        dialog.lpstrFilter = L"PURE PIANO measured tone preset (*.fmpreset)\0*.fmpreset\0\0";
        dialog.lpstrFile = fileName;
        dialog.nMaxFile = static_cast<DWORD>(std::size(fileName));
        dialog.lpstrTitle = L"Load a measured tone preset";
        dialog.Flags = OFN_EXPLORER | OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST |
                       OFN_NOCHANGEDIR | OFN_HIDEREADONLY;
        if (!GetOpenFileNameW(&dialog))
            return false;
        path = fileName;
        return true;
    }

    void loadPresetDialog() {
        std::filesystem::path path;
        if (!choosePresetInput(path, hwnd_))
            return;
        std::string error;
        if (!processor_->loadMeasuredPresetFromFile(path, &error)) {
            setStatus(L"Preset load failed; the previous tone remains active.");
            const std::wstring detail(error.begin(), error.end());
            MessageBoxW(hwnd_, detail.c_str(), L"PURE PIANO",
                        MB_OK | MB_ICONERROR);
            return;
        }
        setStatus((L"Measured tone active: " + path.filename().wstring()).c_str());
    }

    void restoreFactoryPreset() {
        processor_->restoreFactoryMeasuredPreset();
        setStatus(L"Factory measured piano restored.");
    }

    static std::wstring quoteArgument(const std::wstring& value) {
        std::wstring result = L"\"";
        for (wchar_t c : value) {
            if (c == L'\"')
                result += L'\\';
            result += c;
        }
        result += L"\"";
        return result;
    }

    static std::wstring findExecutable(const wchar_t* name) {
        std::vector<wchar_t> buffer(32768, L'\0');
        const DWORD length = SearchPathW(nullptr, name, nullptr,
            static_cast<DWORD>(buffer.size()), buffer.data(), nullptr);
        if (length == 0 || length >= buffer.size())
            return {};
        return std::wstring(buffer.data(), length);
    }

    std::filesystem::path resourcesDirectory() const {
        HMODULE module = nullptr;
        if (!GetModuleHandleExW(
                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCWSTR>(&PurePianoView::windowProc), &module))
            return {};
        std::vector<wchar_t> buffer(32768, L'\0');
        const DWORD length = GetModuleFileNameW(
            module, buffer.data(), static_cast<DWORD>(buffer.size()));
        if (length == 0 || length >= buffer.size())
            return {};
        const std::filesystem::path binary(buffer.data());
        // The VST3 module is Contents/x86_64-win/PURE PIANO.vst3.
        return binary.parent_path().parent_path() / L"Resources";
    }

    void beginMeasurement() {
        if (measurementProcess_ != nullptr) {
            setStatus(L"Measurement is already running.");
            return;
        }
        std::filesystem::path inputFolder;
        if (!measurement_ui::chooseFolder(
                inputFolder, hwnd_, lastMeasurementFolder_))
            return;
        lastMeasurementFolder_ = inputFolder;

        const auto folderSummary = measurement_ui::inspectFolder(inputFolder);
        std::filesystem::path mapping;
        if (folderSummary.rootSfzMaps.size() == 1) {
            mapping = folderSummary.rootSfzMaps.front();
        } else if (folderSummary.rootSfzMaps.size() > 1) {
            // Several root-level SFZ maps need an explicit choice. SFZ remains
            // the first filter, while the picker still permits CSV/NKA override.
            if (!measurement_ui::chooseMapping(mapping, hwnd_, inputFolder))
                return;
        }

        for (;;) {
            const auto action = measurement_ui::showPreflight(
                hwnd_, inputFolder, folderSummary, mapping);
            if (action == measurement_ui::PreflightAction::Cancel)
                return;
            if (action == measurement_ui::PreflightAction::Start)
                break;
            std::filesystem::path selectedMapping;
            if (measurement_ui::chooseMapping(
                    selectedMapping, hwnd_, inputFolder))
                mapping = std::move(selectedMapping);
        }

        std::filesystem::path output;
        if (!measurement_ui::choosePresetOutput(
                output, hwnd_, inputFolder,
                measurement_ui::suggestedPresetName(inputFolder)))
            return;
        const bool hasMapping = !mapping.empty();

        std::filesystem::path progressPath = output;
        progressPath += L".progress.json";
        DeleteFileW(progressPath.c_str());
        const auto resources = resourcesDirectory();
        const auto nativeWorker = resources / L"pure_piano_measurement_cli.exe";
        const auto script = resources / L"measurement_engine" / L"cli.py";
        const auto mappingExtension = mapping.extension();
        const bool useSfzMap = mappingExtension == L".sfz" ||
            mappingExtension == L".SFZ";
        const bool nativeMappingSupported = !hasMapping ||
            mappingExtension == L".csv" || mappingExtension == L".CSV" ||
            useSfzMap;
        const bool useNativeWorker = !resources.empty() &&
            std::filesystem::exists(nativeWorker) && nativeMappingSupported;

        std::wstring workerProgram;
        std::wstring command;
        if (useNativeWorker) {
            workerProgram = nativeWorker.wstring();
            command = quoteArgument(workerProgram);
            command += L" --input " + quoteArgument(inputFolder.wstring());
            command += L" --output " + quoteArgument(output.wstring());
            command += L" --name " + quoteArgument(output.stem().wstring());
            command += L" --progress " + quoteArgument(progressPath.wstring());
            if (hasMapping) {
                command += useSfzMap ? L" --sfz-map " : L" --mapping-csv ";
                command += quoteArgument(mapping.wstring());
            }
        } else {
            if (resources.empty() || !std::filesystem::exists(script)) {
                MessageBoxW(hwnd_,
                    L"The native measurement worker or legacy Python fallback is missing from the VST3 bundle. Reinstall the complete VST3 package.",
                    L"PURE PIANO Measurement", MB_OK | MB_ICONERROR);
                return;
            }
            std::wstring python = findExecutable(L"python.exe");
            const bool useLauncher = python.empty();
            if (useLauncher)
                python = findExecutable(L"py.exe");
            if (python.empty()) {
                MessageBoxW(hwnd_,
                    L"Python 3 is only required for SFZ/NKA mapping in this transition build. Use filename mapping or a CSV mapping, or install Python 3.8+ for the legacy map parser.",
                    L"PURE PIANO Measurement", MB_OK | MB_ICONWARNING);
                return;
            }
            workerProgram = python;
            command = quoteArgument(python);
            command += useLauncher ? L" -3 " : L" ";
            command += quoteArgument(script.wstring());
            command += L" --input-dir " + quoteArgument(inputFolder.wstring());
            command += L" --output " + quoteArgument(output.wstring());
            command += L" --name " + quoteArgument(output.stem().wstring());
            command += L" --progress-file " + quoteArgument(progressPath.wstring());
            if (hasMapping) {
                command += ((mappingExtension == L".nka" || mappingExtension == L".NKA")
                    ? L" --kontakt-map "
                    : ((mappingExtension == L".sfz" || mappingExtension == L".SFZ")
                        ? L" --sfz-map " : L" --mapping "));
                command += quoteArgument(mapping.wstring());
            }
        }

        measurementOutputPath_ = output;
        measurementLogPath_ = output.parent_path() / L"measurement-engine-vst3.log";
        SECURITY_ATTRIBUTES security {};
        security.nLength = sizeof(security);
        security.bInheritHandle = TRUE;
        HANDLE log = CreateFileW(measurementLogPath_.c_str(), GENERIC_WRITE,
            FILE_SHARE_READ, &security, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);

        STARTUPINFOW startup {};
        startup.cb = sizeof(startup);
        if (log != INVALID_HANDLE_VALUE) {
            startup.dwFlags = STARTF_USESTDHANDLES;
            startup.hStdInput = log;
            startup.hStdOutput = log;
            startup.hStdError = log;
        }

        std::vector<wchar_t> mutableCommand(command.begin(), command.end());
        mutableCommand.push_back(L'\0');

        PROCESS_INFORMATION process {};
        const BOOL created = CreateProcessW(
            workerProgram.c_str(), mutableCommand.data(), nullptr, nullptr,
            log != INVALID_HANDLE_VALUE, CREATE_NO_WINDOW, nullptr,
            resources.c_str(), &startup, &process);        if (log != INVALID_HANDLE_VALUE)
            CloseHandle(log);
        if (!created) {
            measurementProgressWindow_.close();
            setStatus(L"Could not launch the offline measurement engine.");
            return;
        }
        CloseHandle(process.hThread);
        measurementProcess_ = process.hProcess;
        measurementExitCode_ = STILL_ACTIVE;
        const std::wstring progress =
            L"Measuring library: " + inputFolder.filename().wstring();
        setStatus(progress.c_str());
        measurementProgressWindow_.show(hwnd_, progressPath, L"PURE PIANO  ·  Measurement", useNativeWorker);
    }

    void pollMeasurement() {
        if (measurementProcess_ == nullptr ||
            WaitForSingleObject(measurementProcess_, 0) != WAIT_OBJECT_0)
            return;
        GetExitCodeProcess(measurementProcess_, &measurementExitCode_);
        CloseHandle(measurementProcess_);
        measurementProcess_ = nullptr;
        if (measurementExitCode_ == 5) {
            setStatus(L"Measurement cancelled; the previous tone remains active.");
            measurementProgressWindow_.setHostResult(
                L"Measurement cancelled. The existing preset was not changed.",
                false);
            return;
        }
        if (measurementExitCode_ != 0) {
            setStatus(L"Measurement failed. Review measurement-engine-vst3.log.");
            measurementProgressWindow_.setHostResult(
                L"Audio measurement failed. Check measurement-engine-vst3.log next to the chosen preset.",
                true);
            MessageBoxW(hwnd_,
                L"Audio measurement failed. Check measurement-engine-vst3.log next to the chosen preset.",
                L"PURE PIANO Measurement", MB_OK | MB_ICONWARNING);
            return;
        }
        std::string error;
        if (!processor_->loadMeasuredPresetFromFile(measurementOutputPath_, &error)) {
            setStatus(L"Preset was generated but could not be activated.");
            const std::wstring detail(error.begin(), error.end());
            measurementProgressWindow_.setHostResult(detail, true);
            MessageBoxW(hwnd_, detail.c_str(), L"PURE PIANO Measurement",
                        MB_OK | MB_ICONERROR);
            return;
        }
        const std::wstring status = L"Measured tone active: " +
            measurementOutputPath_.filename().wstring();
        setStatus(status.c_str());
        measurementProgressWindow_.setHostResult(status, false);
    }

    void setStatus(const wchar_t* text) {
        if (statusLabel_ != nullptr)
            SetWindowTextW(statusLabel_, text);
    }

    static bool isBlackKey(int midi) {
        const int pitch = midi % 12;
        return pitch == 1 || pitch == 3 || pitch == 6 ||
               pitch == 8 || pitch == 10;
    }

    static const std::vector<int>& whiteKeyNotes() {
        static const std::vector<int> notes = [] {
            std::vector<int> result;
            for (int note = 21; note <= 108; ++note)
                if (!isBlackKey(note))
                    result.push_back(note);
            return result;
        }();
        return notes;
    }

    static const std::vector<int>& blackKeyNotes() {
        static const std::vector<int> notes = [] {
            std::vector<int> result;
            for (int note = 21; note <= 108; ++note)
                if (isBlackKey(note))
                    result.push_back(note);
            return result;
        }();
        return notes;
    }

    RECT keyboardBounds() const {
        return {kKeyboardLeft, kKeyboardTop,
                kKeyboardLeft + kKeyboardWidth,
                kKeyboardTop + kKeyboardHeight};
    }

    int noteAtPoint(int x, int y) const {
        const double whiteWidth = static_cast<double>(kKeyboardWidth) /
                                  whiteKeyNotes().size();
        const int blackWidth = std::max(7, static_cast<int>(whiteWidth * 0.62));
        const int blackHeight = 70;
        if (x < kKeyboardLeft || x >= kKeyboardLeft + kKeyboardWidth ||
            y < kKeyboardTop || y >= kKeyboardTop + kKeyboardHeight)
            return -1;
        if (y < kKeyboardTop + blackHeight) {
            for (int note : blackKeyNotes()) {
                const auto& whites = whiteKeyNotes();
                const auto next = std::lower_bound(whites.begin(), whites.end(), note);
                if (next == whites.begin())
                    continue;
                const int index = static_cast<int>(next - whites.begin()) - 1;
                const int center = kKeyboardLeft +
                    static_cast<int>(std::lround((index + 1) * whiteWidth));
                if (x >= center - blackWidth / 2 &&
                    x < center + (blackWidth + 1) / 2)
                    return note;
            }
        }
        const int index = std::clamp(
            static_cast<int>((x - kKeyboardLeft) / whiteWidth),
            0, static_cast<int>(whiteKeyNotes().size()) - 1);
        return whiteKeyNotes()[static_cast<size_t>(index)];
    }

    void drawKeyboard(HDC dc) {
        const double whiteWidth = static_cast<double>(kKeyboardWidth) /
                                  whiteKeyNotes().size();
        RECT key {};
        for (size_t i = 0; i < whiteKeyNotes().size(); ++i) {
            const int note = whiteKeyNotes()[i];
            key.left = kKeyboardLeft + static_cast<int>(std::lround(i * whiteWidth));
            key.right = kKeyboardLeft + static_cast<int>(std::lround((i + 1) * whiteWidth));
            key.top = kKeyboardTop;
            key.bottom = kKeyboardTop + kKeyboardHeight;
            HBRUSH fill = CreateSolidBrush(keyHeld_[static_cast<size_t>(note)]
                ? RGB(76, 202, 177) : RGB(239, 243, 246));
            FillRect(dc, &key, fill);
            DeleteObject(fill);
            FrameRect(dc, &key, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
        }
        const int blackWidth = std::max(7, static_cast<int>(whiteWidth * 0.62));
        for (int note : blackKeyNotes()) {
            const auto& whites = whiteKeyNotes();
            const auto next = std::lower_bound(whites.begin(), whites.end(), note);
            if (next == whites.begin())
                continue;
            const int index = static_cast<int>(next - whites.begin()) - 1;
            const int center = kKeyboardLeft +
                static_cast<int>(std::lround((index + 1) * whiteWidth));
            key.left = center - blackWidth / 2;
            key.right = key.left + blackWidth;
            key.top = kKeyboardTop;
            key.bottom = kKeyboardTop + 70;
            HBRUSH fill = CreateSolidBrush(keyHeld_[static_cast<size_t>(note)]
                ? RGB(76, 202, 177) : RGB(27, 36, 47));
            FillRect(dc, &key, fill);
            DeleteObject(fill);
            FrameRect(dc, &key, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
        }
        SetTextColor(dc, RGB(150, 164, 178));
        SetBkMode(dc, TRANSPARENT);
        RECT caption {kKeyboardLeft, kKeyboardTop - 23,
                      kKeyboardLeft + kKeyboardWidth, kKeyboardTop - 3};
        DrawTextW(dc, L"88-KEY PLAYING SURFACE  |  CLICK OR DRAG TO PLAY",
                  -1, &caption, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    }

    void switchMouseNote(int note) {
        if (note == mouseNote_)
            return;
        if (mouseNote_ >= 0) {
            processor_->postUiNoteOff(mouseNote_);
            keyHeld_[static_cast<size_t>(mouseNote_)] = false;
        }
        mouseNote_ = note;
        if (mouseNote_ >= 0) {
            keyHeld_[static_cast<size_t>(mouseNote_)] = true;
            processor_->postUiNoteOn(mouseNote_, 92);
        }
        if (hwnd_ != nullptr) {
            RECT bounds = keyboardBounds();
            InvalidateRect(hwnd_, &bounds, FALSE);
        }
    }

    void releaseKeyboardNotes() {
        if (mouseNote_ >= 0) {
            processor_->postUiNoteOff(mouseNote_);
            keyHeld_[static_cast<size_t>(mouseNote_)] = false;
            mouseNote_ = -1;
        }
        if (hwnd_ != nullptr) {
            RECT bounds = keyboardBounds();
            InvalidateRect(hwnd_, &bounds, FALSE);
        }
    }

    LRESULT handleMessage(UINT message, WPARAM wParam, LPARAM lParam) {
        switch (message) {
            case WM_ERASEBKGND:
                return 1;
            case WM_CTLCOLORSTATIC: {
                HDC dc = reinterpret_cast<HDC>(wParam);
                const HWND control = reinterpret_cast<HWND>(lParam);
                SetBkMode(dc, TRANSPARENT);
                SetTextColor(dc, control == statusLabel_
                    ? RGB(151, 218, 202) : RGB(198, 211, 224));
                return reinterpret_cast<LRESULT>(GetStockObject(NULL_BRUSH));
            }
            case WM_DRAWITEM: {
                auto* item = reinterpret_cast<DRAWITEMSTRUCT*>(lParam);
                if (item == nullptr ||
                    (item->CtlID != kPresetsButton &&
                     item->CtlID != kMeasurementButton))
                    break;
                const bool primary = item->CtlID == kMeasurementButton;
                const bool pressed = (item->itemState & ODS_SELECTED) != 0;
                const bool disabled = (item->itemState & ODS_DISABLED) != 0;
                const COLORREF fill = disabled ? RGB(31, 39, 49)
                    : (primary
                        ? (pressed ? RGB(48, 135, 128) : RGB(55, 157, 145))
                        : (pressed ? RGB(42, 61, 78) : RGB(31, 46, 62)));
                const COLORREF outline = primary
                    ? RGB(105, 220, 194) : RGB(67, 91, 112);
                HBRUSH brush = CreateSolidBrush(fill);
                HPEN pen = CreatePen(PS_SOLID, 1, outline);
                HGDIOBJ oldBrush = SelectObject(item->hDC, brush);
                HGDIOBJ oldPen = SelectObject(item->hDC, pen);
                RoundRect(item->hDC, item->rcItem.left, item->rcItem.top,
                    item->rcItem.right, item->rcItem.bottom, 9, 9);
                SelectObject(item->hDC, oldBrush);
                SelectObject(item->hDC, oldPen);
                DeleteObject(brush);
                DeleteObject(pen);

                wchar_t caption[96] {};
                GetWindowTextW(item->hwndItem, caption,
                               static_cast<int>(std::size(caption)));
                SetBkMode(item->hDC, TRANSPARENT);
                SetTextColor(item->hDC, disabled
                    ? RGB(120, 132, 145) : RGB(241, 247, 250));
                RECT text = item->rcItem;
                InflateRect(&text, -7, 0);
                DrawTextW(item->hDC, caption, -1, &text,
                    DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
                if ((item->itemState & ODS_FOCUS) != 0)
                    DrawFocusRect(item->hDC, &text);
                return TRUE;
            }
            case WM_PAINT: {
                PAINTSTRUCT paint {};
                HDC dc = BeginPaint(hwnd_, &paint);
                RECT client {};
                GetClientRect(hwnd_, &client);
                HBRUSH background = CreateSolidBrush(RGB(13, 19, 29));
                FillRect(dc, &client, background);
                RECT header {0, 0, kEditorWidth, 60};
                HBRUSH headerBrush = CreateSolidBrush(RGB(21, 30, 43));
                FillRect(dc, &header, headerBrush);

                HBRUSH accent = CreateSolidBrush(RGB(76, 202, 177));
                RECT accentLine {0, 0, kEditorWidth, 4};
                FillRect(dc, &accentLine, accent);

                HBRUSH card = CreateSolidBrush(RGB(21, 31, 44));
                HPEN border = CreatePen(PS_SOLID, 1, RGB(48, 66, 84));
                HGDIOBJ oldBrush = SelectObject(dc, card);
                HGDIOBJ oldPen = SelectObject(dc, border);
                RoundRect(dc, 16, 64, 804, 132, 12, 12);
                RoundRect(dc, 16, 138, 400, 438, 10, 10);
                RoundRect(dc, 406, 138, 804, 438, 10, 10);
                RoundRect(dc, 16, 444, 804, 584, 10, 10);
                SelectObject(dc, oldBrush);
                SelectObject(dc, oldPen);

                SetBkMode(dc, TRANSPARENT);
                SetTextColor(dc, RGB(242, 246, 250));
                HGDIOBJ oldFont = titleFont_ != nullptr
                    ? SelectObject(dc, titleFont_) : nullptr;
                RECT title {28, 70, 280, 104};
                DrawTextW(dc, L"PURE PIANO", -1, &title,
                          DT_LEFT | DT_VCENTER | DT_SINGLELINE);
                if (oldFont != nullptr)
                    SelectObject(dc, oldFont);
                SetTextColor(dc, RGB(145, 173, 190));
                RECT subtitle {29, 106, 780, 127};
                DrawTextW(dc, L"MEASURED ACOUSTIC MODEL  ·  128-VOICE ENGINE",
                          -1, &subtitle, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

                DeleteObject(border);
                DeleteObject(card);
                DeleteObject(accent);
                DeleteObject(headerBrush);
                DeleteObject(background);
                drawKeyboard(dc);
                EndPaint(hwnd_, &paint);
                return 0;
            }
            case WM_HSCROLL: {
                HWND track = reinterpret_cast<HWND>(lParam);
                if (track != nullptr) {
                    const int id = GetDlgCtrlID(track);
                    const int value = static_cast<int>(
                        SendMessageW(track, TBM_GETPOS, 0, 0));
                    for (auto& slider : sliders_) {
                        if (slider.track != track)
                            continue;
                        updateSliderValue(slider, value);
                        performParameterEdit(slider.parameter, value / 100.0);
                        return 0;
                    }
                }
                return 0;
            }
            case WM_COMMAND: {
                const int id = LOWORD(wParam);
                if (id == kPresetsButton) {
                    showPopupMenu(true);
                } else if (id == kMeasurementButton) {
                    showPopupMenu(false);
                } else if (id == kSoftButton && HIWORD(wParam) == BN_CLICKED) {
                    const bool checked = SendMessageW(
                        softButton_, BM_GETCHECK, 0, 0) == BST_CHECKED;
                    performParameterEdit(kSoftPedalId, checked ? 1.0 : 0.0);
                } else if (id == kMicrophoneCombo &&
                           HIWORD(wParam) == CBN_SELCHANGE) {
                    const LRESULT selected = SendMessageW(microphoneCombo_, CB_GETCURSEL, 0, 0);
                    const size_t count = processor_ != nullptr
                        ? processor_->microphoneProfileCount() : 0;
                    if (selected >= 0 && count > 1)
                        performParameterEdit(kMicrophoneId,
                            double(selected) / double(count - 1));
                    return 0;
                }
                return 0;
            }
            case WM_LBUTTONDOWN: {
                SetFocus(hwnd_);
                SetCapture(hwnd_);
                switchMouseNote(noteAtPoint(GET_X_LPARAM(lParam),
                                            GET_Y_LPARAM(lParam)));
                return 0;
            }
            case WM_MOUSEMOVE:
                if (GetCapture() == hwnd_ &&
                    (wParam & MK_LBUTTON) != 0) {
                    switchMouseNote(noteAtPoint(GET_X_LPARAM(lParam),
                                                GET_Y_LPARAM(lParam)));
                    return 0;
                }
                break;
            case WM_LBUTTONUP:
                if (GetCapture() == hwnd_) {
                    releaseKeyboardNotes();
                    ReleaseCapture();
                    return 0;
                }
                break;
            case WM_CAPTURECHANGED:
                releaseKeyboardNotes();
                return 0;
            case WM_TIMER:
                if (wParam == kEditorTimer) {
                    syncParameters();
                    pollMeasurement();
                    return 0;
                }
                break;
            case WM_SETFOCUS:
                return 0;
            case WM_KILLFOCUS:
                releaseKeyboardNotes();
                return 0;
            case WM_NCDESTROY: {
                const HWND destroyed = hwnd_;
                SetWindowLongPtrW(destroyed, GWLP_USERDATA, 0);
                hwnd_ = nullptr;
                return DefWindowProcW(destroyed, message, wParam, lParam);
            }
        }
        return DefWindowProcW(hwnd_, message, wParam, lParam);
    }

    PurePiano* processor_ = nullptr;
    IPlugFrame* frame_ = nullptr;
    HWND hwnd_ = nullptr;
    HWND presetsButton_ = nullptr;
    HWND measurementButton_ = nullptr;
    HWND hostLabel_ = nullptr;
    HWND statusLabel_ = nullptr;
    HWND softButton_ = nullptr;
    HWND microphoneCombo_ = nullptr;
    std::wstring microphoneSignature_;
    HFONT font_ = nullptr;
    HFONT titleFont_ = nullptr;
    std::array<Slider, 7> sliders_ {};
    ViewRect rect_ {};
    std::array<bool, 128> keyHeld_ {};
    int mouseNote_ = -1;
    HANDLE measurementProcess_ = nullptr;
    DWORD measurementExitCode_ = STILL_ACTIVE;
    std::filesystem::path measurementOutputPath_;
    std::filesystem::path measurementLogPath_;
    measurement_ui::ProgressWindow measurementProgressWindow_;
    std::filesystem::path lastMeasurementFolder_;
};

// The combined VST3 controller and processor share this embedded editor view.
IPlugView* PLUGIN_API PurePiano::createView(FIDString name) {
    if (name == nullptr || std::strcmp(name, ViewType::kEditor) != 0)
        return nullptr;
    return new PurePianoView(this);
}


} // namespace
} // namespace Vst
} // namespace Steinberg

using namespace Steinberg;
using namespace Steinberg::Vst;

BEGIN_FACTORY_DEF("PURE PIANO", "https://github.com/yayulabuki-png/op1", "")

DEF_CLASS2(INLINE_UID(0x4B10A1F2, 0x7D21476A, 0xA4C5214B, 0x8E6F3D90),
           PClassInfo::kManyInstances,
           kVstAudioEffectClass,
           "PURE PIANO",
           0,
           "Instrument|Synth",
           "1.0.0",
           kVstVersionString,
           PurePiano::createInstance)

END_FACTORY
