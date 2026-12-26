// Native Windows standalone piano with WinMM MIDI and selectable Windows audio APIs.
#include <windows.h>
#include <windowsx.h>
#include <commdlg.h>
#include <shlobj.h>
#include <objbase.h>
#include <mmsystem.h>
#include <commctrl.h>
#include <avrt.h>
#include <portaudio.h>
#if defined(PA_USE_WASAPI)
#include <pa_win_wasapi.h>
#endif
#if defined(PA_USE_ASIO)
#include <pa_asio.h>
#endif

#include "src/engine/Piano.h"
#include "src/dsp/Effects.h"
#include "src/ui/MeasurementPicker.h"
#include "src/ui/MeasurementProgressWindow.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cwchar>
#include <cstdint>
#include <memory>
#include <iterator>
#include <fstream>
#include <filesystem>
#include <mutex>
#include <sstream>
#include <limits>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace fmvst;

constexpr wchar_t kWindowClass[] = L"PurePianoStandaloneWindow";
constexpr wchar_t kWindowTitle[] = L"PURE PIANO";


constexpr int kDefaultAudioRate = 48000;
constexpr int kDefaultWinMmFrames = 256;
constexpr int kDefaultAsioFrames = 128;
constexpr int kDefaultWasapiRate = 96000;
constexpr int kDefaultWasapiFrames = 128;
// A normal PortAudio callback (up to 2048 frames) is one render/worker
// dispatch. Voices still run in fixed 32-frame DSP kernels internally.
constexpr int kRenderDispatchFrames = 2048;
constexpr int kMaximumAudioFrames = 8192;
constexpr int kMaximumPortAudioFrames = 65536;
constexpr int kAudioBufferCount = 2;
constexpr int kAudioApiComboId = 2112;
constexpr int kAudioDeviceComboId = 2103;
constexpr int kSampleRateComboId = 2104;
constexpr int kBufferSizeComboId = 2105;
constexpr int kRefreshAudioButtonId = 2110;
constexpr int kMicrophoneComboId = 2117;
constexpr int kMicrophoneBlendLabelId = 2114;
constexpr int kMicrophoneBlendTrackId = 2115;
constexpr int kMicrophoneProfileLabelId = 2116;
constexpr int kVoiceCount = 128;
constexpr UINT kMenuMeasureFolder = 41001;
constexpr UINT kMenuLoadPreset = 41002;
constexpr UINT kMenuFactoryPreset = 41003;
constexpr UINT kMeasurementCompleteMessage = WM_APP + 12;

enum ParameterId {
    kBrightness = 1,
    kWarmth,
    kResonance,
    kRoom,
    kOutput,
    kMicrophoneProfile,
    kMicrophoneBlend
};

enum CommandType {
    kNoteOn = 1,
    kNoteOff,
    kControlChange,
    kSetParameter
};

struct Command {
    int type = 0;
    int channel = 0;
    int data1 = 0;
    int data2 = 0;
    float value = 0.0f;
};

class CommandQueue {
public:
    CommandQueue() { InitializeCriticalSection(&lock); }
    ~CommandQueue() { DeleteCriticalSection(&lock); }

    CommandQueue(const CommandQueue&) = delete;
    CommandQueue& operator=(const CommandQueue&) = delete;

    void push(const Command& command) {
        EnterCriticalSection(&lock);
        const size_t next = (writeIndex + 1) % commands.size();
        if (next == readIndex) {
            // Dropping an old note-off can leave a voice held forever.
            // Signal a panic reset so the audio consumer releases all voices
            // and discards the ambiguous backlog on its next render block.
            overflowPending.store(true, std::memory_order_release);
            readIndex = (readIndex + 1) % commands.size();
            pendingCount.fetch_sub(1, std::memory_order_relaxed);
        }
        commands[writeIndex] = command;
        writeIndex = next;
        pendingCount.fetch_add(1, std::memory_order_release);
        LeaveCriticalSection(&lock);
    }

    bool hasPending() const {
        return pendingCount.load(std::memory_order_acquire) != 0 ||
               overflowPending.load(std::memory_order_acquire);
    }

    bool consumeOverflow() {
        if (!overflowPending.exchange(false, std::memory_order_acq_rel))
            return false;
        if (!TryEnterCriticalSection(&lock)) {
            overflowPending.store(true, std::memory_order_release);
            return true;
        }
        readIndex = writeIndex;
        pendingCount.store(0, std::memory_order_release);
        LeaveCriticalSection(&lock);
        return true;
    }

    size_t popBatch(Command* destination, size_t capacity) {
        if (destination == nullptr || capacity == 0 ||
            !TryEnterCriticalSection(&lock))
            return 0;
        size_t count = 0;
        while (readIndex != writeIndex && count < capacity) {
            destination[count++] = commands[readIndex];
            readIndex = (readIndex + 1) % commands.size();
        }
        if (count > 0)
            pendingCount.fetch_sub(count, std::memory_order_release);
        LeaveCriticalSection(&lock);
        return count;
    }

    bool pop(Command& command) {
        // Single-item helper for tests and diagnostics. The renderer uses
        // popBatch() so a MIDI burst requires only one lock acquisition.
        if (!TryEnterCriticalSection(&lock))
            return false;
        if (readIndex == writeIndex) {
            LeaveCriticalSection(&lock);
            return false;
        }
        command = commands[readIndex];
        readIndex = (readIndex + 1) % commands.size();
        pendingCount.fetch_sub(1, std::memory_order_release);
        LeaveCriticalSection(&lock);
        return true;
    }

private:
    CRITICAL_SECTION lock {};
    std::array<Command, 512> commands {};
    std::atomic<size_t> pendingCount {0};
    std::atomic<bool> overflowPending {false};
    size_t readIndex = 0;
    size_t writeIndex = 0;
};

class PianoRenderer {
public:
    explicit PianoRenderer(CommandQueue& queue) : commandQueue(queue) {}

    ~PianoRenderer() {
        stopRenderWorkers();
    }

    void prepare(double sampleRate) {
        rate = sampleRate;
        for (auto& voice : voices)
            voice.prepare(rate);
        for (auto& channelEvents : pedalEventVoices)
            for (auto& eventVoice : channelEvents)
                eventVoice.prepare(rate);
        microphoneMixer.prepare(rate, 1.0);
        strings.prepare(rate, 1.7);
        reverb.prepare(rate, 2.4, 4200.0);
        sustain.fill(0.f);
        softPedal.fill(0.0f);
        sampleStartModulation.fill(0.0f);
        sostenuto.fill(false);
        preparedPresetGeneration = PianoModel::presetGeneration();
        configureMicrophoneProfile();
        startRenderWorkers();
    }

    void setMicrophoneProfileIndex(size_t index) noexcept {
        selectedMicrophoneProfile.store(index, std::memory_order_relaxed);
    }

    void setMicrophoneBlend(float amount) noexcept {
        microphoneBlend.store(std::clamp(amount, 0.0f, 1.0f),
                              std::memory_order_relaxed);
    }

    size_t microphoneProfileCount() const noexcept {
        return PianoModel::microphoneCount();
    }

    size_t selectedMicrophoneProfileIndex() const noexcept {
        return selectedMicrophoneProfile.load(std::memory_order_relaxed);
    }

    bool microphoneProfileInfo(size_t index,
                               AcousticMicrophoneProfile& profile) const {
        return PianoModel::microphoneProfile(index, profile);
    }

    // The main audio callback is one render lane. Up to fifteen persistent
    // workers add more lanes on multi-core CPUs; no thread is created from
    // the real-time callback.
    int renderWorkerCountForTesting() const noexcept {
        return renderWorkerCount;
    }

    int activeVoiceCountForTesting() const noexcept {
        int active = 0;
        for (const auto& voice : voices)
            active += voice.active ? 1 : 0;
        return active;
    }

    uint64_t parallelBlocksForTesting() const noexcept {
        return parallelRenderBlocks.load(std::memory_order_relaxed);
    }

    uint64_t lastDispatchNanosecondsForTesting() const noexcept {
        return lastDispatchNanoseconds.load(std::memory_order_relaxed);
    }

    uint64_t lastEffectsNanosecondsForTesting() const noexcept {
        return lastEffectsNanoseconds.load(std::memory_order_relaxed);
    }

    uint64_t laneNanosecondsForTesting(int lane) const noexcept {
        if (lane < 0 || lane >= renderWorkerCount)
            return 0;
        return renderLanes[static_cast<size_t>(lane)].lastRenderNanoseconds.load(
            std::memory_order_relaxed);
    }

    int laneVoiceJobsForTesting(int lane) const noexcept {
        if (lane < 0 || lane >= renderWorkerCount)
            return 0;
        return renderLanes[static_cast<size_t>(lane)].processedVoiceJobs;
    }

    void setParallelRenderingForTesting(bool enabled) noexcept {
        parallelRenderingEnabled = enabled;
    }

    void setRenderWorkerCountForTesting(int workers) noexcept {
        renderWorkerCountOverrideForTesting =
            std::clamp(workers, 1, kMaxRenderWorkers);
    }

    void setProfilingEnabledForTesting(bool enabled) noexcept {
        profilingEnabled = enabled;
    }

    void renderPcm16(short* output, int frameCount) {
        if (output == nullptr || frameCount <= 0)
            return;

        int offset = 0;
        while (offset < frameCount) {
            // Dispatch once for the full application callback whenever it is
            // <= 2048 frames. Each voice retains its 32-frame DSP kernels.
            const int count = std::min(kRenderDispatchFrames, frameCount - offset);
            applyQueuedCommands();
            const uint64_t currentPresetGeneration = PianoModel::presetGeneration();
            const size_t requestedMicrophone =
                selectedMicrophoneProfile.load(std::memory_order_relaxed);
            const float requestedBlend = microphoneBlend.load(std::memory_order_relaxed);
            if (currentPresetGeneration != preparedPresetGeneration ||
                requestedMicrophone != preparedMicrophoneProfile) {
                configureMicrophoneProfile();
                preparedPresetGeneration = currentPresetGeneration;
            } else if (std::fabs(requestedBlend - preparedMicrophoneBlend) > 1.0e-5f) {
                microphoneMixer.setBlend(requestedBlend);
                preparedMicrophoneBlend = requestedBlend;
            }

            float left[kRenderDispatchFrames] {};
            float right[kRenderDispatchFrames] {};
            renderVoices(count, left, right);

            // Profile only the stateful post-voice DSP in the test report.
            const auto effectsStart = profilingEnabled
                ? std::chrono::steady_clock::now()
                : std::chrono::steady_clock::time_point{};
            // MIDI and pedal commands are consumed once at this callback
            // boundary. The voice/pedal state is therefore stable throughout
            // the following effect chunks: calculate damper targets only once.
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

            // Stateful sympathetic/reverb processing remains serialized and
            // is advanced in the original 32-frame DSP-sized segments.
            int effectOffset = 0;
            while (effectOffset < count) {
                const int effectFrames = std::min(kChunk, count - effectOffset);
                strings.process(tone.resonance * 3.6f,
                                left + effectOffset, right + effectOffset,
                                effectFrames);
                for (auto& channelEvents : pedalEventVoices)
                    for (auto& eventVoice : channelEvents)
                        if (eventVoice.active())
                            eventVoice.render(
                                left + effectOffset, right + effectOffset, effectFrames);
                for (int i = 0; i < effectFrames; ++i) {
                    const int frame = effectOffset + i;
                    const float send =
                        (left[frame] + right[frame]) * 0.5f * tone.space * 0.90f;
                    reverb.process(send, left[frame], right[frame]);
                }
                microphoneMixer.process(
                    left + effectOffset, right + effectOffset, effectFrames);
                for (int i = 0; i < effectFrames; ++i) {
                    const int frame = effectOffset + i;
                    const float l = std::clamp(
                        left[frame] * outputGain, -1.0f, 1.0f);
                    const float r = std::clamp(
                        right[frame] * outputGain, -1.0f, 1.0f);
                    const int outputFrame = offset + frame;
                    output[outputFrame * 2] = static_cast<short>(l * 32767.0f);
                    output[outputFrame * 2 + 1] = static_cast<short>(r * 32767.0f);
                }
                effectOffset += effectFrames;
            }
            if (profilingEnabled) {
                lastEffectsNanoseconds.store(
                    static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now() - effectsStart).count()),
                    std::memory_order_relaxed);
            }

            offset += count;
        }
    }

private:
    static constexpr int kMaxRenderWorkers = 16;
    static constexpr int kParallelVoiceThreshold = 24;
    static constexpr int kParallelFrameThreshold = 128;
    static constexpr int kVoicesPerRenderLane = 8;
    static constexpr int kVoiceClaimBatch = 8;

    struct RenderLane {
        std::array<float, kRenderDispatchFrames> left {};
        std::array<float, kRenderDispatchFrames> right {};
        HANDLE workEvent = nullptr;
        HANDLE doneEvent = nullptr;
        std::thread thread;
        std::atomic<uint64_t> lastRenderNanoseconds {0};
        int frameCount = 0;
        int activeVoiceCount = 0;
        int processedVoiceJobs = 0;
    };

    void startRenderWorkers() {
        if (renderWorkerCount > 1 || !parallelRenderingEnabled)
            return;

        const unsigned int detected = std::thread::hardware_concurrency();
        const int requestedWorkers = renderWorkerCountOverrideForTesting > 0
            ? renderWorkerCountOverrideForTesting
            : static_cast<int>(detected == 0 ? 1u : detected);
        const int targetWorkers = std::clamp(
            requestedWorkers, 1, kMaxRenderWorkers);
        if (targetWorkers <= 1)
            return;

        stopRenderWorkersFlag.store(false, std::memory_order_release);
        int createdLanes = 1; // The audio callback itself is lane zero.
        for (int laneIndex = 1; laneIndex < targetWorkers; ++laneIndex) {
            auto& lane = renderLanes[static_cast<size_t>(laneIndex)];
            lane.workEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            lane.doneEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (lane.workEvent == nullptr || lane.doneEvent == nullptr) {
                if (lane.workEvent != nullptr) {
                    CloseHandle(lane.workEvent);
                    lane.workEvent = nullptr;
                }
                if (lane.doneEvent != nullptr) {
                    CloseHandle(lane.doneEvent);
                    lane.doneEvent = nullptr;
                }
                break;
            }

            try {
                lane.thread = std::thread([this, laneIndex] {
                    renderWorkerLoop(laneIndex);
                });
            } catch (...) {
                CloseHandle(lane.workEvent);
                CloseHandle(lane.doneEvent);
                lane.workEvent = nullptr;
                lane.doneEvent = nullptr;
                break;
            }
            ++createdLanes;
        }
        renderWorkerCount = createdLanes;
    }

    void stopRenderWorkers() noexcept {
        stopRenderWorkersFlag.store(true, std::memory_order_release);
        for (int laneIndex = 1; laneIndex < renderWorkerCount; ++laneIndex) {
            auto& lane = renderLanes[static_cast<size_t>(laneIndex)];
            if (lane.workEvent != nullptr)
                SetEvent(lane.workEvent);
        }
        for (int laneIndex = 1; laneIndex < renderWorkerCount; ++laneIndex) {
            auto& lane = renderLanes[static_cast<size_t>(laneIndex)];
            if (lane.thread.joinable())
                lane.thread.join();
        }
        for (int laneIndex = 1; laneIndex < kMaxRenderWorkers; ++laneIndex) {
            auto& lane = renderLanes[static_cast<size_t>(laneIndex)];
            if (lane.workEvent != nullptr) {
                CloseHandle(lane.workEvent);
                lane.workEvent = nullptr;
            }
            if (lane.doneEvent != nullptr) {
                CloseHandle(lane.doneEvent);
                lane.doneEvent = nullptr;
            }
        }
        renderWorkerCount = 1;
        stopRenderWorkersFlag.store(false, std::memory_order_release);
    }

    void renderWorkerLoop(int laneIndex) noexcept {
        auto& lane = renderLanes[static_cast<size_t>(laneIndex)];
        DWORD taskIndex = 0;
        HANDLE mmcssHandle = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIndex);
        if (mmcssHandle != nullptr) {
            AvSetMmThreadPriority(mmcssHandle, AVRT_PRIORITY_HIGH);
        } else {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
        }

        for (;;) {
            const DWORD waitResult = WaitForSingleObject(lane.workEvent, INFINITE);
            if (waitResult != WAIT_OBJECT_0 ||
                stopRenderWorkersFlag.load(std::memory_order_acquire))
                break;

            const auto renderStart = profilingEnabled
                ? std::chrono::steady_clock::now()
                : std::chrono::steady_clock::time_point{};
            renderVoiceJobs(lane.frameCount, lane.activeVoiceCount,
                            lane.left.data(), lane.right.data(),
                            lane.processedVoiceJobs);
            if (profilingEnabled) {
                lane.lastRenderNanoseconds.store(
                    static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now() - renderStart).count()),
                    std::memory_order_relaxed);
            }
            SetEvent(lane.doneEvent);
        }

        if (mmcssHandle != nullptr)
            AvRevertMmThreadCharacteristics(mmcssHandle);
    }

    void renderVoiceJobRange(int firstJob, int lastJob, int frames,
                             float* mixLeft, float* mixRight,
                             int& processedVoiceJobs) noexcept {
        for (int job = firstJob; job < lastJob; ++job) {
            const int voiceIndex = activeVoiceIndices[static_cast<size_t>(job)];
            ++processedVoiceJobs;
            auto& voice = voices[static_cast<size_t>(voiceIndex)];
            for (int blockOffset = 0; blockOffset < frames; blockOffset += kChunk) {
                const int blockFrames = std::min(kChunk, frames - blockOffset);
                float voiceLeft[kChunk] {};
                float voiceRight[kChunk] {};
                voice.render(voiceLeft, voiceRight, blockFrames);
                for (int frame = 0; frame < blockFrames; ++frame) {
                    const int destination = blockOffset + frame;
                    mixLeft[destination] += voiceLeft[frame] * 0.20f;
                    mixRight[destination] += voiceRight[frame] * 0.20f;
                }
                if (!voice.active)
                    break;
            }
        }
    }

    void renderVoiceJobsClaimRemaining(
        int frames, int activeVoiceCount,
        float* mixLeft, float* mixRight,
        int& processedVoiceJobs) noexcept {
        for (;;) {
            // Claim eight adjacent active slots per atomic operation. The
            // sixteen-way pitch interleave keeps each batch frequency-balanced.
            const int firstJob =
                nextVoiceIndex.fetch_add(kVoiceClaimBatch, std::memory_order_relaxed);
            if (firstJob >= activeVoiceCount)
                break;
            const int lastJob = std::min(firstJob + kVoiceClaimBatch,
                                         activeVoiceCount);
            renderVoiceJobRange(firstJob, lastJob, frames, mixLeft, mixRight,
                                processedVoiceJobs);
        }
    }

    // Dynamic batched voice claiming balances notes with different oscillator
    // counts and decay states. Only active slots enter the job list, and each
    // lane writes to its own preallocated mix buffer.
    void renderVoiceJobs(int frames, int activeVoiceCount,
                         float* mixLeft, float* mixRight,
                         int& processedVoiceJobs) noexcept {
        std::fill_n(mixLeft, frames, 0.0f);
        std::fill_n(mixRight, frames, 0.0f);
        processedVoiceJobs = 0;
        renderVoiceJobsClaimRemaining(frames, activeVoiceCount,
                                      mixLeft, mixRight, processedVoiceJobs);
    }

    void renderVoiceJobsSerial(int frames, int activeVoiceCount,
                               float* mixLeft, float* mixRight,
                               int& processedVoiceJobs) noexcept {
        std::fill_n(mixLeft, frames, 0.0f);
        std::fill_n(mixRight, frames, 0.0f);
        processedVoiceJobs = 0;
        renderVoiceJobRange(0, activeVoiceCount, frames, mixLeft, mixRight,
                            processedVoiceJobs);
    }

    void renderVoices(int frames, float* mixLeft, float* mixRight) noexcept {
        const auto dispatchStart = profilingEnabled
            ? std::chrono::steady_clock::now()
            : std::chrono::steady_clock::time_point{};
        // First compact active slots in their natural order, then interleave
        // sixteen pitch-spread groups. Contiguous dynamic claims now contain
        // voices across the keyboard instead of loading one lane with only
        // the lowest, most oscillator-dense notes.
        int activeVoices = 0;
        for (int voiceIndex = 0; voiceIndex < kVoiceCount; ++voiceIndex) {
            if (voices[static_cast<size_t>(voiceIndex)].active)
                activeVoiceIndicesScratch[static_cast<size_t>(activeVoices++)] =
                    voiceIndex;
        }
        int orderedVoiceCount = 0;
        for (int group = 0; group < kMaxRenderWorkers; ++group) {
            for (int job = group; job < activeVoices; job += kMaxRenderWorkers) {
                activeVoiceIndices[static_cast<size_t>(orderedVoiceCount++)] =
                    activeVoiceIndicesScratch[static_cast<size_t>(job)];
            }
        }

        // At high polyphony, reduce repeated scalar sin/cos refresh work.
        // Gliding voices automatically return to 32-sample refreshes inside
        // PianoVoice::render, independent of this steady-state setting.
        const int voiceRefreshPeriod = activeVoices >= 64 ? 128 : 96;
        for (int job = 0; job < activeVoices; ++job) {
            voices[static_cast<size_t>(
                activeVoiceIndices[static_cast<size_t>(job)])]
                .setRealtimeOscillatorRefreshPeriod(voiceRefreshPeriod);
        }

        int laneCount = 1;
        if (parallelRenderingEnabled && renderWorkerCount > 1 &&
            activeVoices >= kParallelVoiceThreshold &&
            frames >= kParallelFrameThreshold) {
            const int usefulLanes =
                std::max(2, (activeVoices + kVoicesPerRenderLane - 1) /
                                kVoicesPerRenderLane);
            laneCount = std::min(renderWorkerCount, usefulLanes);
        }

        for (int laneIndex = 0; laneIndex < laneCount; ++laneIndex) {
            auto& lane = renderLanes[static_cast<size_t>(laneIndex)];
            lane.frameCount = frames;
            lane.activeVoiceCount = activeVoices;
            lane.processedVoiceJobs = 0;
        }

        auto& mainLane = renderLanes[0];
        const auto mainLaneStart = profilingEnabled
            ? std::chrono::steady_clock::now()
            : std::chrono::steady_clock::time_point{};
        if (laneCount > 1) {
            // Reserve a fixed, equal share for the real-time callback. Publish
            // the remaining range and wake workers before rendering that share,
            // so worker startup overlaps the callback's own DSP work.
            const int mainQuota =
                (activeVoices + laneCount - 1) / laneCount;
            std::fill_n(mainLane.left.data(), frames, 0.0f);
            std::fill_n(mainLane.right.data(), frames, 0.0f);
            mainLane.processedVoiceJobs = 0;
            nextVoiceIndex.store(mainQuota, std::memory_order_relaxed);
            for (int laneIndex = 1; laneIndex < laneCount; ++laneIndex)
                SetEvent(renderLanes[static_cast<size_t>(laneIndex)].workEvent);

            // Keep the callback's workload bounded; worker lanes dynamically
            // share the remaining jobs without letting the callback steal them.
            renderVoiceJobRange(0, mainQuota, frames,
                                mainLane.left.data(), mainLane.right.data(),
                                mainLane.processedVoiceJobs);
        } else {
            // Serial fallback avoids atomic job claims altogether.
            renderVoiceJobsSerial(frames, activeVoices,
                                  mainLane.left.data(), mainLane.right.data(),
                                  mainLane.processedVoiceJobs);
        }
        if (profilingEnabled) {
            mainLane.lastRenderNanoseconds.store(
                static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - mainLaneStart).count()),
                std::memory_order_relaxed);
        }

        if (laneCount > 1) {
            HANDLE completedEvents[kMaxRenderWorkers - 1] {};
            for (int laneIndex = 1; laneIndex < laneCount; ++laneIndex)
                completedEvents[laneIndex - 1] =
                    renderLanes[static_cast<size_t>(laneIndex)].doneEvent;

            const DWORD waitResult = WaitForMultipleObjects(
                static_cast<DWORD>(laneCount - 1), completedEvents, TRUE, INFINITE);
            if (waitResult != WAIT_OBJECT_0) {
                // Keep the output buffer safe even if the aggregate wait API
                // reports an unusual status: wait on each dispatched lane.
                for (int laneIndex = 1; laneIndex < laneCount; ++laneIndex)
                    WaitForSingleObject(completedEvents[laneIndex - 1], INFINITE);
            }
            parallelRenderBlocks.fetch_add(1, std::memory_order_relaxed);
        }

        for (int frame = 0; frame < frames; ++frame) {
            float left = 0.0f;
            float right = 0.0f;
            for (int laneIndex = 0; laneIndex < laneCount; ++laneIndex) {
                const auto& lane = renderLanes[static_cast<size_t>(laneIndex)];
                left += lane.left[static_cast<size_t>(frame)];
                right += lane.right[static_cast<size_t>(frame)];
            }
            mixLeft[frame] = left;
            mixRight[frame] = right;
        }
        if (profilingEnabled) {
            lastDispatchNanoseconds.store(
                static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - dispatchStart).count()),
                std::memory_order_relaxed);
        }
    }

    void applyQueuedCommands() {
        // Most render chunks have no MIDI/UI traffic. A cheap atomic check
        // avoids taking even a non-blocking critical-section lock in that case.
        if (!commandQueue.hasPending())
            return;
        if (commandQueue.consumeOverflow()) {
            // The bounded queue overflowed, so an arbitrary note-on/off
            // sequence may have been lost. Release every voice and clear
            // pedal state rather than risk a permanently stuck note.
            sustain.fill(0.0f);
            softPedal.fill(0.0f);
            for (auto& voice : voices) {
                if (voice.active) {
                    voice.setSustainAmount(0.0f);
                    voice.release();
                }
            }
            return;
        }

        const size_t commandCount = commandQueue.popBatch(
            commandBatch.data(), commandBatch.size());
        for (size_t i = 0; i < commandCount; ++i) {
            const Command& command = commandBatch[i];
            if (command.type == kNoteOn) {
                noteOn(command.channel, command.data1, command.data2);
            } else if (command.type == kNoteOff) {
                noteOff(command.channel, command.data1);
            } else if (command.type == kControlChange) {
                controlChange(command.channel, command.data1, command.data2);
            } else if (command.type == kSetParameter) {
                applyParameter(command.data1, command.value);
            }
        }
    }

    void noteOn(int channel, int note, int velocity) {
        if (note < 21 || note > 108 || velocity <= 0)
            return;

        PianoVoice* selected = nullptr;
        for (auto& voice : voices) {
            if (!voice.active) {
                selected = &voice;
                break;
            }
        }
        if (selected == nullptr) {
            for (auto& voice : voices) {
                if (!voice.held && !voice.sustained &&
                    (selected == nullptr || voice.level < selected->level))
                    selected = &voice;
            }
        }
        if (selected == nullptr) {
            selected = &voices[0];
            for (auto& voice : voices) {
                if (voice.age < selected->age)
                    selected = &voice;
            }
        }

        selected->start(channel, note, std::clamp(velocity, 1, 127), tone,
                        ++voiceStamp, softPedal[static_cast<size_t>(channel)],
                        sampleStartModulation[static_cast<size_t>(channel)]);
        if (sustain[static_cast<size_t>(channel)] > 0.005f)
            selected->setSustainAmount(sustain[static_cast<size_t>(channel)]);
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

    void controlChange(int channel, int controller, int value) {
        if (channel < 0 || channel > 15)
            return;
        const size_t ch = static_cast<size_t>(channel);
        if (controller == 1) {
            sampleStartModulation[ch] = float(std::clamp(value, 0, 127)) / 127.0f;
        } else if (controller == 64) {
            const float previous = sustain[ch];
            sustain[ch] = float(std::clamp(value, 0, 127)) / 127.f;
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

    void applyParameter(int id, float value) {
        value = std::clamp(value, 0.0f, 1.0f);
        switch (id) {
            case kBrightness: tone.brightness = value; break;
            case kWarmth: tone.warmth = value; break;
            case kResonance: tone.resonance = value; break;
            case kRoom: tone.space = value; break;
            case kOutput: outputGain = value; break;
            case kMicrophoneProfile: {
                const size_t count = PianoModel::microphoneCount();
                const size_t index = count > 1
                    ? static_cast<size_t>(std::lround(value * double(count - 1))) : 0;
                selectedMicrophoneProfile.store(index, std::memory_order_relaxed);
                break;
            }
            case kMicrophoneBlend:
                microphoneBlend.store(value, std::memory_order_relaxed);
                break;
            default: break;
        }
    }

    CommandQueue& commandQueue;
    std::array<Command, 512> commandBatch {};
    std::array<PianoVoice, kVoiceCount> voices {};
    std::array<std::array<ParametricTransientVoice, 12>, 16> pedalEventVoices {};
    std::uint64_t pedalEventSequence = 0;
    ParametricMicrophoneMixer microphoneMixer;
    std::atomic<size_t> selectedMicrophoneProfile {0};
    std::atomic<float> microphoneBlend {0.0f};
    size_t preparedMicrophoneProfile = std::numeric_limits<size_t>::max();
    float preparedMicrophoneBlend = -1.0f;
    std::uint64_t preparedPresetGeneration = 0;
    std::array<int, kVoiceCount> activeVoiceIndicesScratch {};
    std::array<int, kVoiceCount> activeVoiceIndices {};
    std::array<RenderLane, kMaxRenderWorkers> renderLanes {};
    std::atomic<bool> stopRenderWorkersFlag {false};
    std::atomic<uint64_t> parallelRenderBlocks {0};
    std::atomic<int> nextVoiceIndex {0};
    std::atomic<uint64_t> lastDispatchNanoseconds {0};
    std::atomic<uint64_t> lastEffectsNanoseconds {0};
    int renderWorkerCount = 1;
    int renderWorkerCountOverrideForTesting = 0;
    bool parallelRenderingEnabled = true;
    bool profilingEnabled = false;
    std::array<float, 16> sustain {};
    std::array<float, 16> softPedal {};
    std::array<float, 16> sampleStartModulation {};
    std::array<bool, 16> sostenuto {};
    PianoTone tone {};
    Sympathetic strings;
    Reverb reverb;
    double rate = kDefaultAudioRate;
    uint64_t voiceStamp = 0;
    float outputGain = 0.80f;
};

enum class AudioDriver : int {
    WinMM = 0,
    WasapiShared = 1,
    WasapiExclusive = 2,
    Asio = 3
};

// Pure helper shared by the UI and self-test. ASIO granularity -1 means
// power-of-two sizes, 0 means discrete sizes, and positive values mean
// increments from the reported minimum.
std::vector<int> legalAsioBufferSizes(long minimum, long maximum,
                                      long preferred, long granularity) {
    std::vector<int> sizes;
    if (minimum < 32 || maximum < minimum)
        return sizes;

    const auto isLegal = [=](long value) {
        if (value < minimum || value > maximum ||
            value < 32 || value > kMaximumPortAudioFrames)
            return false;
        if (granularity == -1)
            return (value & (value - 1)) == 0;
        if (granularity > 0)
            return ((value - minimum) % granularity) == 0;
        if (granularity == 0)
            return value == minimum || value == preferred || value == maximum;
        return false;
    };

    const std::array<int, 14> candidates = {
        32, 64, 128, 256, 384, 512, 1024, 1536, 2048,
        4096, 8192, 16384, 32768, 65536
    };
    for (const int candidate : candidates) {
        if (isLegal(candidate))
            sizes.push_back(candidate);
    }
    for (const long required : {minimum, preferred, maximum}) {
        if (isLegal(required))
            sizes.push_back(static_cast<int>(required));
    }

    std::sort(sizes.begin(), sizes.end());
    sizes.erase(std::unique(sizes.begin(), sizes.end()), sizes.end());
    return sizes;
}

struct AudioOutputDevice {
    UINT winmmDeviceId = WAVE_MAPPER;
    PaDeviceIndex portAudioDevice = paNoDevice;
    std::wstring name;
};

struct AudioBuffer {
    WAVEHDR header {};
    std::array<short, kMaximumAudioFrames * 2> samples {};
    std::atomic<bool> ready {false};
};

struct WasapiProbeMetrics {
    std::atomic<unsigned long> callbackCount {0};
    std::atomic<unsigned long> outputUnderflows {0};
    std::atomic<unsigned long> minimumFrames {std::numeric_limits<unsigned long>::max()};
    std::atomic<unsigned long> maximumFrames {0};
    PianoRenderer* renderer = nullptr;
};

struct Slider {
    int controlId = 0;
    int parameterId = 0;
    const wchar_t* title = L"";
    HWND track = nullptr;
    HWND valueLabel = nullptr;
    int defaultValue = 50;
    HWND titleLabel = nullptr;
};

class App {
public:
    App() : renderer(std::make_unique<PianoRenderer>(commands)) {
        backgroundBrush = CreateSolidBrush(RGB(12, 17, 25));
        controlBackgroundBrush = CreateSolidBrush(RGB(22, 30, 41));
        panelBrush = CreateSolidBrush(RGB(24, 33, 45));
        accentBrush = CreateSolidBrush(RGB(76, 202, 177));
        whiteKeyBrush = CreateSolidBrush(RGB(239, 243, 246));
        blackKeyBrush = CreateSolidBrush(RGB(27, 36, 47));
        activeKeyBrush = CreateSolidBrush(RGB(76, 202, 177));
        panelBorderPen = CreatePen(PS_SOLID, 1, RGB(48, 66, 82));
        keyBorderPen = CreatePen(PS_SOLID, 1, RGB(78, 94, 110));
        bodyFont = CreateFontW(-14, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                               DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                               CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
        sectionFont = CreateFontW(-12, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                                  DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                  CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
        valueFont = CreateFontW(-12, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                                DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
        titleFont = CreateFontW(-23, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
                                DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
        heroFont = CreateFontW(-24, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
                               DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                               CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
        audioBufferEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        sliderData = {{
            {2001, kBrightness, L"Brightness", nullptr, nullptr, 50},
            {2002, kWarmth, L"Warmth", nullptr, nullptr, 65},
            {2003, kResonance, L"String Resonance", nullptr, nullptr, 50},
            {2004, kRoom, L"Room", nullptr, nullptr, 45},
            {2005, kOutput, L"Output", nullptr, nullptr, 80}
        }};
    }

    ~App() {
        if (measurementWorker.joinable())
            measurementWorker.join();
        stopMidi();
        stopAudio();
        if (portAudioInitialized) {
            Pa_Terminate();
            portAudioInitialized = false;
        }
        if (audioBufferEvent != nullptr) {
            CloseHandle(audioBufferEvent);
            audioBufferEvent = nullptr;
        }
        if (backgroundBrush != nullptr)
            DeleteObject(backgroundBrush);
        if (menuBar != nullptr) {
            DestroyMenu(menuBar);
            menuBar = nullptr;
        }
        for (HGDIOBJ object : {reinterpret_cast<HGDIOBJ>(controlBackgroundBrush),
                               reinterpret_cast<HGDIOBJ>(panelBrush),
                               reinterpret_cast<HGDIOBJ>(accentBrush),
                               reinterpret_cast<HGDIOBJ>(whiteKeyBrush),
                               reinterpret_cast<HGDIOBJ>(blackKeyBrush),
                               reinterpret_cast<HGDIOBJ>(activeKeyBrush),
                               reinterpret_cast<HGDIOBJ>(panelBorderPen),
                               reinterpret_cast<HGDIOBJ>(keyBorderPen),
                               reinterpret_cast<HGDIOBJ>(bodyFont),
                               reinterpret_cast<HGDIOBJ>(sectionFont),
                               reinterpret_cast<HGDIOBJ>(valueFont),
                               reinterpret_cast<HGDIOBJ>(titleFont),
                               reinterpret_cast<HGDIOBJ>(heroFont)}) {
            if (object != nullptr)
                DeleteObject(object);
        }
    }

    int run(HINSTANCE instance, int showCommand) {
        WNDCLASSEXW wc {};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = windowProc;
        wc.hInstance = instance;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
        wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
        wc.lpszClassName = kWindowClass;

        if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
            return 1;

        // The design canvas is exactly 800x600 client pixels. Keep the
        // native frame fixed so the custom controls and 88-key surface never
        // drift into overlapping positions.
        constexpr DWORD windowStyle = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU |
                                      WS_MINIMIZEBOX | WS_CLIPCHILDREN;
        RECT windowRect {0, 0, 800, 600};
        if (!AdjustWindowRectEx(&windowRect, windowStyle, TRUE, 0))
            return 2;
        hwnd = CreateWindowExW(
            0, kWindowClass, kWindowTitle, windowStyle,
            CW_USEDEFAULT, CW_USEDEFAULT,
            windowRect.right - windowRect.left,
            windowRect.bottom - windowRect.top,
            nullptr, nullptr, instance, this);
        if (hwnd == nullptr)
            return 2;
        createApplicationMenu();

        ShowWindow(hwnd, showCommand);
        UpdateWindow(hwnd);

        MSG message {};
        while (GetMessageW(&message, nullptr, 0, 0) > 0) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        return static_cast<int>(message.wParam);
    }

    static LRESULT CALLBACK windowProc(HWND window, UINT message,
                                       WPARAM wParam, LPARAM lParam) {
        App* self = reinterpret_cast<App*>(GetWindowLongPtrW(window, GWLP_USERDATA));
        if (message == WM_NCCREATE) {
            const auto* create = reinterpret_cast<CREATESTRUCTW*>(lParam);
            self = static_cast<App*>(create->lpCreateParams);
            SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
            self->hwnd = window;
        }
        if (self != nullptr)
            return self->handleMessage(message, wParam, lParam);
        return DefWindowProcW(window, message, wParam, lParam);
    }

private:
    LRESULT handleMessage(UINT message, WPARAM wParam, LPARAM lParam) {
        switch (message) {
            case WM_CREATE:
                initializeUi();
                loadAudioSettings();
                initializeAudioBackend();
                refreshAudioApiOptions();
                refreshAudioDevices();
                renderer->prepare(currentAudioRate);
                startAudio();
                refreshMidiDevices();
                SetTimer(hwnd, 1, 250, nullptr);
                return 0;

            case WM_SIZE:
                layoutUi();
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;

            case WM_ERASEBKGND:
                return 1;

            case WM_CTLCOLORSTATIC:
            case WM_CTLCOLORBTN:
            case WM_CTLCOLOREDIT:
            case WM_CTLCOLORLISTBOX: {
                HDC dc = reinterpret_cast<HDC>(wParam);
                SetTextColor(dc, RGB(229, 234, 242));
                SetBkColor(dc, RGB(31, 38, 49));
                SetBkMode(dc, TRANSPARENT);
                return reinterpret_cast<LRESULT>(controlBackgroundBrush);
            }

            case WM_MEASUREITEM: {
                auto* measure = reinterpret_cast<MEASUREITEMSTRUCT*>(lParam);
                if (measure != nullptr && measure->CtlType == ODT_COMBOBOX) {
                    measure->itemHeight = 30;
                    return TRUE;
                }
                break;
            }

            case WM_DRAWITEM: {
                auto* draw = reinterpret_cast<DRAWITEMSTRUCT*>(lParam);
                if (draw != nullptr && drawOwnerItem(*draw))
                    return TRUE;
                break;
            }

            case WM_PAINT:
                paint();
                return 0;

            case WM_HSCROLL:
                handleSlider(reinterpret_cast<HWND>(lParam));
                return 0;

            case WM_COMMAND:
                handleCommand(LOWORD(wParam), HIWORD(wParam));
                return 0;

            case kMeasurementCompleteMessage:
                completeMeasurement();
                return 0;

            case WM_LBUTTONDOWN:
                handleMouseDown(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
                return 0;

            case WM_LBUTTONUP:
                handleMouseUp();
                return 0;

            case WM_CAPTURECHANGED:
                releaseMouseNote();
                return 0;

            case WM_KEYDOWN:
                handleKeyDown(wParam, lParam);
                return 0;

            case WM_KEYUP:
                handleKeyUp(wParam);
                return 0;

            case WM_KILLFOCUS:
                releaseComputerKeys();
                return 0;

            case WM_TIMER:
                refreshMicrophoneProfiles();
                if (currentAudioDriver != AudioDriver::WinMM && paStream != nullptr &&
                    audioRunning.load(std::memory_order_acquire) &&
                    Pa_IsStreamActive(paStream) != 1) {
                    // Endpoint removal or a driver-side stop can end PortAudio
                    // without invoking a user callback. Detect it on the UI
                    // timer so the user gets a recoverable device-refresh path.
                    audioRunning.store(false, std::memory_order_release);
                    audioError.store(MMSYSERR_NODRIVER, std::memory_order_release);
                }
                if (audioError.load() != MMSYSERR_NOERROR) {
                    setStatus(L"Audio output stopped. Refresh devices or choose another output.");
                } else if (currentAudioDriver != AudioDriver::WinMM) {
                    // The PortAudio CPU-load query is designed for the host/UI
                    // thread. Refreshing it here keeps diagnostics out of the
                    // realtime callback while exposing current render headroom.
                    if (paStream != nullptr)
                        updateAudioInfo();
                    const unsigned long underflows =
                        audioUnderflowCount.load(std::memory_order_relaxed);
                    if (underflows != reportedAudioUnderflows) {
                        reportedAudioUnderflows = underflows;
                        wchar_t message[192] {};
                        swprintf_s(message, L"Audio active | %ls | %lu output underruns",
                                   audioDriverLabel(), underflows);
                        setStatus(message);
                    }
                }
                return 0;

            case WM_DESTROY:
                KillTimer(hwnd, 1);
                releaseAllNotes();
                stopMidi();
                stopAudio();
                saveAudioSettings();
                PostQuitMessage(0);
                return 0;

            default:
                return DefWindowProcW(hwnd, message, wParam, lParam);
        }
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }

    void createApplicationMenu() {
        if (hwnd == nullptr)
            return;
        menuBar = CreateMenu();
        HMENU presetMenu = CreatePopupMenu();
        HMENU measurementMenu = CreatePopupMenu();
        if (menuBar == nullptr || presetMenu == nullptr || measurementMenu == nullptr) {
            if (presetMenu != nullptr) DestroyMenu(presetMenu);
            if (measurementMenu != nullptr) DestroyMenu(measurementMenu);
            if (menuBar != nullptr) DestroyMenu(menuBar);
            menuBar = nullptr;
            return;
        }

        AppendMenuW(presetMenu, MF_STRING, kMenuLoadPreset, L"Load measured tone preset...");
        AppendMenuW(presetMenu, MF_STRING, kMenuFactoryPreset, L"Restore factory piano");
        AppendMenuW(measurementMenu, MF_STRING, kMenuMeasureFolder,
                    L"Measure sample library...");
        AppendMenuW(menuBar, MF_POPUP, reinterpret_cast<UINT_PTR>(presetMenu), L"Presets");
        AppendMenuW(menuBar, MF_POPUP, reinterpret_cast<UINT_PTR>(measurementMenu), L"Measurement");
        SetMenu(hwnd, menuBar);
        DrawMenuBar(hwnd);
    }

    static bool choosePresetInput(std::filesystem::path& input, HWND owner) {
        wchar_t fileName[32768] {};
        OPENFILENAMEW dialog {};
        dialog.lStructSize = sizeof(dialog);
        dialog.hwndOwner = owner;
        dialog.lpstrFilter = L"PURE PIANO measured tone preset (*.fmpreset)\0*.fmpreset\0All files (*.*)\0*.*\0\0";
        dialog.lpstrFile = fileName;
        dialog.nMaxFile = static_cast<DWORD>(std::size(fileName));
        dialog.lpstrTitle = L"Load a measured tone preset";
        dialog.Flags = OFN_EXPLORER | OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST |
                       OFN_NOCHANGEDIR | OFN_HIDEREADONLY;
        if (!GetOpenFileNameW(&dialog))
            return false;
        input = fileName;
        return true;
    }

    static std::wstring quoteProcessArgument(const std::wstring& value) {
        std::wstring quoted = L"\"";
        for (wchar_t character : value) {
            if (character == L'\"')
                quoted += L'\\';
            quoted += character;
        }
        quoted += L'\"';
        return quoted;
    }

    static std::wstring findExecutableOnPath(const wchar_t* name) {
        std::vector<wchar_t> buffer(32768, L'\0');
        const DWORD length = SearchPathW(
            nullptr, name, nullptr, static_cast<DWORD>(buffer.size()),
            buffer.data(), nullptr);
        if (length == 0 || length >= buffer.size())
            return {};
        return std::wstring(buffer.data(), length);
    }

    void beginMeasurementWorkflow() {
        if (measurementRunning.load(std::memory_order_acquire)) {
            MessageBoxW(hwnd, L"The measurement engine is already running.",
                        L"PURE PIANO", MB_OK | MB_ICONINFORMATION);
            return;
        }

        std::filesystem::path inputFolder;
        if (!measurement_ui::chooseFolder(
                inputFolder, hwnd, lastMeasurementFolder))
            return;
        lastMeasurementFolder = inputFolder;
        if (!settingsFilePath.empty()) {
            WritePrivateProfileStringW(
                L"Measurement", L"LastFolder",
                lastMeasurementFolder.c_str(), settingsFilePath.c_str());
        }

        const auto folderSummary = measurement_ui::inspectFolder(inputFolder);
        std::filesystem::path mapping;
        if (folderSummary.rootSfzMaps.size() == 1) {
            mapping = folderSummary.rootSfzMaps.front();
        } else if (folderSummary.rootSfzMaps.size() > 1) {
            // When several root-level SFZ maps exist, ask once which instrument
            // definition should be applied. SFZ remains the first file filter.
            if (!measurement_ui::chooseMapping(mapping, hwnd, inputFolder))
                return;
        }

        for (;;) {
            const auto action = measurement_ui::showPreflight(
                hwnd, inputFolder, folderSummary, mapping);
            if (action == measurement_ui::PreflightAction::Cancel)
                return;
            if (action == measurement_ui::PreflightAction::Start)
                break;
            std::filesystem::path selectedMapping;
            if (measurement_ui::chooseMapping(
                    selectedMapping, hwnd, inputFolder))
                mapping = std::move(selectedMapping);
        }

        std::filesystem::path output;
        if (!measurement_ui::choosePresetOutput(
                output, hwnd, inputFolder,
                measurement_ui::suggestedPresetName(inputFolder)))
            return;
        const bool hasMapping = !mapping.empty();

        if (measurementWorker.joinable())
            measurementWorker.join();

        measurementRunning.store(true, std::memory_order_release);
        const std::wstring progress =
            L"Measuring library: " + inputFolder.filename().wstring();
        setStatus(progress.c_str());
        const std::filesystem::path folderCopy = inputFolder;
        const std::filesystem::path mappingCopy = mapping;
        const std::filesystem::path outputCopy = output;
        std::filesystem::path progressPath = outputCopy;
        progressPath += L".progress.json";
        DeleteFileW(progressPath.c_str());
        const bool useMapping = hasMapping;
        const bool useKontaktMap = useMapping &&
            (mapping.extension() == L".nka" || mapping.extension() == L".NKA");
        const bool useSfzMap = useMapping &&
            (mapping.extension() == L".sfz" || mapping.extension() == L".SFZ");
        const bool nativeMappingSupported = !useMapping ||
            mapping.extension() == L".csv" || mapping.extension() == L".CSV" ||
            useSfzMap;
        std::vector<wchar_t> executableForUi(32768, L'\\0');
        const DWORD executableLengthForUi = GetModuleFileNameW(
            nullptr, executableForUi.data(),
            static_cast<DWORD>(executableForUi.size()));
        const std::filesystem::path appDirectoryForUi =
            executableLengthForUi == 0 ||
            executableLengthForUi >= executableForUi.size()
                ? std::filesystem::current_path()
                : std::filesystem::path(
                    std::wstring(executableForUi.data(), executableLengthForUi)).parent_path();
        const bool canCancelMeasurement =
            nativeMappingSupported &&
            std::filesystem::exists(
                appDirectoryForUi / L"pure_piano_measurement_cli.exe");

        measurementWorker = std::thread([this, folderCopy, mappingCopy,
                                         outputCopy, progressPath, useMapping, useKontaktMap, useSfzMap] {
            DWORD exitCode = 1;
            DWORD launchError = ERROR_SUCCESS;
            const std::filesystem::path executablePath = [] {
                std::vector<wchar_t> buffer(32768, L'\0');
                const DWORD length = GetModuleFileNameW(
                    nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
                return length == 0 || length >= buffer.size()
                    ? std::filesystem::path{}
                    : std::filesystem::path(std::wstring(buffer.data(), length));
            }();
            const std::filesystem::path appDirectory = executablePath.empty()
                ? std::filesystem::current_path() : executablePath.parent_path();
            const std::filesystem::path nativeWorker =
                appDirectory / L"pure_piano_measurement_cli.exe";
            const std::filesystem::path script =
                appDirectory / L"measurement_engine" / L"cli.py";
            const std::filesystem::path logPath =
                appDirectory / L"measurement-engine.log";
            const auto mappingExtension = mappingCopy.extension();
            const bool nativeMappingSupported = !useMapping ||
                mappingExtension == L".csv" || mappingExtension == L".CSV" ||
                useSfzMap;
            const bool useNativeWorker =
                std::filesystem::exists(nativeWorker) && nativeMappingSupported;

            std::wstring workerProgram;
            std::wstring command;
            if (useNativeWorker) {
                workerProgram = nativeWorker.wstring();
                command = quoteProcessArgument(workerProgram);
                command += L" --input " + quoteProcessArgument(folderCopy.wstring());
                command += L" --output " + quoteProcessArgument(outputCopy.wstring());
                command += L" --name " + quoteProcessArgument(outputCopy.stem().wstring());
                command += L" --progress " + quoteProcessArgument(progressPath.wstring());
                if (useMapping) {
                    command += useSfzMap ? L" --sfz-map " : L" --mapping-csv ";
                    command += quoteProcessArgument(mappingCopy.wstring());
                }
            } else {
                std::wstring python = findExecutableOnPath(L"python.exe");
                const bool usePythonLauncher = python.empty();
                if (usePythonLauncher)
                    python = findExecutableOnPath(L"py.exe");
                if (!python.empty() && std::filesystem::exists(script)) {
                    workerProgram = python;
                    command = quoteProcessArgument(python);
                    command += usePythonLauncher ? L" -3 " : L" ";
                    command += quoteProcessArgument(script.wstring());
                    command += L" --input-dir " + quoteProcessArgument(folderCopy.wstring());
                    command += L" --output " + quoteProcessArgument(outputCopy.wstring());
                    command += L" --name " + quoteProcessArgument(outputCopy.stem().wstring());
                    command += L" --progress-file " + quoteProcessArgument(progressPath.wstring());
                    if (useMapping)
                        command += (useKontaktMap ? L" --kontakt-map " :
                                    (useSfzMap ? L" --sfz-map " : L" --mapping ")) +
                                   quoteProcessArgument(mappingCopy.wstring());
                }
            }

            if (workerProgram.empty()) {
                launchError = ERROR_FILE_NOT_FOUND;
            } else {
                SECURITY_ATTRIBUTES security {};
                security.nLength = sizeof(security);
                security.bInheritHandle = TRUE;
                HANDLE log = CreateFileW(
                    logPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ,
                    &security, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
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
                    appDirectory.c_str(), &startup, &process);
                if (log != INVALID_HANDLE_VALUE)
                    CloseHandle(log);

                if (!created) {
                    launchError = GetLastError();
                } else {
                    WaitForSingleObject(process.hProcess, INFINITE);
                    if (!GetExitCodeProcess(process.hProcess, &exitCode))
                        exitCode = 1;
                    CloseHandle(process.hThread);
                    CloseHandle(process.hProcess);
                }
            }

            {
                std::lock_guard<std::mutex> guard(measurementResultMutex);
                measurementOutputPath = outputCopy;
                measurementLogPath = logPath;
                measurementExitCode = exitCode;
                measurementLaunchError = launchError;
            }
            measurementRunning.store(false, std::memory_order_release);
            if (hwnd != nullptr)
                PostMessageW(hwnd, kMeasurementCompleteMessage, 0, 0);
        });
        measurementProgressWindow.show(hwnd, progressPath, L"PURE PIANO  ·  Measurement", canCancelMeasurement);
    }

    void completeMeasurement() {
        std::filesystem::path output;
        DWORD exitCode = 1;
        DWORD launchError = ERROR_SUCCESS;
        {
            std::lock_guard<std::mutex> guard(measurementResultMutex);
            output = measurementOutputPath;
            exitCode = measurementExitCode;
            launchError = measurementLaunchError;
        }

        if (exitCode == 5) {
            setStatus(L"Measurement cancelled; the previous tone remains active.");
            measurementProgressWindow.setHostResult(
                L"Measurement cancelled. The existing preset was not changed.",
                false);
            return;
        }

        if (exitCode != 0) {
            wchar_t message[1024] {};
            if (launchError != ERROR_SUCCESS) {
                swprintf_s(message,
                    L"Could not start a compatible measurement worker (Windows error %lu).\n"
                    L"The bundled native C++ worker handles filename/CSV-mapped PCM recordings. SFZ/NKA maps still require the Python fallback in this transition build.",
                    launchError);
            } else {
                swprintf_s(message,
                    L"Audio measurement failed (exit code %lu).\n"
                    L"Review measurement-engine.log in the PURE PIANO folder.\n"
                    L"Input files must be isolated note recordings. Select an SFZ map directly, use recognizable filenames, or supply a CSV only for unmapped audio folders.",
                    exitCode);
            }
            setStatus(L"Measurement failed; the previous tone remains active.");
            measurementProgressWindow.setHostResult(message, true);
            MessageBoxW(hwnd, message, L"PURE PIANO Measurement",
                        MB_OK | MB_ICONWARNING);
            return;
        }

        std::string error;
        stopAudio();
        const bool loaded = PianoModel::loadPresetFromFile(output, &error);
        renderer->prepare(currentAudioRate);
        startAudio();
        if (!loaded) {
            setStatus(L"Preset generated but could not be loaded; previous tone remains active.");
            const std::wstring detail(error.begin(), error.end());
            const std::wstring message =
                L"The measurement completed, but the preset file could not be loaded.\n" + detail;
            measurementProgressWindow.setHostResult(message, true);
            MessageBoxW(hwnd, message.c_str(), L"PURE PIANO Measurement",
                        MB_OK | MB_ICONERROR);
            return;
        }

        const std::wstring status = L"Measured tone active: " + output.filename().wstring();
        setStatus(status.c_str());
        measurementProgressWindow.setHostResult(status, false);
        InvalidateRect(hwnd, nullptr, FALSE);
    }

    void loadMeasuredPresetDialog() {
        if (measurementRunning.load(std::memory_order_acquire)) {
            MessageBoxW(hwnd, L"Wait for the measurement to finish before changing presets.",
                        L"PURE PIANO", MB_OK | MB_ICONINFORMATION);
            return;
        }
        std::filesystem::path input;
        if (!choosePresetInput(input, hwnd))
            return;
        std::string error;
        stopAudio();
        const bool loaded = PianoModel::loadPresetFromFile(input, &error);
        renderer->prepare(currentAudioRate);
        startAudio();
        if (!loaded) {
            const std::wstring detail(error.begin(), error.end());
            const std::wstring message =
                L"The selected .fmpreset could not be loaded.\n" + detail;
            MessageBoxW(hwnd, message.c_str(), L"PURE PIANO",
                        MB_OK | MB_ICONERROR);
            setStatus(L"Preset load failed; previous tone remains active.");
            return;
        }
        const std::wstring status = L"Measured tone active: " + input.filename().wstring();
        setStatus(status.c_str());
        InvalidateRect(hwnd, nullptr, FALSE);
    }

    void restoreFactoryPreset() {
        if (measurementRunning.load(std::memory_order_acquire)) {
            MessageBoxW(hwnd, L"Wait for the measurement to finish before changing presets.",
                        L"PURE PIANO", MB_OK | MB_ICONINFORMATION);
            return;
        }
        stopAudio();
        PianoModel::resetPreset();
        renderer->prepare(currentAudioRate);
        startAudio();
        setStatus(L"Factory measured piano restored.");
        InvalidateRect(hwnd, nullptr, FALSE);
    }

    void initializeUi() {
        INITCOMMONCONTROLSEX controls {};
        controls.dwSize = sizeof(controls);
        controls.dwICC = ICC_BAR_CLASSES;
        InitCommonControlsEx(&controls);

        auto makeChild = [&](DWORD exStyle, const wchar_t* className,
                             const wchar_t* text, DWORD style,
                             int id) {
            HWND child = CreateWindowExW(exStyle, className, text,
                WS_CHILD | WS_VISIBLE | style, 0, 0, 1, 1,
                hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
                reinterpret_cast<HINSTANCE>(GetWindowLongPtrW(hwnd, GWLP_HINSTANCE)),
                nullptr);
            if (child != nullptr && bodyFont != nullptr)
                SendMessageW(child, WM_SETFONT, reinterpret_cast<WPARAM>(bodyFont), TRUE);
            return child;
        };
        auto makeLabel = [&](const wchar_t* text, int id, HFONT font) {
            HWND label = makeChild(0, L"STATIC", text, SS_LEFT | SS_CENTERIMAGE, id);
            if (label != nullptr && font != nullptr)
                SendMessageW(label, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
            return label;
        };
        const DWORD comboStyle = CBS_DROPDOWNLIST | CBS_HASSTRINGS |
                                 CBS_OWNERDRAWFIXED | WS_VSCROLL | WS_TABSTOP;

        midiTitleLabel = makeLabel(L"MIDI", 2100, sectionFont);
        midiCombo = makeChild(0, WC_COMBOBOXW, L"", comboStyle, 2101);
        statusLabel = makeChild(0, L"STATIC", L"Starting audio engine...",
            SS_RIGHT | SS_CENTERIMAGE | SS_PATHELLIPSIS, 2102);

        audioFieldLabels[0] = makeLabel(L"DRIVER", 2113, sectionFont);
        audioApiCombo = makeChild(0, WC_COMBOBOXW, L"", comboStyle, kAudioApiComboId);
        audioFieldLabels[1] = makeLabel(L"OUTPUT DEVICE", 2106, sectionFont);
        audioDeviceCombo = makeChild(0, WC_COMBOBOXW, L"", comboStyle, kAudioDeviceComboId);
        refreshAudioButton = makeChild(0, L"BUTTON", L"",
            BS_OWNERDRAW | WS_TABSTOP, kRefreshAudioButtonId);
        audioFieldLabels[2] = makeLabel(L"SAMPLE RATE", 2107, sectionFont);
        sampleRateCombo = makeChild(0, WC_COMBOBOXW, L"", comboStyle, kSampleRateComboId);
        audioFieldLabels[3] = makeLabel(L"BUFFER", 2108, sectionFont);
        bufferSizeCombo = makeChild(0, WC_COMBOBOXW, L"", comboStyle, kBufferSizeComboId);
        audioInfoLabel = makeChild(0, L"STATIC", L"",
            SS_LEFT | SS_CENTERIMAGE | SS_PATHELLIPSIS, 2109);
        if (audioInfoLabel != nullptr && sectionFont != nullptr)
            SendMessageW(audioInfoLabel, WM_SETFONT,
                         reinterpret_cast<WPARAM>(sectionFont), TRUE);
        microphoneBlendLabel = makeLabel(L"MIC BLEND", kMicrophoneBlendLabelId, sectionFont);
        microphoneBlendTrack = makeChild(0, TRACKBAR_CLASSW, L"",
            TBS_HORZ | TBS_NOTICKS | WS_TABSTOP, kMicrophoneBlendTrackId);
        SendMessageW(microphoneBlendTrack, TBM_SETRANGE, TRUE, MAKELONG(0, 100));
        SendMessageW(microphoneBlendTrack, TBM_SETPOS, TRUE, 0);
        microphoneProfileLabel = makeLabel(L"MIC PROFILE", kMicrophoneProfileLabelId, sectionFont);
        microphoneProfileCombo = makeChild(0, WC_COMBOBOXW, L"",
            comboStyle, kMicrophoneComboId);
        if (microphoneProfileCombo != nullptr) {
            SendMessageW(microphoneProfileCombo, CB_SETITEMHEIGHT,
                         static_cast<WPARAM>(-1), 24);
            SendMessageW(microphoneProfileCombo, CB_SETITEMHEIGHT, 0, 24);
        }

        for (HWND combo : {midiCombo, audioApiCombo, audioDeviceCombo,
                           sampleRateCombo, bufferSizeCombo}) {
            if (combo != nullptr) {
                SendMessageW(combo, CB_SETITEMHEIGHT, static_cast<WPARAM>(-1), 28);
                SendMessageW(combo, CB_SETITEMHEIGHT, 0, 28);
            }
        }

        for (size_t i = 0; i < sliderData.size(); ++i) {
            Slider& slider = sliderData[i];
            slider.titleLabel = makeLabel(slider.title, slider.controlId + 200, sectionFont);
            slider.valueLabel = makeChild(0, L"STATIC", L"",
                SS_RIGHT | SS_CENTERIMAGE, slider.controlId + 100);
            if (slider.valueLabel != nullptr && valueFont != nullptr)
                SendMessageW(slider.valueLabel, WM_SETFONT,
                             reinterpret_cast<WPARAM>(valueFont), TRUE);
            slider.track = makeChild(0, TRACKBAR_CLASSW, L"",
                TBS_HORZ | TBS_NOTICKS | WS_TABSTOP, slider.controlId);
            SendMessageW(slider.track, TBM_SETRANGE, TRUE, MAKELONG(0, 100));
            SendMessageW(slider.track, TBM_SETPOS, TRUE, slider.defaultValue);
            SendMessageW(slider.track, TBM_SETLINESIZE, 0, 1);
            SendMessageW(slider.track, TBM_SETPAGESIZE, 0, 10);
            updateSliderLabel(slider);
            commands.push({kSetParameter, 0, slider.parameterId, 0,
                           slider.defaultValue / 100.0f});
        }

        sustainTitleLabel = makeLabel(L"SUSTAIN DEPTH", 2204, sectionFont);
        sustainValueLabel = makeChild(0, L"STATIC", L"0%",
            SS_RIGHT | SS_CENTERIMAGE, 2205);
        if (sustainValueLabel != nullptr && valueFont != nullptr)
            SendMessageW(sustainValueLabel, WM_SETFONT,
                         reinterpret_cast<WPARAM>(valueFont), TRUE);
        sustainTrack = makeChild(0, TRACKBAR_CLASSW, L"",
            TBS_HORZ | TBS_NOTICKS | WS_TABSTOP, 2201);
        SendMessageW(sustainTrack, TBM_SETRANGE, TRUE, MAKELONG(0, 100));
        SendMessageW(sustainTrack, TBM_SETPOS, TRUE, 0);
        SendMessageW(sustainTrack, TBM_SETLINESIZE, 0, 1);
        SendMessageW(sustainTrack, TBM_SETPAGESIZE, 0, 10);
        softCheck = makeChild(0, L"BUTTON", L"Soft pedal",
            BS_OWNERDRAW | WS_TABSTOP, 2202);

        layoutUi();
        SetFocus(hwnd);
    }

    void layoutUi() {
        if (hwnd == nullptr)
            return;
        RECT client {};
        GetClientRect(hwnd, &client);
        const int width = client.right;
        const auto place = [](HWND control, int x, int y, int w, int h) {
            if (control != nullptr)
                MoveWindow(control, x, y, w, h, TRUE);
        };

        place(midiTitleLabel, 330, 32, 38, 28);
        place(midiCombo, 372, 31, 205, 220);
        place(statusLabel, width - 205, 31, 181, 30);

        place(audioFieldLabels[0], 24, 83, 142, 18);
        place(audioApiCombo, 24, 103, 142, 220);
        place(audioFieldLabels[1], 182, 83, 273, 18);
        place(audioDeviceCombo, 182, 103, 273, 220);
        place(refreshAudioButton, 460, 103, 31, 30);
        place(audioFieldLabels[2], 506, 83, 128, 18);
        place(sampleRateCombo, 506, 103, 128, 220);
        place(audioFieldLabels[3], 646, 83, 130, 18);
        place(bufferSizeCombo, 646, 103, 130, 220);
        place(audioInfoLabel, 24, 141, 345, 22);
        place(microphoneBlendLabel, 382, 140, 88, 18);
        place(microphoneBlendTrack, 470, 137, 145, 25);
        place(microphoneProfileLabel, 625, 140, 150, 18);
        place(microphoneProfileCombo, 625, 157, 150, 190);

        constexpr std::array<int, 5> columns = {24, 410, 24, 410, 24};
        constexpr std::array<int, 5> rows = {216, 216, 278, 278, 340};
        for (size_t i = 0; i < sliderData.size(); ++i) {
            Slider& slider = sliderData[i];
            const int x = columns[i];
            const int y = rows[i];
            place(slider.titleLabel, x, y, 290, 18);
            place(slider.valueLabel, x + 300, y, 66, 18);
            place(slider.track, x, y + 20, 366, 28);
        }

        place(sustainTitleLabel, 410, 340, 128, 18);
        place(sustainValueLabel, 540, 340, 62, 18);
        place(sustainTrack, 410, 361, 205, 27);
        place(softCheck, 628, 337, 148, 27);
    }

    void setStatus(const wchar_t* text) {
        if (statusLabel != nullptr)
            SetWindowTextW(statusLabel, text);
    }

    void refreshMicrophoneProfiles() {
        if (microphoneProfileCombo == nullptr || renderer == nullptr)
            return;
        const size_t count = renderer->microphoneProfileCount();
        std::vector<std::wstring> labels;
        labels.reserve(count);
        std::wstring signature;
        for (size_t i = 0; i < count; ++i) {
            AcousticMicrophoneProfile profile;
            if (!renderer->microphoneProfileInfo(i, profile))
                continue;
            const auto widen = [](const std::string& value) {
                if (value.empty())
                    return std::wstring {};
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
            if (!profile.type.empty())
                label += L" | " + widen(profile.type);
            if (!profile.model.empty())
                label += L" | " + widen(profile.model);
            if (!profile.directivity.empty())
                label += L" | " + widen(profile.directivity);
            if (!profile.position.empty())
                label += L" | " + widen(profile.position);
            if (profile.distanceM > 0.0f) {
                wchar_t distance[24] {};
                swprintf_s(distance, L" | %.2fm", profile.distanceM);
                label += distance;
            }
            signature += label;
            signature.push_back(L'\n');
            labels.push_back(std::move(label));
        }
        if (signature != microphoneSignature) {
            SendMessageW(microphoneProfileCombo, CB_RESETCONTENT, 0, 0);
            for (const auto& label : labels)
                SendMessageW(microphoneProfileCombo, CB_ADDSTRING, 0,
                    reinterpret_cast<LPARAM>(label.c_str()));
            microphoneSignature = std::move(signature);
        }
        const size_t selected = renderer->selectedMicrophoneProfileIndex();
        SendMessageW(microphoneProfileCombo, CB_SETCURSEL,
                     count > 0 ? std::min(selected, count - 1) : -1, 0);
        EnableWindow(microphoneProfileCombo, count > 0);
    }

    void updateSliderLabel(Slider& slider) {
        wchar_t value[24] {};
        swprintf_s(value, L"%d%%", static_cast<int>(SendMessageW(slider.track, TBM_GETPOS, 0, 0)));
        SetWindowTextW(slider.valueLabel, value);
    }

    void updateSustainLabel() {
        if (sustainTrack == nullptr || sustainValueLabel == nullptr)
            return;
        wchar_t value[24] {};
        const int depth = static_cast<int>(SendMessageW(sustainTrack, TBM_GETPOS, 0, 0));
        swprintf_s(value, L"%d%%", depth);
        SetWindowTextW(sustainValueLabel, value);
    }

    void setSustainDepth(int depth) {
        const int value = std::clamp(depth, 0, 100);
        if (sustainTrack != nullptr)
            SendMessageW(sustainTrack, TBM_SETPOS, TRUE, value);
        updateSustainLabel();
        commands.push({kControlChange, 0, 64,
                       static_cast<int>(std::lround(value * 127.0 / 100.0)), 0.0f});
    }

    void handleSlider(HWND track) {
        if (track == microphoneBlendTrack) {
            const int value = static_cast<int>(SendMessageW(track, TBM_GETPOS, 0, 0));
            commands.push({kSetParameter, 0, kMicrophoneBlend, 0, value / 100.0f});
            return;
        }
        if (track == sustainTrack) {
            updateSustainLabel();
            const int value = static_cast<int>(SendMessageW(track, TBM_GETPOS, 0, 0));
            commands.push({kControlChange, 0, 64,
                           static_cast<int>(std::lround(value * 127.0 / 100.0)), 0.0f});
            return;
        }
        for (auto& slider : sliderData) {
            if (slider.track != track)
                continue;
            const int value = static_cast<int>(SendMessageW(track, TBM_GETPOS, 0, 0));
            updateSliderLabel(slider);
            commands.push({kSetParameter, 0, slider.parameterId, 0, value / 100.0f});
            break;
        }
    }

    void handleCommand(int id, int notification) {
        if (id == kMenuMeasureFolder && notification == 0) {
            beginMeasurementWorkflow();
        } else if (id == kMenuLoadPreset && notification == 0) {
            loadMeasuredPresetDialog();
        } else if (id == kMenuFactoryPreset && notification == 0) {
            restoreFactoryPreset();
        } else if (id == 2101 && notification == CBN_SELCHANGE) {
            changeMidiDevice();
        } else if (id == kAudioApiComboId && notification == CBN_SELCHANGE) {
            changeAudioDriver();
        } else if (id == kAudioDeviceComboId && notification == CBN_SELCHANGE) {
            changeAudioDevice();
        } else if (id == kSampleRateComboId && notification == CBN_SELCHANGE) {
            changeSampleRate();
        } else if (id == kBufferSizeComboId && notification == CBN_SELCHANGE) {
            changeBufferSize();
        } else if (id == kRefreshAudioButtonId && notification == BN_CLICKED) {
            refreshAudioDeviceList();
        } else if (id == kMicrophoneComboId && notification == CBN_SELCHANGE) {
            const LRESULT selected =
                SendMessageW(microphoneProfileCombo, CB_GETCURSEL, 0, 0);
            const size_t count = renderer != nullptr
                ? renderer->microphoneProfileCount() : 0;
            if (selected >= 0 && count > 1) {
                const float normalized = static_cast<float>(selected) /
                    static_cast<float>(count - 1);
                commands.push({kSetParameter, 0, kMicrophoneProfile, 0, normalized});
            }
        } else if (id == 2202 && notification == BN_CLICKED) {
            softPedalEnabled = !softPedalEnabled;
            InvalidateRect(softCheck, nullptr, TRUE);
            commands.push({kControlChange, 0, 67, softPedalEnabled ? 127 : 0, 0.0f});
        }
    }

    void refreshMidiDevices() {
        SendMessageW(midiCombo, CB_RESETCONTENT, 0, 0);
        midiDeviceIds.clear();
        SendMessageW(midiCombo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"No MIDI input"));
        midiDeviceIds.push_back(MIDI_MAPPER);

        const UINT count = midiInGetNumDevs();
        for (UINT i = 0; i < count; ++i) {
            MIDIINCAPSW caps {};
            if (midiInGetDevCapsW(static_cast<UINT_PTR>(i), &caps, sizeof(caps)) != MMSYSERR_NOERROR)
                continue;
            const LRESULT item = SendMessageW(midiCombo, CB_ADDSTRING, 0,
                                               reinterpret_cast<LPARAM>(caps.szPname));
            if (item != CB_ERR) {
                SendMessageW(midiCombo, CB_SETITEMDATA, static_cast<WPARAM>(item), i);
                midiDeviceIds.push_back(i);
            }
        }

        if (midiDeviceIds.size() > 1) {
            SendMessageW(midiCombo, CB_SETCURSEL, 1, 0);
            changeMidiDevice();
        } else {
            SendMessageW(midiCombo, CB_SETCURSEL, 0, 0);
            setStatus(L"Audio ready  |  No MIDI input device found");
        }
    }

    void changeMidiDevice() {
        stopMidi();
        const LRESULT selection = SendMessageW(midiCombo, CB_GETCURSEL, 0, 0);
        if (selection <= 0) {
            setStatus(audioError.load() == MMSYSERR_NOERROR
                ? L"Audio ready  |  Use the on-screen or computer keyboard"
                : L"Audio output unavailable  |  Use the on-screen or computer keyboard");
            return;
        }

        const DWORD_PTR device = static_cast<DWORD_PTR>(
            SendMessageW(midiCombo, CB_GETITEMDATA, static_cast<WPARAM>(selection), 0));
        const MMRESULT openResult = midiInOpen(&midiInput, static_cast<UINT>(device),
            reinterpret_cast<DWORD_PTR>(midiCallback), reinterpret_cast<DWORD_PTR>(this),
            CALLBACK_FUNCTION);
        if (openResult != MMSYSERR_NOERROR) {
            midiInput = nullptr;
            setStatus(L"Could not open the selected MIDI input");
            return;
        }
        const MMRESULT startResult = midiInStart(midiInput);
        if (startResult != MMSYSERR_NOERROR) {
            midiInClose(midiInput);
            midiInput = nullptr;
            setStatus(L"Could not start the selected MIDI input");
            return;
        }
        setStatus(audioError.load() == MMSYSERR_NOERROR
            ? L"Audio ready  |  MIDI input connected"
            : L"Audio output unavailable  |  MIDI input connected");
    }

    void stopMidi() {
        if (midiInput != nullptr) {
            midiInStop(midiInput);
            midiInReset(midiInput);
            midiInClose(midiInput);
            midiInput = nullptr;
        }
    }

    static void CALLBACK midiCallback(HMIDIIN, UINT message, DWORD_PTR instance,
                                      DWORD_PTR parameter1, DWORD_PTR) {
        if (message != MIM_DATA)
            return;
        auto* self = reinterpret_cast<App*>(instance);
        if (self == nullptr)
            return;

        const DWORD packed = static_cast<DWORD>(parameter1);
        const int status = packed & 0xFF;
        const int data1 = (packed >> 8) & 0x7F;
        const int data2 = (packed >> 16) & 0x7F;
        const int channel = status & 0x0F;
        const int command = status & 0xF0;

        if (command == 0x90 && data2 > 0) {
            self->commands.push({kNoteOn, channel, data1, data2, 0.0f});
        } else if (command == 0x80 || (command == 0x90 && data2 == 0)) {
            self->commands.push({kNoteOff, channel, data1, 0, 0.0f});
        } else if (command == 0xB0) {
            self->commands.push({kControlChange, channel, data1, data2, 0.0f});
        }
    }

    void initializeAudioBackend() {
        const PaError result = Pa_Initialize();
        portAudioInitialized = result == paNoError;
        if (!portAudioInitialized) {
            setStatus(L"PortAudio unavailable; WinMM output remains available");
        }
    }

    static std::wstring wideFromUtf8(const char* text) {
        if (text == nullptr || *text == '\0')
            return {};
        const int required = MultiByteToWideChar(CP_UTF8, 0, text, -1, nullptr, 0);
        if (required <= 1)
            return {};
        std::wstring result(static_cast<size_t>(required), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, text, -1, result.data(), required);
        result.resize(static_cast<size_t>(required - 1));
        return result;
    }

    PaHostApiTypeId currentHostApiType() const {
        switch (currentAudioDriver) {
            case AudioDriver::WasapiShared:
            case AudioDriver::WasapiExclusive:
                return paWASAPI;
            case AudioDriver::Asio:
                return paASIO;
            case AudioDriver::WinMM:
            default:
                return paMME;
        }
    }

    bool hostApiAvailable(PaHostApiTypeId type) const {
        return portAudioInitialized && Pa_HostApiTypeIdToHostApiIndex(type) >= 0;
    }

    const wchar_t* audioDriverLabel() const {
        switch (currentAudioDriver) {
            case AudioDriver::WasapiShared: return L"WASAPI Shared";
            case AudioDriver::WasapiExclusive: return L"WASAPI Exclusive";
            case AudioDriver::Asio: return L"ASIO";
            case AudioDriver::WinMM:
            default: return L"WinMM";
        }
    }

    void addAudioDriverOption(AudioDriver driver, const wchar_t* label) {
        const LRESULT item = SendMessageW(audioApiCombo, CB_ADDSTRING, 0,
                                          reinterpret_cast<LPARAM>(label));
        if (item == CB_ERR || item == CB_ERRSPACE)
            return;
        SendMessageW(audioApiCombo, CB_SETITEMDATA, static_cast<WPARAM>(item),
                     static_cast<LPARAM>(driver));
    }

    void refreshAudioApiOptions() {
        SendMessageW(audioApiCombo, CB_RESETCONTENT, 0, 0);
        addAudioDriverOption(AudioDriver::WinMM, L"WinMM");
        if (hostApiAvailable(paWASAPI)) {
            addAudioDriverOption(AudioDriver::WasapiShared, L"WASAPI Shared");
            addAudioDriverOption(AudioDriver::WasapiExclusive, L"WASAPI Exclusive");
        }
#if defined(PA_USE_ASIO)
        if (hostApiAvailable(paASIO))
            addAudioDriverOption(AudioDriver::Asio, L"ASIO");
#endif

        LRESULT selectedItem = CB_ERR;
        const LRESULT count = SendMessageW(audioApiCombo, CB_GETCOUNT, 0, 0);
        for (LRESULT i = 0; i < count; ++i) {
            const auto driver = static_cast<AudioDriver>(SendMessageW(
                audioApiCombo, CB_GETITEMDATA, static_cast<WPARAM>(i), 0));
            if (driver == currentAudioDriver) {
                selectedItem = i;
                break;
            }
        }
        if (selectedItem == CB_ERR) {
            currentAudioDriver = AudioDriver::WinMM;
            selectedItem = 0;
        }
        SendMessageW(audioApiCombo, CB_SETCURSEL, static_cast<WPARAM>(selectedItem), 0);
    }

    const AudioOutputDevice* selectedAudioDevice() const {
        const LRESULT selection = SendMessageW(audioDeviceCombo, CB_GETCURSEL, 0, 0);
        if (selection == CB_ERR || selection < 0 ||
            static_cast<size_t>(selection) >= audioDevices.size())
            return nullptr;
        return &audioDevices[static_cast<size_t>(selection)];
    }

    static PaWasapiStreamInfo makeWasapiStreamInfo(AudioDriver driver) {
        PaWasapiStreamInfo info {};
        info.size = sizeof(info);
        info.hostApiType = paWASAPI;
        info.version = 1;
        // Request MMCSS Pro Audio scheduling for both WASAPI modes. PortAudio
        // only applies threadPriority when the corresponding flag is present.
        info.flags = paWinWasapiThreadPriority;
        if (driver == AudioDriver::WasapiShared)
            info.flags |= paWinWasapiUseAudioClient3;
        if (driver == AudioDriver::WasapiExclusive) {
            info.flags |= paWinWasapiExclusive | paWinWasapiExplicitSampleFormat;
        } else {
            // Shared mode may need Windows PCM auto-conversion when the
            // endpoint mix format differs from the app rate (e.g. 96 kHz).
            info.flags |= paWinWasapiAutoConvert;
        }
        info.threadPriority = eThreadPriorityProAudio;
        info.streamCategory = eAudioCategoryGameMedia;
        info.streamOption = eStreamOptionNone;
        return info;
    }

    PaWasapiStreamInfo makeWasapiStreamInfo() const {
        return makeWasapiStreamInfo(currentAudioDriver);
    }

    static double wasapiSuggestedLatency(AudioDriver driver, int sampleRate,
                                         int framesPerBuffer, double fallback) {
        if (driver == AudioDriver::WasapiExclusive) {
            // Exclusive event mode starts from the requested app period, then
            // lets PortAudio clamp to the device's minimum legal period.
            return 0.0;
        }
        if (driver == AudioDriver::WasapiShared && sampleRate > 0 &&
            framesPerBuffer > 0) {
            // PortAudio's WASAPI Shared backend builds a host buffer from
            // userFrames + max(userFrames, suggestedLatency * sampleRate).
            // One app block requests the smallest two-block host buffer.
            return static_cast<double>(framesPerBuffer) / sampleRate;
        }
        return std::isfinite(fallback) && fallback >= 0.0 ? fallback : 0.0;
    }

    bool isAudioFormatSupported(int sampleRate) const {
        if (currentAudioDriver == AudioDriver::WinMM) {
            WAVEFORMATEX format {};
            format.wFormatTag = WAVE_FORMAT_PCM;
            format.nChannels = 2;
            format.nSamplesPerSec = static_cast<DWORD>(sampleRate);
            format.wBitsPerSample = 16;
            format.nBlockAlign = 4;
            format.nAvgBytesPerSec = static_cast<DWORD>(sampleRate * format.nBlockAlign);
            format.cbSize = 0;
            return waveOutOpen(nullptr, audioDeviceId, &format, 0, 0, WAVE_FORMAT_QUERY)
                == MMSYSERR_NOERROR;
        }

        const AudioOutputDevice* device = selectedAudioDevice();
        if (!portAudioInitialized || device == nullptr ||
            device->portAudioDevice == paNoDevice)
            return false;
        const PaDeviceInfo* deviceInfo = Pa_GetDeviceInfo(device->portAudioDevice);
        if (deviceInfo == nullptr || deviceInfo->maxOutputChannels < 2)
            return false;

        PaStreamParameters output {};
        output.device = device->portAudioDevice;
        output.channelCount = 2;
        output.sampleFormat = paInt16;
        output.suggestedLatency = wasapiSuggestedLatency(
            currentAudioDriver, sampleRate, currentAudioFrames,
            deviceInfo->defaultLowOutputLatency);
#if defined(PA_USE_WASAPI)
        PaWasapiStreamInfo wasapiInfo {};
        if (currentAudioDriver == AudioDriver::WasapiShared ||
            currentAudioDriver == AudioDriver::WasapiExclusive) {
            wasapiInfo = makeWasapiStreamInfo();
            output.hostApiSpecificStreamInfo = &wasapiInfo;
        }
#endif
        return Pa_IsFormatSupported(nullptr, &output, static_cast<double>(sampleRate))
            == paFormatIsSupported;
    }

    void loadAudioSettings() {
        wchar_t appData[MAX_PATH] {};
        const DWORD written = GetEnvironmentVariableW(
            L"APPDATA", appData, static_cast<DWORD>(std::size(appData)));
        if (written > 0 && written < std::size(appData)) {
            std::wstring folder(appData, written);
            folder += L"\\PURE PIANO";
            CreateDirectoryW(folder.c_str(), nullptr);
            settingsFilePath = folder + L"\\settings.ini";
        }
        if (settingsFilePath.empty())
            settingsFilePath = L".\\PUREPIANO.ini";

        wchar_t lastFolder[32768] {};
        GetPrivateProfileStringW(L"Measurement", L"LastFolder",
            L"", lastFolder, static_cast<DWORD>(std::size(lastFolder)),
            settingsFilePath.c_str());
        if (lastFolder[0] != L'\0')
            lastMeasurementFolder = lastFolder;

        wchar_t savedDevice[256] {};
        GetPrivateProfileStringW(L"Audio", L"OutputDevice",
            L"Windows default output", savedDevice,
            static_cast<DWORD>(std::size(savedDevice)), settingsFilePath.c_str());
        preferredAudioDeviceName = savedDevice;

        const int savedDriver = GetPrivateProfileIntW(
            L"Audio", L"Driver", -1, settingsFilePath.c_str());
        if (savedDriver >= static_cast<int>(AudioDriver::WinMM) &&
            savedDriver <= static_cast<int>(AudioDriver::Asio)) {
            currentAudioDriver = static_cast<AudioDriver>(savedDriver);
        } else {
            // Prefer the modern shared Windows audio engine on first launch.
            // refreshAudioApiOptions() falls back to WinMM when WASAPI is absent.
            currentAudioDriver = AudioDriver::WasapiShared;
        }

        const bool wasapiDriver = currentAudioDriver == AudioDriver::WasapiShared ||
                                  currentAudioDriver == AudioDriver::WasapiExclusive;
        const int savedRate = GetPrivateProfileIntW(
            L"Audio", L"SampleRate", -1, settingsFilePath.c_str());
        if (savedRate >= 22050 && savedRate <= 384000)
            currentAudioRate = savedRate;
        else
            currentAudioRate = wasapiDriver ? kDefaultWasapiRate : kDefaultAudioRate;

        const int savedFrames = GetPrivateProfileIntW(
            L"Audio", L"BlockSize", -1, settingsFilePath.c_str());
        if (savedFrames == 0 && currentAudioDriver == AudioDriver::Asio) {
            // ASIO's explicit "Driver default" selection is represented by 0.
            currentAudioFrames = 0;
        } else if (savedFrames >= 32 && savedFrames <= kMaximumPortAudioFrames) {
            currentAudioFrames = savedFrames;
        } else {
            currentAudioFrames = wasapiDriver ? kDefaultWasapiFrames
                : (currentAudioDriver == AudioDriver::Asio
                    ? kDefaultAsioFrames : kDefaultWinMmFrames);
        }
    }

    void saveAudioSettings() const {
        if (settingsFilePath.empty())
            return;
        WritePrivateProfileStringW(L"Audio", L"OutputDevice",
            selectedAudioDeviceName.c_str(), settingsFilePath.c_str());
        if (!lastMeasurementFolder.empty()) {
            WritePrivateProfileStringW(L"Measurement", L"LastFolder",
                lastMeasurementFolder.c_str(), settingsFilePath.c_str());
        }

        wchar_t number[24] {};
        swprintf_s(number, L"%d", static_cast<int>(currentAudioDriver));
        WritePrivateProfileStringW(L"Audio", L"Driver", number, settingsFilePath.c_str());

        swprintf_s(number, L"%d", currentAudioRate);
        WritePrivateProfileStringW(L"Audio", L"SampleRate", number, settingsFilePath.c_str());

        swprintf_s(number, L"%d", currentAudioFrames);
        WritePrivateProfileStringW(L"Audio", L"BlockSize", number, settingsFilePath.c_str());
    }

    void refreshAudioDevices() {
        SendMessageW(audioDeviceCombo, CB_RESETCONTENT, 0, 0);
        audioDevices.clear();
        audioDeviceId = WAVE_MAPPER;
        selectedPortAudioDevice = paNoDevice;

        const auto addWinMmDevice = [this](UINT id, const std::wstring& name) {
            AudioOutputDevice device {};
            device.winmmDeviceId = id;
            device.portAudioDevice = paNoDevice;
            device.name = name;
            const LRESULT item = SendMessageW(audioDeviceCombo, CB_ADDSTRING, 0,
                                               reinterpret_cast<LPARAM>(name.c_str()));
            if (item == CB_ERR || item == CB_ERRSPACE)
                return;
            SendMessageW(audioDeviceCombo, CB_SETITEMDATA, static_cast<WPARAM>(item),
                         static_cast<LPARAM>(audioDevices.size()));
            audioDevices.push_back(std::move(device));
        };

        if (currentAudioDriver == AudioDriver::WinMM) {
            addWinMmDevice(WAVE_MAPPER, L"Windows default output");
            const UINT count = waveOutGetNumDevs();
            for (UINT i = 0; i < count; ++i) {
                WAVEOUTCAPSW caps {};
                if (waveOutGetDevCapsW(static_cast<UINT_PTR>(i), &caps, sizeof(caps))
                    == MMSYSERR_NOERROR)
                    addWinMmDevice(i, caps.szPname);
            }
        } else if (portAudioInitialized) {
            const PaHostApiIndex hostIndex = Pa_HostApiTypeIdToHostApiIndex(currentHostApiType());
            const PaHostApiInfo* hostInfo = hostIndex >= 0 ? Pa_GetHostApiInfo(hostIndex) : nullptr;
            const PaDeviceIndex defaultDevice = hostInfo != nullptr
                                                    ? hostInfo->defaultOutputDevice : paNoDevice;
            const PaDeviceIndex deviceCount = Pa_GetDeviceCount();
            const auto addPortAudioDevice = [this](PaDeviceIndex id, bool isDefault) {
                const PaDeviceInfo* info = Pa_GetDeviceInfo(id);
                if (info == nullptr || info->maxOutputChannels < 2)
                    return;
                const std::wstring deviceName = wideFromUtf8(info->name);
                const std::wstring displayName = isDefault
                    ? (L"Default: " + deviceName) : deviceName;
                const LRESULT item = SendMessageW(audioDeviceCombo, CB_ADDSTRING, 0,
                                                   reinterpret_cast<LPARAM>(displayName.c_str()));
                if (item == CB_ERR || item == CB_ERRSPACE)
                    return;
                AudioOutputDevice device {};
                device.portAudioDevice = id;
                device.name = displayName;
                SendMessageW(audioDeviceCombo, CB_SETITEMDATA, static_cast<WPARAM>(item),
                             static_cast<LPARAM>(audioDevices.size()));
                audioDevices.push_back(std::move(device));
            };

            if (defaultDevice >= 0)
                addPortAudioDevice(defaultDevice, true);
            if (deviceCount > 0) {
                for (PaDeviceIndex i = 0; i < deviceCount; ++i) {
                    const PaDeviceInfo* info = Pa_GetDeviceInfo(i);
                    if (info == nullptr || info->hostApi != hostIndex ||
                        info->maxOutputChannels < 2 || i == defaultDevice)
                        continue;
                    addPortAudioDevice(i, false);
                }
            }
        }

        if (audioDevices.empty()) {
            const wchar_t* unavailable = currentAudioDriver == AudioDriver::Asio
                ? L"No ASIO output device" : L"No compatible output device";
            const LRESULT item = SendMessageW(audioDeviceCombo, CB_ADDSTRING, 0,
                                               reinterpret_cast<LPARAM>(unavailable));
            if (item != CB_ERR && item != CB_ERRSPACE)
                SendMessageW(audioDeviceCombo, CB_SETCURSEL, static_cast<WPARAM>(item), 0);
            EnableWindow(audioDeviceCombo, FALSE);
            EnableWindow(sampleRateCombo, FALSE);
            EnableWindow(bufferSizeCombo, FALSE);
            selectedAudioDeviceName = unavailable;
            refreshBufferSizes();
            updateAudioInfo();
            return;
        }

        EnableWindow(audioDeviceCombo, TRUE);
        EnableWindow(sampleRateCombo, TRUE);
        EnableWindow(bufferSizeCombo, TRUE);

        LRESULT selectedItem = 0;
        for (size_t i = 0; i < audioDevices.size(); ++i) {
            if (audioDevices[i].name == preferredAudioDeviceName) {
                selectedItem = static_cast<LRESULT>(i);
                break;
            }
        }
        SendMessageW(audioDeviceCombo, CB_SETCURSEL, static_cast<WPARAM>(selectedItem), 0);
        const auto& selected = audioDevices[static_cast<size_t>(selectedItem)];
        audioDeviceId = selected.winmmDeviceId;
        selectedPortAudioDevice = selected.portAudioDevice;
        selectedAudioDeviceName = selected.name;
        preferredAudioDeviceName = selectedAudioDeviceName;
        refreshSampleRates();
        refreshBufferSizes();
        updateAudioInfo();
    }

    void refreshSampleRates() {
        SendMessageW(sampleRateCombo, CB_RESETCONTENT, 0, 0);
        const std::array<int, 10> rates = {22050, 32000, 44100, 48000, 88200, 96000, 176400, 192000, 352800, 384000};
        std::vector<int> supportedRates;
        for (const int rate : rates) {
            if (!isAudioFormatSupported(rate))
                continue;
            wchar_t label[32] {};
            swprintf_s(label, L"%d Hz", rate);
            const LRESULT item = SendMessageW(sampleRateCombo, CB_ADDSTRING, 0,
                                              reinterpret_cast<LPARAM>(label));
            if (item == CB_ERR || item == CB_ERRSPACE)
                continue;
            SendMessageW(sampleRateCombo, CB_SETITEMDATA, static_cast<WPARAM>(item),
                         static_cast<LPARAM>(rate));
            supportedRates.push_back(rate);
        }

        if (supportedRates.empty()) {
            currentAudioRate = kDefaultAudioRate;
            SendMessageW(sampleRateCombo, CB_SETCURSEL, static_cast<WPARAM>(-1), 0);
            return;
        }

        const auto preferred = std::find(supportedRates.begin(), supportedRates.end(),
                                         currentAudioRate);
        currentAudioRate = preferred != supportedRates.end()
                               ? *preferred
                               : (std::find(supportedRates.begin(), supportedRates.end(),
                                            kDefaultAudioRate) != supportedRates.end()
                                      ? kDefaultAudioRate : supportedRates.front());
        for (LRESULT i = 0; i < static_cast<LRESULT>(supportedRates.size()); ++i) {
            const int rate = static_cast<int>(SendMessageW(
                sampleRateCombo, CB_GETITEMDATA, static_cast<WPARAM>(i), 0));
            if (rate == currentAudioRate) {
                SendMessageW(sampleRateCombo, CB_SETCURSEL, static_cast<WPARAM>(i), 0);
                break;
            }
        }
    }

    void refreshBufferSizes() {
        SendMessageW(bufferSizeCombo, CB_RESETCONTENT, 0, 0);
        if (currentAudioDriver != AudioDriver::WinMM &&
            selectedPortAudioDevice == paNoDevice) {
            const LRESULT item = SendMessageW(bufferSizeCombo, CB_ADDSTRING, 0,
                reinterpret_cast<LPARAM>(L"No output device"));
            if (item != CB_ERR && item != CB_ERRSPACE)
                SendMessageW(bufferSizeCombo, CB_SETCURSEL, static_cast<WPARAM>(item), 0);
            EnableWindow(bufferSizeCombo, FALSE);
            return;
        }
        std::vector<int> sizes;
        const std::array<int, 5> commonSizes = {128, 256, 512, 1024, 2048};
        const bool asioDriver = currentAudioDriver == AudioDriver::Asio;
        if (asioDriver) {
#if defined(PA_USE_ASIO)
            long minimum = 0, maximum = 0, preferred = 0, granularity = 0;
            if (selectedPortAudioDevice != paNoDevice &&
                PaAsio_GetAvailableBufferSizes(selectedPortAudioDevice, &minimum, &maximum,
                                               &preferred, &granularity) == paNoError) {
                sizes = legalAsioBufferSizes(minimum, maximum, preferred, granularity);
            }
#endif
        } else {
            sizes.assign(commonSizes.begin(), commonSizes.end());
        }

        // If the ASIO driver cannot report its legal values, ask PortAudio to
        // use the driver's own default rather than offering guessed sizes.
        if (asioDriver && sizes.empty())
            sizes.push_back(0);
        std::sort(sizes.begin(), sizes.end());
        sizes.erase(std::unique(sizes.begin(), sizes.end()), sizes.end());

        for (const int frames : sizes) {
            wchar_t label[40] {};
            if (frames == 0 && asioDriver)
                swprintf_s(label, L"Driver default");
            else
                swprintf_s(label, L"%d samples", frames);
            const LRESULT item = SendMessageW(bufferSizeCombo, CB_ADDSTRING, 0,
                                              reinterpret_cast<LPARAM>(label));
            if (item == CB_ERR || item == CB_ERRSPACE)
                continue;
            SendMessageW(bufferSizeCombo, CB_SETITEMDATA, static_cast<WPARAM>(item),
                         static_cast<LPARAM>(frames));
        }

        if (sizes.empty())
            return;
        if (std::find(sizes.begin(), sizes.end(), currentAudioFrames) == sizes.end()) {
            const int preferredFrames =
                currentAudioDriver == AudioDriver::Asio ? kDefaultAsioFrames
                : currentAudioDriver == AudioDriver::WinMM ? kDefaultWinMmFrames
                : kDefaultWasapiFrames;
            const auto recommended = std::find(
                sizes.begin(), sizes.end(), preferredFrames);
            currentAudioFrames = recommended != sizes.end()
                ? *recommended : sizes.front();
        }
        for (LRESULT i = 0; i < static_cast<LRESULT>(sizes.size()); ++i) {
            const int frames = static_cast<int>(SendMessageW(
                bufferSizeCombo, CB_GETITEMDATA, static_cast<WPARAM>(i), 0));
            if (frames == currentAudioFrames) {
                SendMessageW(bufferSizeCombo, CB_SETCURSEL, static_cast<WPARAM>(i), 0);
                break;
            }
        }
        EnableWindow(bufferSizeCombo, TRUE);
    }

    void updateAudioInfo() {
        if (audioInfoLabel == nullptr)
            return;
        wchar_t info[224] {};
        const double blockMs = currentAudioRate > 0 && currentAudioFrames > 0
            ? 1000.0 * currentAudioFrames / currentAudioRate : 0.0;
        if (currentAudioDriver == AudioDriver::WinMM) {
            const double queuedMs = blockMs * kAudioBufferCount;
            swprintf_s(info, L"%d fr | %.2f ms | %d queued (%.1f ms)",
                       currentAudioFrames, blockMs, kAudioBufferCount, queuedMs);
        } else {
            double outputLatencyMs = 0.0;
            double cpuLoadPercent = 0.0;
            if (paStream != nullptr) {
                const PaStreamInfo* streamInfo = Pa_GetStreamInfo(paStream);
                if (streamInfo != nullptr)
                    outputLatencyMs = streamInfo->outputLatency * 1000.0;
                const double cpuLoad = Pa_GetStreamCpuLoad(paStream);
                if (std::isfinite(cpuLoad) && cpuLoad > 0.0)
                    cpuLoadPercent = cpuLoad * 100.0;
            }
            const unsigned long underflows =
                audioUnderflowCount.load(std::memory_order_relaxed);
            if (currentAudioDriver == AudioDriver::Asio && currentAudioFrames == 0) {
                swprintf_s(info, L"Driver default | %.1f ms | CPU %.0f%% | x%lu",
                           outputLatencyMs, cpuLoadPercent, underflows);
            } else {
#if defined(PA_USE_WASAPI)
                unsigned int hostInputFrames = 0, hostOutputFrames = 0;
                if ((currentAudioDriver == AudioDriver::WasapiShared ||
                     currentAudioDriver == AudioDriver::WasapiExclusive) &&
                    paStream != nullptr &&
                    PaWasapi_GetFramesPerHostBuffer(paStream, &hostInputFrames,
                                                    &hostOutputFrames) == paNoError &&
                    hostOutputFrames > 0) {
                    swprintf_s(info, L"%d/%d fr | %.1f ms | CPU %.0f%% | x%lu",
                               currentAudioFrames, hostOutputFrames,
                               outputLatencyMs, cpuLoadPercent, underflows);
                } else
#endif
                {
                    swprintf_s(info, L"%d fr | %.2f ms | %.1f ms out | CPU %.0f%% | x%lu",
                               currentAudioFrames, blockMs, outputLatencyMs,
                               cpuLoadPercent, underflows);
                }
            }
        }
        SetWindowTextW(audioInfoLabel, info);
    }

    void refreshAudioDeviceList() {
        preferredAudioDeviceName = selectedAudioDeviceName;
        releaseAllNotes();
        stopAudio();

        // PortAudio caches Windows endpoints when initialized. Reinitialize it
        // after REFRESH so newly connected/disconnected WASAPI and ASIO devices
        // are reflected in the selectors.
        if (portAudioInitialized) {
            Pa_Terminate();
            portAudioInitialized = false;
        }
        initializeAudioBackend();
        refreshAudioApiOptions();
        refreshAudioDevices();
        renderer->prepare(currentAudioRate);
        updateAudioInfo();
        startAudio();
    }

    void changeAudioDriver() {
        const LRESULT selection = SendMessageW(audioApiCombo, CB_GETCURSEL, 0, 0);
        if (selection == CB_ERR)
            return;
        const auto nextDriver = static_cast<AudioDriver>(SendMessageW(
            audioApiCombo, CB_GETITEMDATA, static_cast<WPARAM>(selection), 0));
        if (nextDriver == currentAudioDriver)
            return;
        preferredAudioDeviceName = selectedAudioDeviceName;
        releaseAllNotes();
        stopAudio();
        currentAudioDriver = nextDriver;
        refreshAudioDevices();
        renderer->prepare(currentAudioRate);
        updateAudioInfo();
        startAudio();
    }

    void changeAudioDevice() {
        const LRESULT selection = SendMessageW(audioDeviceCombo, CB_GETCURSEL, 0, 0);
        if (selection == CB_ERR || selection < 0 ||
            static_cast<size_t>(selection) >= audioDevices.size())
            return;
        const auto& selected = audioDevices[static_cast<size_t>(selection)];
        audioDeviceId = selected.winmmDeviceId;
        selectedPortAudioDevice = selected.portAudioDevice;
        selectedAudioDeviceName = selected.name;
        stopAudio();
        refreshSampleRates();
        refreshBufferSizes();
        restartAudio(currentAudioRate, currentAudioFrames);
    }

    void changeSampleRate() {
        const LRESULT selection = SendMessageW(sampleRateCombo, CB_GETCURSEL, 0, 0);
        if (selection == CB_ERR)
            return;
        const int rate = static_cast<int>(SendMessageW(
            sampleRateCombo, CB_GETITEMDATA, static_cast<WPARAM>(selection), 0));
        if (rate <= 0 || rate == currentAudioRate)
            return;
        restartAudio(rate, currentAudioFrames);
    }

    void changeBufferSize() {
        const LRESULT selection = SendMessageW(bufferSizeCombo, CB_GETCURSEL, 0, 0);
        if (selection == CB_ERR)
            return;
        const int frames = static_cast<int>(SendMessageW(
            bufferSizeCombo, CB_GETITEMDATA, static_cast<WPARAM>(selection), 0));
        if (frames == currentAudioFrames)
            return;
        if (currentAudioDriver == AudioDriver::WinMM) {
            if (frames < 32 || frames > kMaximumAudioFrames)
                return;
        } else {
            if (frames < 0 || frames > kMaximumPortAudioFrames ||
                (frames == 0 && currentAudioDriver != AudioDriver::Asio))
                return;
        }
        restartAudio(currentAudioRate, frames);
    }

    void restartAudio(int newSampleRate, int newBlockFrames) {
        releaseAllNotes();
        stopAudio();
        currentAudioRate = newSampleRate;
        currentAudioFrames = newBlockFrames;
        renderer->prepare(currentAudioRate);
        updateAudioInfo();
        startAudio();
        if (hwnd != nullptr)
            InvalidateRect(hwnd, nullptr, FALSE);
    }

    static int portAudioCallback(const void*, void* outputBuffer,
                                 unsigned long frameCount,
                                 const PaStreamCallbackTimeInfo*,
                                 PaStreamCallbackFlags callbackFlags, void* userData) {
        auto* self = static_cast<App*>(userData);
        if (self == nullptr || outputBuffer == nullptr)
            return paContinue;
        if ((callbackFlags & paOutputUnderflow) != 0)
            self->audioUnderflowCount.fetch_add(1, std::memory_order_relaxed);
        auto* output = static_cast<short*>(outputBuffer);
        if (!self->audioRunning.load(std::memory_order_acquire)) {
            ZeroMemory(output, static_cast<SIZE_T>(frameCount) * 2u * sizeof(short));
            return paContinue;
        }
        if (frameCount > static_cast<unsigned long>(0x7fffffff)) {
            ZeroMemory(output, static_cast<SIZE_T>(frameCount) * 2u * sizeof(short));
            return paAbort;
        }
        self->renderer->renderPcm16(output, static_cast<int>(frameCount));
        return paContinue;
    }

    void startPortAudio() {
        if (!portAudioInitialized || selectedPortAudioDevice == paNoDevice) {
            audioError.store(MMSYSERR_BADDEVICEID);
            setStatus(L"No available output device for the selected audio driver");
            return;
        }
        const PaDeviceInfo* deviceInfo = Pa_GetDeviceInfo(selectedPortAudioDevice);
        if (deviceInfo == nullptr || deviceInfo->maxOutputChannels < 2) {
            audioError.store(MMSYSERR_BADDEVICEID);
            setStatus(L"The selected audio device is no longer available");
            return;
        }

        audioUnderflowCount.store(0, std::memory_order_relaxed);
        reportedAudioUnderflows = 0;
        PaStreamParameters output {};
        output.device = selectedPortAudioDevice;
        output.channelCount = 2;
        output.sampleFormat = paInt16;
        output.suggestedLatency = wasapiSuggestedLatency(
            currentAudioDriver, currentAudioRate, currentAudioFrames,
            deviceInfo->defaultLowOutputLatency);
#if defined(PA_USE_WASAPI)
        if (currentAudioDriver == AudioDriver::WasapiShared ||
            currentAudioDriver == AudioDriver::WasapiExclusive) {
            activeWasapiStreamInfo = makeWasapiStreamInfo();
            output.hostApiSpecificStreamInfo = &activeWasapiStreamInfo;
        }
#endif
        const unsigned long framesPerBuffer = currentAudioFrames > 0
            ? static_cast<unsigned long>(currentAudioFrames)
            : paFramesPerBufferUnspecified;
        PaError result = Pa_OpenStream(&paStream, nullptr, &output,
                                       static_cast<double>(currentAudioRate),
                                       framesPerBuffer,
                                       paNoFlag, portAudioCallback, this);
        if (result != paNoError) {
            paStream = nullptr;
            audioError.store(static_cast<MMRESULT>(result));
            setStatus(wideFromUtf8(Pa_GetErrorText(result)).c_str());
            return;
        }

        audioRunning.store(true, std::memory_order_release);
        result = Pa_StartStream(paStream);
        if (result != paNoError) {
            audioRunning.store(false, std::memory_order_release);
            Pa_CloseStream(paStream);
            paStream = nullptr;
            audioError.store(static_cast<MMRESULT>(result));
            setStatus(wideFromUtf8(Pa_GetErrorText(result)).c_str());
            return;
        }

        audioError.store(MMSYSERR_NOERROR);
        wchar_t status[256] {};
        swprintf_s(status, L"Audio ready | %ls | %ls | %d Hz",
                   audioDriverLabel(), selectedAudioDeviceName.c_str(), currentAudioRate);
        setStatus(status);
        updateAudioInfo();
        preferredAudioDeviceName = selectedAudioDeviceName;
        saveAudioSettings();
    }

    void startAudio() {
        audioError.store(MMSYSERR_NOERROR);
        if (currentAudioDriver != AudioDriver::WinMM) {
            startPortAudio();
            return;
        }
        if (audioBufferEvent == nullptr) {
            audioError.store(MMSYSERR_NOMEM);
            setStatus(L"Could not initialize audio event");
            return;
        }
        ResetEvent(audioBufferEvent);

        WAVEFORMATEX format {};
        format.wFormatTag = WAVE_FORMAT_PCM;
        format.nChannels = 2;
        format.nSamplesPerSec = static_cast<DWORD>(currentAudioRate);
        format.wBitsPerSample = 16;
        format.nBlockAlign = 4;
        format.nAvgBytesPerSec = static_cast<DWORD>(currentAudioRate * format.nBlockAlign);
        format.cbSize = 0;

        const MMRESULT openResult = waveOutOpen(&waveOut, audioDeviceId, &format,
            reinterpret_cast<DWORD_PTR>(waveOutCallback),
            reinterpret_cast<DWORD_PTR>(this), CALLBACK_FUNCTION);
        if (openResult != MMSYSERR_NOERROR) {
            waveOut = nullptr;
            audioError.store(openResult);
            setStatus(L"Could not open Windows audio output");
            return;
        }

        for (auto& buffer : audioBuffers) {
            buffer.header = {};
            buffer.header.lpData = reinterpret_cast<LPSTR>(buffer.samples.data());
            buffer.header.dwBufferLength = static_cast<DWORD>(
                currentAudioFrames * format.nBlockAlign);
            const MMRESULT prepareResult = waveOutPrepareHeader(
                waveOut, &buffer.header, sizeof(buffer.header));
            if (prepareResult != MMSYSERR_NOERROR) {
                audioError.store(prepareResult);
                stopAudio();
                setStatus(L"Could not prepare Windows audio buffer");
                return;
            }
            ++preparedBufferCount;
        }

        audioRunning.store(true);
        for (auto& buffer : audioBuffers) {
            submitBuffer(buffer);
            if (!audioRunning.load())
                break;
        }

        if (audioError.load() != MMSYSERR_NOERROR) {
            stopAudio();
            setStatus(L"Could not queue Windows audio output");
            return;
        }

        try {
            audioWorker = std::thread(&App::audioWorkerLoop, this);
        } catch (...) {
            audioError.store(MMSYSERR_NOMEM);
            stopAudio();
            setStatus(L"Could not start the audio worker");
            return;
        }

        wchar_t status[256] {};
        swprintf_s(status, L"Audio ready | %ls | %d Hz",
                   selectedAudioDeviceName.c_str(), currentAudioRate);
        setStatus(status);
        updateAudioInfo();
        preferredAudioDeviceName = selectedAudioDeviceName;
        saveAudioSettings();
    }

    static void CALLBACK waveOutCallback(HWAVEOUT, UINT message, DWORD_PTR instance,
                                         DWORD_PTR parameter1, DWORD_PTR) {
        if (message != WOM_DONE)
            return;
        auto* self = reinterpret_cast<App*>(instance);
        auto* completedHeader = reinterpret_cast<WAVEHDR*>(parameter1);
        if (self == nullptr || completedHeader == nullptr)
            return;

        for (auto& buffer : self->audioBuffers) {
            if (&buffer.header == completedHeader) {
                buffer.ready.store(true, std::memory_order_release);
                if (self->audioBufferEvent != nullptr)
                    SetEvent(self->audioBufferEvent);
                return;
            }
        }
    }

    void audioWorkerLoop() {
        // Register the render worker with Windows MMCSS so audio work receives
        // deadline-aware scheduling without raising the whole process priority.
        // Fall back to a modest thread priority if the Pro Audio task is unavailable.
        DWORD taskIndex = 0;
        HANDLE mmcssHandle = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIndex);
        if (mmcssHandle != nullptr) {
            AvSetMmThreadPriority(mmcssHandle, AVRT_PRIORITY_HIGH);
        } else {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
        }

        while (audioRunning.load()) {
            const DWORD waitResult = WaitForSingleObject(audioBufferEvent, INFINITE);
            if (waitResult != WAIT_OBJECT_0) {
                audioError.store(MMSYSERR_ERROR);
                audioRunning.store(false);
                break;
            }

            if (!audioRunning.load())
                break;

            for (auto& buffer : audioBuffers) {
                if (!audioRunning.load())
                    break;
                if (buffer.ready.exchange(false, std::memory_order_acq_rel))
                    submitBuffer(buffer);
            }
        }

        if (mmcssHandle != nullptr)
            AvRevertMmThreadCharacteristics(mmcssHandle);
    }

    void submitBuffer(AudioBuffer& buffer) {
        if (!audioRunning.load() || waveOut == nullptr)
            return;
        renderer->renderPcm16(buffer.samples.data(), currentAudioFrames);
        const MMRESULT result = waveOutWrite(waveOut, &buffer.header, sizeof(buffer.header));
        if (result != MMSYSERR_NOERROR) {
            audioError.store(result);
            audioRunning.store(false);
            if (audioBufferEvent != nullptr)
                SetEvent(audioBufferEvent);
        }
    }

    void stopAudio() {
        audioRunning.store(false);
        if (audioBufferEvent != nullptr)
            SetEvent(audioBufferEvent);
        if (audioWorker.joinable())
            audioWorker.join();

        if (paStream != nullptr) {
            const PaError active = Pa_IsStreamActive(paStream);
            if (active == 1)
                Pa_StopStream(paStream);
            else if (active < 0)
                Pa_AbortStream(paStream);
            // A stream that is already stopped can be closed directly.
            Pa_CloseStream(paStream);
            paStream = nullptr;
        }

        if (waveOut != nullptr) {
            waveOutReset(waveOut);
            for (int i = 0; i < preparedBufferCount; ++i) {
                auto& buffer = audioBuffers[static_cast<size_t>(i)];
                waveOutUnprepareHeader(waveOut, &buffer.header, sizeof(WAVEHDR));
                buffer.ready.store(false, std::memory_order_relaxed);
            }
            preparedBufferCount = 0;
            waveOutClose(waveOut);
            waveOut = nullptr;
        }
    }

    void drawPanel(HDC dc, const RECT& rect, COLORREF fillColor,
                   COLORREF borderColor, int radius) {
        if (fillColor == RGB(24, 33, 45) && borderColor == RGB(48, 66, 82) &&
            panelBrush != nullptr && panelBorderPen != nullptr) {
            HGDIOBJ oldBrush = SelectObject(dc, panelBrush);
            HGDIOBJ oldPen = SelectObject(dc, panelBorderPen);
            RoundRect(dc, rect.left, rect.top, rect.right, rect.bottom, radius, radius);
            SelectObject(dc, oldBrush);
            SelectObject(dc, oldPen);
            return;
        }
        HBRUSH brush = CreateSolidBrush(fillColor);
        HPEN pen = CreatePen(PS_SOLID, 1, borderColor);
        HGDIOBJ oldBrush = SelectObject(dc, brush);
        HGDIOBJ oldPen = SelectObject(dc, pen);
        RoundRect(dc, rect.left, rect.top, rect.right, rect.bottom, radius, radius);
        SelectObject(dc, oldBrush);
        SelectObject(dc, oldPen);
        DeleteObject(pen);
        DeleteObject(brush);
    }

    void drawText(HDC dc, const wchar_t* text, const RECT& rect, COLORREF color,
                  HFONT font, UINT format) {
        const int oldMode = SetBkMode(dc, TRANSPARENT);
        const COLORREF oldColor = SetTextColor(dc, color);
        HGDIOBJ oldFont = nullptr;
        if (font != nullptr)
            oldFont = SelectObject(dc, font);
        RECT drawRect = rect;
        DrawTextW(dc, text, -1, &drawRect, format);
        if (oldFont != nullptr)
            SelectObject(dc, oldFont);
        SetTextColor(dc, oldColor);
        SetBkMode(dc, oldMode);
    }

    void drawFeature(HDC dc, const RECT& rect, const wchar_t* heading,
                     const wchar_t* detail) {
        drawPanel(dc, rect, RGB(34, 42, 54), RGB(57, 70, 87), 10);
        drawText(dc, heading, RECT{rect.left + 13, rect.top + 13,
                                  rect.right - 13, rect.top + 36},
                 RGB(128, 174, 218), sectionFont, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
        drawText(dc, detail, RECT{rect.left + 13, rect.top + 46,
                                  rect.right - 13, rect.bottom - 12},
                 RGB(205, 214, 225), bodyFont, DT_LEFT | DT_TOP | DT_WORDBREAK);
    }

    bool drawOwnerItem(const DRAWITEMSTRUCT& item) {
        if (item.CtlType == ODT_COMBOBOX) {
            if (item.CtlID == 2101 || item.CtlID == kAudioApiComboId ||
                item.CtlID == kAudioDeviceComboId || item.CtlID == kSampleRateComboId ||
                item.CtlID == kBufferSizeComboId) {
                drawComboItem(item);
                return true;
            }
        } else if (item.CtlType == ODT_BUTTON) {
            if (item.CtlID == kRefreshAudioButtonId) {
                drawRefreshButton(item);
                return true;
            }
            if (item.CtlID == 2202) {
                drawSoftPedalButton(item);
                return true;
            }
        }
        return false;
    }

    void drawComboItem(const DRAWITEMSTRUCT& item) {
        HDC dc = item.hDC;
        RECT rect = item.rcItem;
        const bool editField = (item.itemState & ODS_COMBOBOXEDIT) != 0 ||
                               item.itemID == static_cast<UINT>(-1);
        const bool selected = (item.itemState & ODS_SELECTED) != 0;
        const int index = item.itemID == static_cast<UINT>(-1)
                              ? static_cast<int>(SendMessageW(item.hwndItem, CB_GETCURSEL, 0, 0))
                              : static_cast<int>(item.itemID);

        std::wstring label;
        if (index >= 0) {
            const LRESULT length = SendMessageW(item.hwndItem, CB_GETLBTEXTLEN,
                                                static_cast<WPARAM>(index), 0);
            if (length >= 0 && length < 1024) {
                std::vector<wchar_t> buffer(static_cast<size_t>(length) + 1, L'\0');
                SendMessageW(item.hwndItem, CB_GETLBTEXT, static_cast<WPARAM>(index),
                             reinterpret_cast<LPARAM>(buffer.data()));
                label.assign(buffer.data());
            }
        }
        if (label.empty() && editField)
            label = L"Select an option";

        if (editField) {
            drawPanel(dc, rect, RGB(27, 38, 49),
                      (item.itemState & ODS_FOCUS) ? RGB(100, 214, 188) : RGB(58, 77, 92), 7);
            RECT textRect {rect.left + 12, rect.top + 1, rect.right - 30, rect.bottom - 1};
            drawText(dc, label.c_str(), textRect, RGB(239, 243, 248),
                     bodyFont, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
            const int cx = rect.right - 16;
            const int cy = (rect.top + rect.bottom) / 2 + 1;
            POINT arrow[3] = {{cx - 4, cy - 2}, {cx + 4, cy - 2}, {cx, cy + 3}};
            HBRUSH arrowBrush = CreateSolidBrush(RGB(164, 185, 207));
            HGDIOBJ oldBrush = SelectObject(dc, arrowBrush);
            HGDIOBJ oldPen = SelectObject(dc, GetStockObject(NULL_PEN));
            Polygon(dc, arrow, 3);
            SelectObject(dc, oldBrush);
            SelectObject(dc, oldPen);
            DeleteObject(arrowBrush);
        } else {
            HBRUSH rowBrush = CreateSolidBrush(selected
                ? RGB(39, 63, 70) : RGB(21, 29, 39));
            FillRect(dc, &rect, rowBrush);
            DeleteObject(rowBrush);
            if (selected) {
                RECT accent {rect.left, rect.top + 4, rect.left + 3, rect.bottom - 4};
                HBRUSH accentBrush = CreateSolidBrush(RGB(76, 202, 177));
                FillRect(dc, &accent, accentBrush);
                DeleteObject(accentBrush);
            }
            RECT textRect {rect.left + 12, rect.top, rect.right - 10, rect.bottom};
            drawText(dc, label.c_str(), textRect,
                     selected ? RGB(248, 250, 253) : RGB(211, 220, 231),
                     bodyFont, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
        }
    }

    void drawRefreshButton(const DRAWITEMSTRUCT& item) {
        const bool pressed = (item.itemState & ODS_SELECTED) != 0;
        const bool disabled = (item.itemState & ODS_DISABLED) != 0;
        const COLORREF fill = disabled ? RGB(38, 49, 59)
            : (pressed ? RGB(34, 98, 88) : RGB(40, 126, 112));
        drawPanel(item.hDC, item.rcItem, fill,
                  disabled ? RGB(58, 73, 86) : RGB(88, 180, 158), 8);
        drawText(item.hDC, L"\x21BB", item.rcItem,
                 RGB(248, 252, 253), valueFont,
                 DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }

    void drawSoftPedalButton(const DRAWITEMSTRUCT& item) {
        const bool pressed = (item.itemState & ODS_SELECTED) != 0;
        RECT box {item.rcItem.left + 2, item.rcItem.top + 6,
                  item.rcItem.left + 20, item.rcItem.top + 24};
        drawPanel(item.hDC, box, softPedalEnabled ? RGB(40, 126, 112) : RGB(27, 38, 49),
                  softPedalEnabled ? RGB(100, 214, 188) : RGB(58, 77, 92), 4);
        if (softPedalEnabled) {
            HPEN checkPen = CreatePen(PS_SOLID, 2, RGB(250, 252, 255));
            HGDIOBJ oldPen = SelectObject(item.hDC, checkPen);
            MoveToEx(item.hDC, box.left + 4, box.top + 9, nullptr);
            LineTo(item.hDC, box.left + 8, box.top + 13);
            LineTo(item.hDC, box.left + 15, box.top + 5);
            SelectObject(item.hDC, oldPen);
            DeleteObject(checkPen);
        }
        RECT label {item.rcItem.left + 27, item.rcItem.top,
                    item.rcItem.right, item.rcItem.bottom};
        drawText(item.hDC, L"Soft pedal", label,
                 pressed ? RGB(154, 194, 230) : RGB(220, 228, 237),
                 bodyFont, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    }

    void paint() {
        PAINTSTRUCT ps {};
        HDC dc = BeginPaint(hwnd, &ps);
        RECT client {};
        GetClientRect(hwnd, &client);

        FillRect(dc, &client, backgroundBrush != nullptr
            ? backgroundBrush : reinterpret_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));

        const RECT headerPanel {14, 10, client.right - 14, 68};
        const RECT audioPanel {14, 76, client.right - 14, 174};
        const RECT tonePanel {14, 182, client.right - 14, 414};
        const RECT keyboardPanel {14, 423, client.right - 14, client.bottom - 6};
        drawPanel(dc, headerPanel, RGB(24, 33, 45), RGB(48, 66, 82), 12);
        drawPanel(dc, audioPanel, RGB(24, 33, 45), RGB(48, 66, 82), 12);
        drawPanel(dc, tonePanel, RGB(24, 33, 45), RGB(48, 66, 82), 12);
        drawPanel(dc, keyboardPanel, RGB(24, 33, 45), RGB(48, 66, 82), 12);

        RECT accent {24, 21, 28, 55};
        if (accentBrush != nullptr)
            FillRect(dc, &accent, accentBrush);
        drawText(dc, L"PURE PIANO", RECT{40, 15, 290, 44},
                 RGB(241, 246, 250), heroFont, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        drawText(dc, L"MEASURED PIANO ENGINE  /  STEREO",
                 RECT{41, 43, 290, 61}, RGB(132, 154, 172),
                 sectionFont, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

        drawText(dc, L"AUDIO ROUTING", RECT{24, 79, 210, 100},
                 RGB(100, 214, 188), sectionFont, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        drawText(dc, L"DEVICE-SPECIFIC FORMATS  ·  LOW-LATENCY OPTIONS",
                 RECT{510, 79, client.right - 24, 100}, RGB(126, 145, 163),
                 sectionFont, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);

        drawText(dc, L"SOUND DESIGN", RECT{24, 187, 220, 208},
                 RGB(100, 214, 188), sectionFont, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        drawText(dc, L"Adjust the instrument response in real time",
                 RECT{430, 187, client.right - 24, 208}, RGB(126, 145, 163),
                 bodyFont, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);

        drawText(dc, L"88-KEY PLAYING SURFACE",
                 RECT{24, 426, 340, 449}, RGB(100, 214, 188),
                 sectionFont, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        drawText(dc, L"MOUSE  ·  COMPUTER KEYS  ·  MIDI",
                 RECT{client.right - 340, 426, client.right - 24, 449},
                 RGB(126, 145, 163), sectionFont,
                 DT_RIGHT | DT_VCENTER | DT_SINGLELINE);

        drawPianoKeyboard(dc, client);
        EndPaint(hwnd, &ps);
    }

    static bool isWhiteKey(int note) {
        const int pitchClass = note % 12;
        return pitchClass == 0 || pitchClass == 2 || pitchClass == 4 ||
               pitchClass == 5 || pitchClass == 7 || pitchClass == 9 ||
               pitchClass == 11;
    }

    static const std::array<int, 89>& whiteKeyPrefix() {
        static const std::array<int, 89> prefix = [] {
            std::array<int, 89> counts {};
            for (size_t i = 0; i < 88; ++i)
                counts[i + 1] = counts[i] + (isWhiteKey(21 + static_cast<int>(i)) ? 1 : 0);
            return counts;
        }();
        return prefix;
    }

    int whiteKeyCount() const {
        return whiteKeyPrefix()[88];
    }

    static RECT keyboardArea(const RECT& client) {
        // A compact 100-pixel key bed leaves a dedicated octave-label rail.
        const LONG bottom = client.bottom - 37;
        return RECT{24, bottom - 100, client.right - 24, bottom};
    }

    RECT noteRect(int note, const RECT& keyboard) const {
        const int keyIndex = std::clamp(note - 21, 0, 87);
        const int whiteBefore = whiteKeyPrefix()[static_cast<size_t>(keyIndex)];
        const double whiteWidth = static_cast<double>(keyboard.right - keyboard.left) /
                                  static_cast<double>(whiteKeyCount());
        if (isWhiteKey(note)) {
            const LONG left = keyboard.left + static_cast<LONG>(whiteBefore * whiteWidth);
            const LONG right = keyboard.left + static_cast<LONG>((whiteBefore + 1) * whiteWidth);
            return RECT{left, keyboard.top, right, keyboard.bottom};
        }

        const double center = keyboard.left + (whiteBefore - 0.02) * whiteWidth;
        const LONG width = static_cast<LONG>(whiteWidth * 0.62);
        const LONG left = static_cast<LONG>(center - width * 0.5);
        const LONG right = left + width;
        return RECT{left, keyboard.top, right, keyboard.top +
                    static_cast<LONG>((keyboard.bottom - keyboard.top) * 0.62)};
    }

    void drawPianoKeyboard(HDC dc, const RECT& client) {
        const RECT keyboard = keyboardArea(client);
        HGDIOBJ oldPen = SelectObject(dc, keyBorderPen != nullptr
            ? keyBorderPen : GetStockObject(BLACK_PEN));

        for (int note = 21; note <= 108; ++note) {
            if (!isWhiteKey(note))
                continue;
            const RECT rect = noteRect(note, keyboard);
            const bool active = computerHeldNotes[static_cast<size_t>(note)] ||
                                mouseHeldNote == note;
            FillRect(dc, &rect, active ? activeKeyBrush : whiteKeyBrush);
            Rectangle(dc, rect.left, rect.top, rect.right, rect.bottom);
        }
        for (int note = 21; note <= 108; ++note) {
            if (isWhiteKey(note))
                continue;
            const RECT rect = noteRect(note, keyboard);
            const bool active = computerHeldNotes[static_cast<size_t>(note)] ||
                                mouseHeldNote == note;
            FillRect(dc, &rect, active ? activeKeyBrush : blackKeyBrush);
            Rectangle(dc, rect.left, rect.top, rect.right, rect.bottom);
        }

        SelectObject(dc, oldPen);

        SetTextColor(dc, RGB(167, 178, 192));
        const auto drawKeyLabel = [&](int note, const wchar_t* text) {
            const RECT key = noteRect(note, keyboard);
            const LONG center = (key.left + key.right) / 2;
            RECT label {center - 24, keyboard.bottom + 7,
                        center + 24, keyboard.bottom + 28};
            DrawTextW(dc, text, -1, &label,
                      DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        };
        drawKeyLabel(21, L"A0");
        drawKeyLabel(60, L"C4");
        drawKeyLabel(108, L"C8");
    }

    int hitTestPiano(int x, int y) const {
        RECT client {};
        GetClientRect(hwnd, &client);
        const RECT keyboard = keyboardArea(client);
        if (x < keyboard.left || x >= keyboard.right ||
            y < keyboard.top || y >= keyboard.bottom)
            return -1;

        for (int note = 21; note <= 108; ++note) {
            if (isWhiteKey(note))
                continue;
            const RECT rect = noteRect(note, keyboard);
            if (PtInRect(&rect, POINT{x, y}))
                return note;
        }
        for (int note = 21; note <= 108; ++note) {
            if (!isWhiteKey(note))
                continue;
            const RECT rect = noteRect(note, keyboard);
            if (PtInRect(&rect, POINT{x, y}))
                return note;
        }
        return -1;
    }

    void invalidateKeyboard() {
        if (hwnd == nullptr)
            return;
        RECT client {};
        GetClientRect(hwnd, &client);
        RECT dirty = keyboardArea(client);
        dirty.left = std::max<LONG>(0, dirty.left - 2);
        dirty.top = std::max<LONG>(0, dirty.top - 2);
        dirty.right = std::min<LONG>(client.right, dirty.right + 2);
        dirty.bottom = std::min<LONG>(client.bottom, dirty.bottom + 30);
        // Key presses only change the key bed and its octave labels. Avoid
        // repainting the audio selectors and all tone controls for each note.
        InvalidateRect(hwnd, &dirty, FALSE);
    }

    void handleMouseDown(int x, int y) {
        const int note = hitTestPiano(x, y);
        if (note < 0)
            return;
        SetCapture(hwnd);
        mouseHeldNote = note;
        commands.push({kNoteOn, 0, note, 100, 0.0f});
        invalidateKeyboard();
    }

    void handleMouseUp() {
        releaseMouseNote();
        if (GetCapture() == hwnd)
            ReleaseCapture();
    }

    void releaseMouseNote() {
        if (mouseHeldNote >= 0) {
            commands.push({kNoteOff, 0, mouseHeldNote, 0, 0.0f});
            mouseHeldNote = -1;
            if (hwnd != nullptr)
                invalidateKeyboard();
        }
    }

    static int computerKeyNote(WPARAM key) {
        switch (key) {
            case 'Z': return 48; case 'S': return 49; case 'X': return 50;
            case 'D': return 51; case 'C': return 52; case 'V': return 53;
            case 'G': return 54; case 'B': return 55; case 'H': return 56;
            case 'N': return 57; case 'J': return 58; case 'M': return 59;
            case 'Q': return 60; case '2': return 61; case 'W': return 62;
            case '3': return 63; case 'E': return 64; case 'R': return 65;
            case '5': return 66; case 'T': return 67; case '6': return 68;
            case 'Y': return 69; case '7': return 70; case 'U': return 71;
            case 'I': return 72; case '9': return 73; case 'O': return 74;
            case '0': return 75; case 'P': return 76;
            default: return -1;
        }
    }

    void handleKeyDown(WPARAM key, LPARAM flags) {
        if (key == VK_SPACE && (flags & (1LL << 30)) == 0) {
            setSustainDepth(100);
            return;
        }
        const int note = computerKeyNote(key);
        if (note < 21 || note > 108 || computerHeldNotes[static_cast<size_t>(note)])
            return;
        computerHeldNotes[static_cast<size_t>(note)] = true;
        commands.push({kNoteOn, 0, note, 92, 0.0f});
        invalidateKeyboard();
    }

    void handleKeyUp(WPARAM key) {
        if (key == VK_SPACE) {
            setSustainDepth(0);
            return;
        }
        const int note = computerKeyNote(key);
        if (note < 21 || note > 108 || !computerHeldNotes[static_cast<size_t>(note)])
            return;
        computerHeldNotes[static_cast<size_t>(note)] = false;
        commands.push({kNoteOff, 0, note, 0, 0.0f});
        invalidateKeyboard();
    }

    void releaseComputerKeys() {
        for (int note = 21; note <= 108; ++note) {
            if (computerHeldNotes[static_cast<size_t>(note)]) {
                computerHeldNotes[static_cast<size_t>(note)] = false;
                commands.push({kNoteOff, 0, note, 0, 0.0f});
            }
        }
        setSustainDepth(0);
        invalidateKeyboard();
    }

    void releaseAllNotes() {
        releaseMouseNote();
        releaseComputerKeys();
        for (int channel = 0; channel < 16; ++channel)
            commands.push({kControlChange, channel, 123, 0, 0.0f});
    }

public:
    static int wasapiProbeCallback(const void*, void* outputBuffer,
                                   unsigned long frameCount,
                                   const PaStreamCallbackTimeInfo*,
                                   PaStreamCallbackFlags callbackFlags,
                                   void* userData) {
        auto* metrics = static_cast<WasapiProbeMetrics*>(userData);
        if (metrics == nullptr || metrics->renderer == nullptr ||
            outputBuffer == nullptr ||
            frameCount > static_cast<unsigned long>(0x7fffffff))
            return paAbort;
        if ((callbackFlags & paOutputUnderflow) != 0)
            metrics->outputUnderflows.fetch_add(1, std::memory_order_relaxed);
        metrics->renderer->renderPcm16(
            static_cast<short*>(outputBuffer), static_cast<int>(frameCount));
        metrics->callbackCount.fetch_add(1, std::memory_order_relaxed);

        unsigned long minimum = metrics->minimumFrames.load(std::memory_order_relaxed);
        while (frameCount < minimum &&
               !metrics->minimumFrames.compare_exchange_weak(
                   minimum, frameCount, std::memory_order_relaxed)) {}
        unsigned long maximum = metrics->maximumFrames.load(std::memory_order_relaxed);
        while (frameCount > maximum &&
               !metrics->maximumFrames.compare_exchange_weak(
                   maximum, frameCount, std::memory_order_relaxed)) {}
        return paContinue;
    }

    static void writeWasapiProbeReport(const std::string& report) {
        // The CI launches this GUI-subsystem executable headlessly. Persist a
        // compact text report so the workflow can distinguish a real endpoint
        // test from a clean skip when no 96 kHz WASAPI endpoint is available.
        std::ofstream output("wasapi-96k-128-probe.txt",
                             std::ios::out | std::ios::binary | std::ios::trunc);
        if (output)
            output << report << "\n";
    }

    static int runWasapi96k128DeviceProbe(std::string& report) {
#if defined(PA_USE_WASAPI)
        const PaHostApiIndex wasapiIndex = Pa_HostApiTypeIdToHostApiIndex(paWASAPI);
        if (wasapiIndex < 0) {
            report = "SKIPPED: WASAPI host API is unavailable in this build.";
            return 0;
        }

        const PaHostApiInfo* hostInfo = Pa_GetHostApiInfo(wasapiIndex);
        if (hostInfo == nullptr) {
            report = "SKIPPED: WASAPI host API information is unavailable.";
            return 0;
        }

        std::vector<PaDeviceIndex> candidates;
        if (hostInfo->defaultOutputDevice >= 0)
            candidates.push_back(hostInfo->defaultOutputDevice);
        const PaDeviceIndex count = Pa_GetDeviceCount();
        for (PaDeviceIndex i = 0; i < count; ++i) {
            const PaDeviceInfo* info = Pa_GetDeviceInfo(i);
            if (info == nullptr || info->hostApi != wasapiIndex ||
                info->maxOutputChannels < 2 ||
                std::find(candidates.begin(), candidates.end(), i) != candidates.end())
                continue;
            candidates.push_back(i);
        }
        if (candidates.empty()) {
            report = "SKIPPED: no WASAPI stereo output endpoint was enumerated.";
            return 0;
        }

        int supportedFormatCount = 0;
        for (const PaDeviceIndex device : candidates) {
            const PaDeviceInfo* deviceInfo = Pa_GetDeviceInfo(device);
            if (deviceInfo == nullptr || deviceInfo->maxOutputChannels < 2)
                continue;

            PaWasapiStreamInfo wasapiInfo =
                makeWasapiStreamInfo(AudioDriver::WasapiShared);
            PaStreamParameters output {};
            output.device = device;
            output.channelCount = 2;
            output.sampleFormat = paInt16;
            output.suggestedLatency = wasapiSuggestedLatency(
                AudioDriver::WasapiShared, kDefaultWasapiRate,
                kDefaultWasapiFrames, deviceInfo->defaultLowOutputLatency);
            output.hostApiSpecificStreamInfo = &wasapiInfo;

            // If no endpoint advertises 96 kHz with shared-mode conversion,
            // the app's format selector will fall back to the device's rates.
            if (Pa_IsFormatSupported(nullptr, &output,
                                     static_cast<double>(kDefaultWasapiRate)) != paFormatIsSupported)
                continue;
            ++supportedFormatCount;

            // Exercise the real synth callback on the endpoint, not a silent
            // padding callback. Eight simultaneous notes provide repeatable
            // CPU load while the host reports callback size and underflows.
            CommandQueue probeQueue;
            auto probeRenderer = std::make_unique<PianoRenderer>(probeQueue);
            probeRenderer->prepare(kDefaultWasapiRate);
            constexpr std::array<int, 8> probeChord = {
                48, 52, 55, 60, 64, 67, 72, 76
            };
            for (const int note : probeChord)
                probeQueue.push({kNoteOn, 0, note, 92, 0.0f});

            WasapiProbeMetrics metrics;
            metrics.renderer = probeRenderer.get();
            PaStream* stream = nullptr;
            PaError result = Pa_OpenStream(
                &stream, nullptr, &output, static_cast<double>(kDefaultWasapiRate),
                static_cast<unsigned long>(kDefaultWasapiFrames), paNoFlag,
                wasapiProbeCallback, &metrics);
            if (result != paNoError || stream == nullptr) {
                std::ostringstream detail;
                detail << "FAIL: WASAPI device " << device
                       << " advertised 96 kHz / 128 frames but Pa_OpenStream failed: "
                       << Pa_GetErrorText(result) << ".";
                report = detail.str();
                return 17;
            }

            result = Pa_StartStream(stream);
            if (result != paNoError) {
                std::ostringstream detail;
                detail << "FAIL: WASAPI device " << device
                       << " opened 96 kHz / 128 but Pa_StartStream failed: "
                       << Pa_GetErrorText(result) << ".";
                report = detail.str();
                Pa_CloseStream(stream);
                return 18;
            }

            // Exercise fixed 128-frame callbacks on an actual WASAPI endpoint.
            Sleep(500);
            const PaError active = Pa_IsStreamActive(stream);
            const PaStreamInfo* streamInfo = Pa_GetStreamInfo(stream);
            const double actualSampleRate =
                streamInfo != nullptr ? streamInfo->sampleRate : 0.0;
            unsigned int hostInputFrames = 0;
            unsigned int hostOutputFrames = 0;
            const PaError bufferResult = PaWasapi_GetFramesPerHostBuffer(
                stream, &hostInputFrames, &hostOutputFrames);
            const unsigned long callbacks =
                metrics.callbackCount.load(std::memory_order_relaxed);
            const unsigned long minimumFrames =
                metrics.minimumFrames.load(std::memory_order_relaxed);
            const unsigned long maximumFrames =
                metrics.maximumFrames.load(std::memory_order_relaxed);
            const unsigned long underflows =
                metrics.outputUnderflows.load(std::memory_order_relaxed);

            Pa_StopStream(stream);
            Pa_CloseStream(stream);

            const bool passed = active == 1 &&
                std::fabs(actualSampleRate - kDefaultWasapiRate) <= 1.0 &&
                bufferResult == paNoError &&
                hostOutputFrames >= kDefaultWasapiFrames &&
                callbacks >= 50 &&
                minimumFrames == kDefaultWasapiFrames &&
                maximumFrames == kDefaultWasapiFrames && underflows == 0;
            std::ostringstream detail;
            detail << (passed ? "PASS" : "FAIL")
                   << ": WASAPI Shared device_index=" << device
                   << ", client_rate=" << actualSampleRate
                   << ", app_callback_frames=" << minimumFrames << "-"
                   << maximumFrames << ", host_output_frames=" << hostOutputFrames
                   << ", callbacks=" << callbacks
                   << ", output_underflows=" << underflows
                   << ", stream_active=" << active
                   << ", host_buffer_query=" << bufferResult << ".";
            report = detail.str();
            return passed ? 0 : 19;
        }
#endif
        // No endpoint advertised the requested client sample rate; the app
        // still keeps its explicit device-supported format fallback.
        if (supportedFormatCount == 0)
            report = "SKIPPED: no WASAPI stereo endpoint accepted the 96 kHz shared-mode client format.";
        else
            report = "SKIPPED: no WASAPI endpoint could be probed.";
        return 0;
    }

    static int runAudioBackendSelfTest() {
        const PaError initResult = Pa_Initialize();
        if (initResult != paNoError)
            return 10;

        bool hasWasapi = false;
        bool hasMme = false;
#if defined(PA_USE_ASIO)
        bool hasAsio = false;
#endif
        const int hostApiCount = Pa_GetHostApiCount();
        if (hostApiCount <= 0) {
            Pa_Terminate();
            return 11;
        }
        for (PaHostApiIndex index = 0; index < hostApiCount; ++index) {
            const PaHostApiInfo* info = Pa_GetHostApiInfo(index);
            if (info == nullptr) {
                Pa_Terminate();
                return 12;
            }
            hasWasapi = hasWasapi || info->type == paWASAPI;
            hasMme = hasMme || info->type == paMME;
#if defined(PA_USE_ASIO)
            hasAsio = hasAsio || info->type == paASIO;
#endif
            if (info->defaultOutputDevice != paNoDevice) {
                const PaDeviceInfo* defaultInfo = Pa_GetDeviceInfo(info->defaultOutputDevice);
                if (defaultInfo == nullptr || defaultInfo->hostApi != index) {
                    Pa_Terminate();
                    return 13;
                }
            }
        }

        const PaDeviceIndex deviceCount = Pa_GetDeviceCount();
        if (deviceCount < 0) {
            Pa_Terminate();
            return 14;
        }
        for (PaDeviceIndex index = 0; index < deviceCount; ++index) {
            const PaDeviceInfo* info = Pa_GetDeviceInfo(index);
            if (info == nullptr || info->hostApi < 0 || info->hostApi >= hostApiCount ||
                info->maxOutputChannels < 0 || info->maxInputChannels < 0) {
                Pa_Terminate();
                return 15;
            }
        }

        std::string wasapiProbeReport;
        const int wasapiProbeResult = hasWasapi
            ? runWasapi96k128DeviceProbe(wasapiProbeReport) : 0;
        if (!hasWasapi)
            wasapiProbeReport = "SKIPPED: this build does not enumerate a WASAPI host API.";
        Pa_Terminate();
        writeWasapiProbeReport(wasapiProbeReport);
        if (wasapiProbeResult != 0)
            return wasapiProbeResult;
        if (!hasWasapi || !hasMme)
            return 16;
#if defined(PA_USE_ASIO)
        if (!hasAsio)
            return 12;
#endif
        return 0;
    }

    static bool runSelfTest() {
        const RECT designClient {0, 0, 800, 600};
        const RECT designKeyboard = keyboardArea(designClient);
        if (designKeyboard.left != 24 || designKeyboard.right != 776 ||
            designKeyboard.top != 463 || designKeyboard.bottom != 563 ||
            whiteKeyPrefix()[88] != 52)
            return false;

        const auto powerOfTwoSizes = legalAsioBufferSizes(64, 1024, 256, -1);
        if (powerOfTwoSizes != std::vector<int>({64, 128, 256, 512, 1024}))
            return false;
        const auto steppedSizes = legalAsioBufferSizes(128, 1024, 512, 128);
        if (steppedSizes.empty() ||
            std::find(steppedSizes.begin(), steppedSizes.end(), 384) == steppedSizes.end() ||
            std::find(steppedSizes.begin(), steppedSizes.end(), 512) == steppedSizes.end() ||
            std::find(steppedSizes.begin(), steppedSizes.end(), 640) != steppedSizes.end())
            return false;
        const auto discreteSizes = legalAsioBufferSizes(96, 768, 256, 0);
        if (discreteSizes != std::vector<int>({96, 256, 768}))
            return false;
        if (!legalAsioBufferSizes(64, 1024, 256, -2).empty())
            return false;
        if (kDefaultWasapiFrames != 128 || kDefaultAsioFrames != 128 ||
            kDefaultWinMmFrames != 256 || kAudioBufferCount != 2)
            return false;
        const double shared96k128Latency = wasapiSuggestedLatency(
            AudioDriver::WasapiShared, kDefaultWasapiRate,
            kDefaultWasapiFrames, 0.010);
        if (std::fabs(shared96k128Latency -
                      (double(kDefaultWasapiFrames) / kDefaultWasapiRate)) > 1e-12 ||
            wasapiSuggestedLatency(AudioDriver::WasapiExclusive,
                                   kDefaultWasapiRate, kDefaultWasapiFrames,
                                   0.010) != 0.0 ||
            wasapiSuggestedLatency(AudioDriver::WinMM, kDefaultWasapiRate,
                                   kDefaultWasapiFrames, 0.010) != 0.010)
            return false;
#if defined(PA_USE_WASAPI)
        const PaWasapiStreamInfo sharedWasapiInfo =
            makeWasapiStreamInfo(AudioDriver::WasapiShared);
        const PaWasapiStreamInfo exclusiveWasapiInfo =
            makeWasapiStreamInfo(AudioDriver::WasapiExclusive);
        if ((sharedWasapiInfo.flags & paWinWasapiUseAudioClient3) == 0 ||
            (sharedWasapiInfo.flags & paWinWasapiAutoConvert) == 0 ||
            (sharedWasapiInfo.flags & paWinWasapiThreadPriority) == 0 ||
            sharedWasapiInfo.threadPriority != eThreadPriorityProAudio ||
            (exclusiveWasapiInfo.flags & paWinWasapiUseAudioClient3) != 0 ||
            (exclusiveWasapiInfo.flags & paWinWasapiExclusive) == 0 ||
            exclusiveWasapiInfo.threadPriority != eThreadPriorityProAudio)
            return false;
#endif

        // Overflow recovery must discard ambiguous queued note events. This
        // specifically guards against a lost Note Off leaving voices held.
        CommandQueue overflowQueue;
        if (overflowQueue.hasPending())
            return false;
        for (int i = 0; i < 2048; ++i)
            overflowQueue.push({kNoteOn, 0, 60, 100, 0.0f});
        if (!overflowQueue.hasPending() || !overflowQueue.consumeOverflow() ||
            overflowQueue.hasPending())
            return false;
        Command overflowCommand;
        if (overflowQueue.pop(overflowCommand))
            return false;
        overflowQueue.push({kNoteOn, 0, 60, 100, 0.0f});
        if (!overflowQueue.hasPending())
            return false;
        std::array<Command, 4> batch {};
        if (overflowQueue.popBatch(batch.data(), batch.size()) != 1 ||
            batch[0].type != kNoteOn || batch[0].data1 != 60 ||
            overflowQueue.hasPending())
            return false;

        // Multiple MIDI/UI producers share the bounded queue. A deliberately
        // overflowing burst must leave a visible recovery signal and reset
        // the pending counter together with the consumer read position.
        CommandQueue multiProducerQueue;
        std::thread producerA([&] {
            for (int i = 0; i < 1024; ++i)
                multiProducerQueue.push({kNoteOn, 0, 48 + (i % 24), 90, 0.0f});
        });
        std::thread producerB([&] {
            for (int i = 0; i < 1024; ++i)
                multiProducerQueue.push({kNoteOff, 0, 48 + (i % 24), 0, 0.0f});
        });
        producerA.join();
        producerB.join();
        if (!multiProducerQueue.hasPending() ||
            !multiProducerQueue.consumeOverflow() ||
            multiProducerQueue.hasPending())
            return false;

        const std::array<int, 3> sampleRates = {44100, 48000, 96000};
        for (const int sampleRate : sampleRates) {
            CommandQueue queue;
            auto testRenderer = std::make_unique<PianoRenderer>(queue);
            testRenderer->prepare(sampleRate);
            queue.push({kNoteOn, 0, 60, 100, 0.0f});

            constexpr std::array<int, 9> callbackBlocks = {
                32, 64, 128, 256, 512, 1024, 2048, 4096, 8192
            };
            std::array<short, 8192 * 2> pcm {};
            long peak = 0;
            long earlyPeak = 0;
            long bodyPeak = 0;
            long tailPeak = 0;
            const int totalFrames = static_cast<int>(sampleRate * 0.75);
            int rendered = 0;
            size_t callbackIndex = 0;
            while (rendered < totalFrames) {
                const int requested = callbackBlocks[callbackIndex++ % callbackBlocks.size()];
                const int frames = std::min<int>(requested, totalFrames - rendered);
                testRenderer->renderPcm16(pcm.data(), frames);
                for (int i = 0; i < frames * 2; ++i) {
                    const long value = std::labs(static_cast<long>(pcm[static_cast<size_t>(i)]));
                    peak = std::max(peak, value);
                    const double seconds = double(rendered + i / 2) / sampleRate;
                    if (seconds < 0.08)
                        earlyPeak = std::max(earlyPeak, value);
                    if (seconds >= 0.26 && seconds < 0.40)
                        bodyPeak = std::max(bodyPeak, value);
                    if (seconds >= 0.50 && seconds < 0.75)
                        tailPeak = std::max(tailPeak, value);
                }
                rendered += frames;
            }
            if (peak <= 10 || earlyPeak <= 1 || bodyPeak <= 1 || tailPeak <= 1)
                return false;
        }

        // Dedicated WASAPI low-latency profile: render a sustained eight-note
        // chord at the exact 96 kHz / 128-frame callback size. This checks the
        // fixed-block path and verifies useful average realtime headroom.
        {
            CommandQueue wasapiQueue;
            auto wasapiRenderer = std::make_unique<PianoRenderer>(wasapiQueue);
            wasapiRenderer->prepare(kDefaultWasapiRate);
            constexpr std::array<int, 8> wasapiChord = {
                48, 52, 55, 60, 64, 67, 72, 76
            };
            for (const int note : wasapiChord)
                wasapiQueue.push({kNoteOn, 0, note, 92, 0.0f});

            constexpr int callbackCount =
                (kDefaultWasapiRate * 2) / kDefaultWasapiFrames;
            std::array<short, kDefaultWasapiFrames * 2> pcm {};
            long peak = 0;
            long releaseTailPeak = 0;
            const auto start = std::chrono::steady_clock::now();
            for (int callback = 0; callback < callbackCount; ++callback) {
                if (callback == callbackCount / 2) {
                    for (const int note : wasapiChord)
                        wasapiQueue.push({kNoteOff, 0, note, 0, 0.0f});
                }
                wasapiRenderer->renderPcm16(pcm.data(), kDefaultWasapiFrames);
                for (const short sample : pcm) {
                    const long value = std::labs(static_cast<long>(sample));
                    peak = std::max(peak, value);
                    if (callback >= callbackCount / 2)
                        releaseTailPeak = std::max(releaseTailPeak, value);
                }
            }
            const double elapsedSeconds = std::chrono::duration<double>(
                std::chrono::steady_clock::now() - start).count();
            // Render two seconds of audio in under 1.5 seconds (25% average
            // headroom) on the hosted Windows runner.
            if (peak <= 10 || releaseTailPeak <= 1 || elapsedSeconds >= 1.5)
                return false;
        }

        // Exercise simultaneous voices and note-off/damper transitions in the
        // same variable-block renderer path used by PortAudio and WinMM.
        CommandQueue polyphonyQueue;
        auto polyphonyRenderer = std::make_unique<PianoRenderer>(polyphonyQueue);
        polyphonyRenderer->prepare(48000);
        constexpr std::array<int, 8> chord = {48, 52, 55, 60, 64, 67, 72, 76};
        for (const int note : chord)
            polyphonyQueue.push({kNoteOn, 0, note, 92, 0.0f});

        constexpr std::array<int, 5> polyphonyBlocks = {64, 128, 256, 512, 1024};
        std::array<short, 1024 * 2> polyphonyPcm {};
        int polyphonyRendered = 0;
        long polyphonyPeak = 0;
        long polyphonyTailPeak = 0;
        bool released = false;
        const int polyphonyFrames = 48000 / 2;
        size_t polyphonyBlockIndex = 0;
        while (polyphonyRendered < polyphonyFrames) {
            if (!released && polyphonyRendered >= 48000 / 5) {
                for (const int note : chord)
                    polyphonyQueue.push({kNoteOff, 0, note, 0, 0.0f});
                released = true;
            }
            const int requested = polyphonyBlocks[
                polyphonyBlockIndex++ % polyphonyBlocks.size()];
            const int frames = std::min(requested, polyphonyFrames - polyphonyRendered);
            polyphonyRenderer->renderPcm16(polyphonyPcm.data(), frames);
            for (int i = 0; i < frames * 2; ++i) {
                const long value = std::labs(
                    static_cast<long>(polyphonyPcm[static_cast<size_t>(i)]));
                polyphonyPeak = std::max(polyphonyPeak, value);
                if (polyphonyRendered >= 48000 / 3)
                    polyphonyTailPeak = std::max(polyphonyTailPeak, value);
            }
            polyphonyRendered += frames;
        }
        if (polyphonyPeak <= 10 || polyphonyTailPeak <= 1)
            return false;

        // Compare the fixed-worker 128-voice path against the serial reference.
        // Different reduction grouping can move a few PCM quantization units,
        // so allow a small bounded difference while requiring all voices to
        // remain active and multi-lane execution to be exercised when available.
        {
            CommandQueue serialQueue;
            CommandQueue parallelQueue;
            // A PianoRenderer owns 128 large voice states; keep the two
            // comparison instances off the small Windows test-thread stack.
            auto serialRenderer = std::make_unique<PianoRenderer>(serialQueue);
            auto parallelRenderer = std::make_unique<PianoRenderer>(parallelQueue);
            serialRenderer->setParallelRenderingForTesting(false);
            parallelRenderer->setProfilingEnabledForTesting(true);
            serialRenderer->prepare(kDefaultWasapiRate);
            parallelRenderer->prepare(kDefaultWasapiRate);

            for (int voice = 0; voice < kVoiceCount; ++voice) {
                const int channel = voice / 88;
                const int note = 21 + (voice % 88);
                const Command noteOn = {kNoteOn, channel, note, 92, 0.0f};
                serialQueue.push(noteOn);
                parallelQueue.push(noteOn);
            }

            std::array<short, kDefaultWasapiFrames * 2> serialPcm {};
            std::array<short, kDefaultWasapiFrames * 2> parallelPcm {};
            int maximumPcmDelta = 0;
            double serialMilliseconds = 0.0;
            double parallelMilliseconds = 0.0;
            double parallelDispatchMilliseconds = 0.0;
            double parallelEffectsMilliseconds = 0.0;
            std::array<double, 16> laneMilliseconds {};

            // Even at maximum polyphony, a small callback stays serial so
            // worker wake-up and barrier costs cannot dominate tiny buffers.
            std::array<short, 64 * 2> serialSmallPcm {};
            std::array<short, 64 * 2> parallelSmallPcm {};
            serialRenderer->renderPcm16(serialSmallPcm.data(), 64);
            parallelRenderer->renderPcm16(parallelSmallPcm.data(), 64);
            for (size_t sample = 0; sample < serialSmallPcm.size(); ++sample) {
                const int delta = std::abs(
                    static_cast<int>(serialSmallPcm[sample]) -
                    static_cast<int>(parallelSmallPcm[sample]));
                maximumPcmDelta = std::max(maximumPcmDelta, delta);
            }
            if (maximumPcmDelta > 4 ||
                parallelRenderer->parallelBlocksForTesting() != 0)
                return false;

            constexpr int comparisonBlocks = 4;
            for (int block = 0; block < comparisonBlocks; ++block) {
                const auto serialStart = std::chrono::steady_clock::now();
                serialRenderer->renderPcm16(serialPcm.data(), kDefaultWasapiFrames);
                serialMilliseconds += std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - serialStart).count();

                const auto parallelStart = std::chrono::steady_clock::now();
                parallelRenderer->renderPcm16(parallelPcm.data(), kDefaultWasapiFrames);
                parallelMilliseconds += std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - parallelStart).count();
                parallelDispatchMilliseconds +=
                    parallelRenderer->lastDispatchNanosecondsForTesting() / 1.0e6;
                parallelEffectsMilliseconds +=
                    parallelRenderer->lastEffectsNanosecondsForTesting() / 1.0e6;
                for (int lane = 0;
                     lane < parallelRenderer->renderWorkerCountForTesting(); ++lane) {
                    laneMilliseconds[static_cast<size_t>(lane)] +=
                        parallelRenderer->laneNanosecondsForTesting(lane) / 1.0e6;
                }

                for (size_t sample = 0; sample < serialPcm.size(); ++sample) {
                    const int delta = std::abs(
                        static_cast<int>(serialPcm[sample]) -
                        static_cast<int>(parallelPcm[sample]));
                    maximumPcmDelta = std::max(maximumPcmDelta, delta);
                }

                if (block == 1) {
                    for (int voice = 0; voice < kVoiceCount; ++voice) {
                        const int channel = voice / 88;
                        const int note = 21 + (voice % 88);
                        const Command noteOff = {kNoteOff, channel, note, 0, 0.0f};
                        serialQueue.push(noteOff);
                        parallelQueue.push(noteOff);
                    }
                }
            }

            if (serialRenderer->activeVoiceCountForTesting() != kVoiceCount ||
                parallelRenderer->activeVoiceCountForTesting() != kVoiceCount ||
                maximumPcmDelta > 4 ||
                (parallelRenderer->renderWorkerCountForTesting() > 1 &&
                 parallelRenderer->parallelBlocksForTesting() == 0))
                return false;

            std::printf(
                "128-voice multicore parity: render_lanes=%d, parallel_blocks=%llu, "
                "max_pcm_delta=%d, serial=%.3f ms, parallel=%.3f ms, "
                "dispatch=%.3f ms, effects=%.3f ms\n",
                parallelRenderer->renderWorkerCountForTesting(),
                static_cast<unsigned long long>(
                    parallelRenderer->parallelBlocksForTesting()),
                maximumPcmDelta, serialMilliseconds, parallelMilliseconds,
                parallelDispatchMilliseconds, parallelEffectsMilliseconds);
            int processedVoiceJobs = 0;
            if (parallelRenderer->renderWorkerCountForTesting() > 16)
                return false;
            for (int lane = 0;
                 lane < parallelRenderer->renderWorkerCountForTesting(); ++lane) {
                const int laneJobs = parallelRenderer->laneVoiceJobsForTesting(lane);
                processedVoiceJobs += laneJobs;
                std::printf("  render_lane_%d=%.3f ms, voice_jobs=%d\n", lane,
                            laneMilliseconds[static_cast<size_t>(lane)], laneJobs);
            }
            const int expectedMainLaneJobs =
                (kVoiceCount + parallelRenderer->renderWorkerCountForTesting() - 1) /
                parallelRenderer->renderWorkerCountForTesting();
            if (processedVoiceJobs != kVoiceCount ||
                parallelRenderer->laneVoiceJobsForTesting(0) != expectedMainLaneJobs)
                return false;

            // Verify that a sparse, non-contiguous set of active voice slots is
            // compacted and scheduled exactly once, without rendering empty slots.
            {
                CommandQueue sparseSerialQueue;
                CommandQueue sparseParallelQueue;
                auto sparseSerial =
                    std::make_unique<PianoRenderer>(sparseSerialQueue);
                auto sparseParallel =
                    std::make_unique<PianoRenderer>(sparseParallelQueue);
                sparseSerial->setParallelRenderingForTesting(false);
                sparseSerial->prepare(kDefaultWasapiRate);
                sparseParallel->prepare(kDefaultWasapiRate);

                constexpr int sparseVoiceCount = 32;
                for (int voice = 0; voice < sparseVoiceCount; ++voice) {
                    const Command noteOn = {
                        kNoteOn, voice % 4, 21 + (voice * 2), 96, 0.0f};
                    sparseSerialQueue.push(noteOn);
                    sparseParallelQueue.push(noteOn);
                }
                std::array<short, kDefaultWasapiFrames * 2> sparseSerialPcm {};
                std::array<short, kDefaultWasapiFrames * 2> sparseParallelPcm {};
                sparseSerial->renderPcm16(
                    sparseSerialPcm.data(), kDefaultWasapiFrames);
                sparseParallel->renderPcm16(
                    sparseParallelPcm.data(), kDefaultWasapiFrames);
                int sparseMaximumDelta = 0;
                for (size_t sample = 0; sample < sparseSerialPcm.size(); ++sample) {
                    sparseMaximumDelta = std::max(
                        sparseMaximumDelta,
                        std::abs(static_cast<int>(sparseSerialPcm[sample]) -
                                 static_cast<int>(sparseParallelPcm[sample])));
                }
                int sparseJobs = 0;
                for (int lane = 0;
                     lane < sparseParallel->renderWorkerCountForTesting(); ++lane)
                    sparseJobs += sparseParallel->laneVoiceJobsForTesting(lane);
                if (sparseSerial->activeVoiceCountForTesting() != sparseVoiceCount ||
                    sparseParallel->activeVoiceCountForTesting() != sparseVoiceCount ||
                    sparseJobs != sparseVoiceCount || sparseMaximumDelta > 4)
                    return false;
                std::printf(
                    "32-voice sparse schedule: lanes=%d, jobs=%d, max_pcm_delta=%d\\n",
                    sparseParallel->renderWorkerCountForTesting(),
                    sparseJobs, sparseMaximumDelta);
            }

            // Force the full production pool size on smaller CI VMs to exercise
            // all lane slots, event handles, and diagnostics array boundaries.
            {
                CommandQueue fullPoolQueue;
                auto fullPoolRenderer =
                    std::make_unique<PianoRenderer>(fullPoolQueue);
                fullPoolRenderer->setRenderWorkerCountForTesting(16);
                fullPoolRenderer->prepare(kDefaultWasapiRate);
                for (int voice = 0; voice < kVoiceCount; ++voice) {
                    fullPoolQueue.push({
                        kNoteOn, voice / 88, 21 + (voice % 88), 92, 0.0f});
                }
                std::array<short, kDefaultWasapiFrames * 2> fullPoolPcm {};
                fullPoolRenderer->renderPcm16(
                    fullPoolPcm.data(), kDefaultWasapiFrames);
                int fullPoolJobs = 0;
                for (int lane = 0;
                     lane < fullPoolRenderer->renderWorkerCountForTesting(); ++lane)
                    fullPoolJobs += fullPoolRenderer->laneVoiceJobsForTesting(lane);
                if (fullPoolRenderer->renderWorkerCountForTesting() != 16 ||
                    fullPoolRenderer->activeVoiceCountForTesting() != kVoiceCount ||
                    fullPoolJobs != kVoiceCount ||
                    fullPoolRenderer->laneVoiceJobsForTesting(0) !=
                        (kVoiceCount + 15) / 16)
                    return false;
                std::printf(
                    "16-lane worker pool stress: lanes=%d, voice_jobs=%d\\n",
                    fullPoolRenderer->renderWorkerCountForTesting(), fullPoolJobs);
            }

            // Sustained 128-note benchmark: warm the renderer, then collect
            // per-callback latency over 1024 consecutive 96 kHz / 128-frame
            // blocks for a more stable tail-latency estimate.
            CommandQueue sustainedQueue;
            auto sustainedRenderer =
                std::make_unique<PianoRenderer>(sustainedQueue);
            sustainedRenderer->prepare(kDefaultWasapiRate);
            for (int voice = 0; voice < kVoiceCount; ++voice) {
                const int channel = voice / 88;
                const int note = 21 + (voice % 88);
                sustainedQueue.push({kNoteOn, channel, note, 92, 0.0f});
            }

            std::array<short, kDefaultWasapiFrames * 2> sustainedPcm {};
            constexpr int sustainedWarmupBlocks = 64;
            for (int block = 0; block < sustainedWarmupBlocks; ++block)
                sustainedRenderer->renderPcm16(
                    sustainedPcm.data(), kDefaultWasapiFrames);

            constexpr int sustainedBlockCount = 1024;
            std::vector<double> callbackMilliseconds;
            callbackMilliseconds.reserve(sustainedBlockCount);
            double sustainedTotalMilliseconds = 0.0;
            double sustainedMaximumMilliseconds = 0.0;
            for (int block = 0; block < sustainedBlockCount; ++block) {
                const auto blockStart = std::chrono::steady_clock::now();
                sustainedRenderer->renderPcm16(
                    sustainedPcm.data(), kDefaultWasapiFrames);
                const double elapsed = std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - blockStart).count();
                callbackMilliseconds.push_back(elapsed);
                sustainedTotalMilliseconds += elapsed;
                sustainedMaximumMilliseconds = std::max(
                    sustainedMaximumMilliseconds, elapsed);
            }
            if (sustainedRenderer->activeVoiceCountForTesting() != kVoiceCount)
                return false;
            std::sort(callbackMilliseconds.begin(), callbackMilliseconds.end());
            const double p95Milliseconds = callbackMilliseconds[
                static_cast<size_t>(std::ceil(0.95 * callbackMilliseconds.size()) - 1)];
            const double deadlineMilliseconds =
                1000.0 * kDefaultWasapiFrames / kDefaultWasapiRate;
            const size_t deadlineMisses = static_cast<size_t>(std::count_if(
                callbackMilliseconds.begin(), callbackMilliseconds.end(),
                [deadlineMilliseconds](double ms) { return ms > deadlineMilliseconds; }));
            std::printf(
                "128-voice sustained: blocks=%d, mean=%.3f ms, p95=%.3f ms, "
                "max=%.3f ms, deadline=%.3f ms, misses=%zu\n",
                sustainedBlockCount,
                sustainedTotalMilliseconds / sustainedBlockCount,
                p95Milliseconds, sustainedMaximumMilliseconds,
                deadlineMilliseconds, deadlineMisses);
        }

        // Exercise actual callback sizes used by the UI. A 1024-frame buffer
        // must trigger one worker dispatch, not four 256-frame dispatches.
        // Record callback tail latency at each size as well as dispatch count.
        constexpr std::array<int, 4> callbackSizes = {128, 256, 512, 1024};
        for (const int callbackFrames : callbackSizes) {
            CommandQueue bufferQueue;
            auto bufferRenderer =
                std::make_unique<PianoRenderer>(bufferQueue);
            bufferRenderer->prepare(kDefaultWasapiRate);
            for (int voice = 0; voice < kVoiceCount; ++voice) {
                const int channel = voice / 88;
                const int note = 21 + (voice % 88);
                bufferQueue.push({kNoteOn, channel, note, 92, 0.0f});
            }

            std::vector<short> bufferPcm(
                static_cast<size_t>(callbackFrames) * 2u, 0);
            constexpr int warmupBlocks = 48;
            for (int block = 0; block < warmupBlocks; ++block)
                bufferRenderer->renderPcm16(bufferPcm.data(), callbackFrames);

            const uint64_t dispatchesBefore =
                bufferRenderer->parallelBlocksForTesting();
            bufferRenderer->renderPcm16(bufferPcm.data(), callbackFrames);
            const uint64_t initialDispatches =
                bufferRenderer->parallelBlocksForTesting() - dispatchesBefore;
            if (bufferRenderer->renderWorkerCountForTesting() > 1 &&
                initialDispatches != 1)
                return false;

            constexpr int measuredBlocks = 192;
            std::vector<double> callbackTimes;
            callbackTimes.reserve(measuredBlocks);
            double callbackTotal = 0.0;
            double callbackMaximum = 0.0;
            size_t clippedPcmSamples = 0;
            for (int block = 0; block < measuredBlocks; ++block) {
                const auto begin = std::chrono::steady_clock::now();
                bufferRenderer->renderPcm16(bufferPcm.data(), callbackFrames);
                const double elapsed = std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - begin).count();
                callbackTimes.push_back(elapsed);
                callbackTotal += elapsed;
                callbackMaximum = std::max(callbackMaximum, elapsed);
                for (const short sample : bufferPcm) {
                    if (sample == 32767 || sample == -32767)
                        ++clippedPcmSamples;
                }
            }
            if (bufferRenderer->activeVoiceCountForTesting() != kVoiceCount)
                return false;
            std::sort(callbackTimes.begin(), callbackTimes.end());
            const double callbackP95 = callbackTimes[static_cast<size_t>(
                std::ceil(0.95 * callbackTimes.size()) - 1)];
            const double callbackDeadline =
                1000.0 * callbackFrames / kDefaultWasapiRate;
            const size_t callbackMisses = static_cast<size_t>(std::count_if(
                callbackTimes.begin(), callbackTimes.end(),
                [callbackDeadline](double ms) { return ms > callbackDeadline; }));
            std::printf(
                "128-voice buffer jitter: frames=%d, internal_dispatches=%llu, "
                "mean=%.3f ms, p95=%.3f ms, max=%.3f ms, deadline=%.3f ms, "
                "misses=%zu, clipped_samples=%zu\\n",
                callbackFrames,
                static_cast<unsigned long long>(initialDispatches),
                callbackTotal / measuredBlocks, callbackP95, callbackMaximum,
                callbackDeadline, callbackMisses, clippedPcmSamples);
        }
        // Repeat the 1024-frame sustained test with all sixteen lanes. This
        // separates callback block-size effects from worker-count/scheduling
        // effects on machines with more than four logical processors.
        {
            CommandQueue fullPoolQueue;
            auto fullPoolRenderer =
                std::make_unique<PianoRenderer>(fullPoolQueue);
            fullPoolRenderer->setRenderWorkerCountForTesting(16);
            fullPoolRenderer->setProfilingEnabledForTesting(true);
            fullPoolRenderer->prepare(kDefaultWasapiRate);
            for (int voice = 0; voice < kVoiceCount; ++voice) {
                const int channel = voice / 88;
                const int note = 21 + (voice % 88);
                fullPoolQueue.push({kNoteOn, channel, note, 92, 0.0f});
            }

            constexpr int fullPoolFrames = 1024;
            constexpr int fullPoolWarmup = 48;
            constexpr int fullPoolMeasured = 192;
            std::vector<short> fullPoolPcm(
                static_cast<size_t>(fullPoolFrames) * 2u, 0);
            for (int block = 0; block < fullPoolWarmup; ++block)
                fullPoolRenderer->renderPcm16(
                    fullPoolPcm.data(), fullPoolFrames);

            const uint64_t dispatchesBefore =
                fullPoolRenderer->parallelBlocksForTesting();
            fullPoolRenderer->renderPcm16(fullPoolPcm.data(), fullPoolFrames);
            const uint64_t fullPoolDispatches =
                fullPoolRenderer->parallelBlocksForTesting() - dispatchesBefore;
            if (fullPoolDispatches != 1 ||
                fullPoolRenderer->activeVoiceCountForTesting() != kVoiceCount)
                return false;

            std::vector<double> fullPoolTimes;
            fullPoolTimes.reserve(fullPoolMeasured);
            double fullPoolTotal = 0.0;
            double fullPoolMaximum = 0.0;
            size_t fullPoolClipped = 0;
            for (int block = 0; block < fullPoolMeasured; ++block) {
                const auto begin = std::chrono::steady_clock::now();
                fullPoolRenderer->renderPcm16(
                    fullPoolPcm.data(), fullPoolFrames);
                const double elapsed = std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - begin).count();
                fullPoolTimes.push_back(elapsed);
                fullPoolTotal += elapsed;
                fullPoolMaximum = std::max(fullPoolMaximum, elapsed);
                for (const short sample : fullPoolPcm) {
                    if (sample == 32767 || sample == -32767)
                        ++fullPoolClipped;
                }
            }
            std::sort(fullPoolTimes.begin(), fullPoolTimes.end());
            const double fullPoolP95 = fullPoolTimes[static_cast<size_t>(
                std::ceil(0.95 * fullPoolTimes.size()) - 1)];
            const double fullPoolDeadline =
                1000.0 * fullPoolFrames / kDefaultWasapiRate;
            const size_t fullPoolMisses = static_cast<size_t>(std::count_if(
                fullPoolTimes.begin(), fullPoolTimes.end(),
                [fullPoolDeadline](double ms) { return ms > fullPoolDeadline; }));
            std::printf(
                "128-voice 16-lane 1024-frame jitter: lanes=%d, "
                "internal_dispatches=%llu, mean=%.3f ms, p95=%.3f ms, "
                "max=%.3f ms, deadline=%.3f ms, misses=%zu, clipped_samples=%zu\\n",
                fullPoolRenderer->renderWorkerCountForTesting(),
                static_cast<unsigned long long>(fullPoolDispatches),
                fullPoolTotal / fullPoolMeasured, fullPoolP95, fullPoolMaximum,
                fullPoolDeadline, fullPoolMisses, fullPoolClipped);
        }
        return true;
    }
private:
    CommandQueue commands;
    std::unique_ptr<PianoRenderer> renderer;
    HMENU menuBar = nullptr;
    std::thread measurementWorker;
    measurement_ui::ProgressWindow measurementProgressWindow;
    std::atomic<bool> measurementRunning {false};
    std::mutex measurementResultMutex;
    std::filesystem::path measurementOutputPath;
    std::filesystem::path measurementLogPath;
    std::filesystem::path lastMeasurementFolder;
    DWORD measurementExitCode = 1;
    DWORD measurementLaunchError = ERROR_SUCCESS;
    HBRUSH backgroundBrush = nullptr;
    HBRUSH controlBackgroundBrush = nullptr;
    HBRUSH panelBrush = nullptr;
    HBRUSH accentBrush = nullptr;
    HBRUSH whiteKeyBrush = nullptr;
    HBRUSH blackKeyBrush = nullptr;
    HBRUSH activeKeyBrush = nullptr;
    HPEN panelBorderPen = nullptr;
    HPEN keyBorderPen = nullptr;
    HFONT bodyFont = nullptr;
    HFONT sectionFont = nullptr;
    HFONT valueFont = nullptr;
    HFONT titleFont = nullptr;
    HFONT heroFont = nullptr;
    bool softPedalEnabled = false;
    HWND hwnd = nullptr;
    HWND midiTitleLabel = nullptr;
    std::array<HWND, 4> audioFieldLabels {};
    HWND sustainTitleLabel = nullptr;
    HWND midiCombo = nullptr;
    HWND statusLabel = nullptr;
    HWND audioApiCombo = nullptr;
    HWND audioDeviceCombo = nullptr;
    HWND refreshAudioButton = nullptr;
    HWND sampleRateCombo = nullptr;
    HWND bufferSizeCombo = nullptr;
    HWND audioInfoLabel = nullptr;
    HWND microphoneBlendLabel = nullptr;
    HWND microphoneBlendTrack = nullptr;
    HWND microphoneProfileLabel = nullptr;
    HWND microphoneProfileCombo = nullptr;
    std::wstring microphoneSignature;
    HWND sustainTrack = nullptr;
    HWND sustainValueLabel = nullptr;
    HWND softCheck = nullptr;
    HMIDIIN midiInput = nullptr;
    HWAVEOUT waveOut = nullptr;
    PaStream* paStream = nullptr;
    std::array<AudioBuffer, kAudioBufferCount> audioBuffers {};
    std::vector<AudioOutputDevice> audioDevices;
    std::wstring selectedAudioDeviceName {L"Windows default output"};
    std::wstring preferredAudioDeviceName {L"Windows default output"};
    std::wstring settingsFilePath;
    UINT audioDeviceId = WAVE_MAPPER;
    PaDeviceIndex selectedPortAudioDevice = paNoDevice;
    AudioDriver currentAudioDriver = AudioDriver::WinMM;
    int currentAudioRate = kDefaultAudioRate;
    int currentAudioFrames = kDefaultWinMmFrames;
    bool portAudioInitialized = false;
#if defined(PA_USE_WASAPI)
    PaWasapiStreamInfo activeWasapiStreamInfo {};
#endif
    HANDLE audioBufferEvent = nullptr;
    std::thread audioWorker;
    std::array<Slider, 5> sliderData {};
    std::vector<UINT> midiDeviceIds;
    std::array<bool, 128> computerHeldNotes {};
    std::atomic<bool> audioRunning {false};
    std::atomic<MMRESULT> audioError {MMSYSERR_NOERROR};
    std::atomic<unsigned long> audioUnderflowCount {0};
    unsigned long reportedAudioUnderflows = 0;
    int preparedBufferCount = 0;
    int mouseHeldNote = -1;
};

} // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int showCommand) {
    if (wcsstr(GetCommandLineW(), L"--audio-backend-self-test") != nullptr)
        return App::runAudioBackendSelfTest();
    if (wcsstr(GetCommandLineW(), L"--self-test") != nullptr)
        return App::runSelfTest() ? 0 : 3;

    App app;
    return app.run(instance, showCommand);
}
