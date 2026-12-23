// Native Windows standalone piano with WinMM audio/MIDI and a built-in piano keyboard.
// No third-party runtime or audio SDK is required.
#include <windows.h>
#include <windowsx.h>
#include <mmsystem.h>
#include <commctrl.h>

#include "src/engine/Piano.h"
#include "src/dsp/Effects.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cwchar>
#include <cstdint>
#include <memory>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace fmvst;

constexpr wchar_t kWindowClass[] = L"FmvstPianoStandaloneWindow";
constexpr wchar_t kWindowTitle[] = L"Fmvst Piano";


constexpr int kDefaultAudioRate = 48000;
constexpr int kDefaultAudioFrames = 512;
constexpr int kMaximumAudioFrames = 2048;
constexpr int kAudioBufferCount = 3;
constexpr int kAudioDeviceComboId = 2103;
constexpr int kSampleRateComboId = 2104;
constexpr int kBufferSizeComboId = 2105;
constexpr int kRefreshAudioButtonId = 2110;
constexpr int kVoiceCount = 64;

enum ParameterId {
    kBrightness = 1,
    kWarmth,
    kResonance,
    kRoom,
    kOutput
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
        if (next == readIndex)
            readIndex = (readIndex + 1) % commands.size();
        commands[writeIndex] = command;
        writeIndex = next;
        LeaveCriticalSection(&lock);
    }

    bool pop(Command& command) {
        EnterCriticalSection(&lock);
        if (readIndex == writeIndex) {
            LeaveCriticalSection(&lock);
            return false;
        }
        command = commands[readIndex];
        readIndex = (readIndex + 1) % commands.size();
        LeaveCriticalSection(&lock);
        return true;
    }

private:
    CRITICAL_SECTION lock {};
    std::array<Command, 512> commands {};
    size_t readIndex = 0;
    size_t writeIndex = 0;
};

class PianoRenderer {
public:
    explicit PianoRenderer(CommandQueue& queue) : commandQueue(queue) {}

    void prepare(double sampleRate) {
        rate = sampleRate;
        for (auto& voice : voices)
            voice.prepare(rate);
        strings.prepare(rate, 1.7);
        reverb.prepare(rate, 2.4, 4200.0);
        sustain.fill(0.f);
        softPedal.fill(0.0f);
    }

    void renderPcm16(short* output, int frameCount) {
        if (output == nullptr || frameCount <= 0)
            return;

        int offset = 0;
        while (offset < frameCount) {
            const int count = std::min(kChunk, frameCount - offset);
            applyQueuedCommands();

            float left[kChunk] {};
            float right[kChunk] {};

            for (auto& voice : voices) {
                if (!voice.active)
                    continue;
                float voiceLeft[kChunk] {};
                float voiceRight[kChunk] {};
                voice.render(voiceLeft, voiceRight, count);
                for (int i = 0; i < count; ++i) {
                    left[i] += voiceLeft[i] * 0.20f;
                    right[i] += voiceRight[i] * 0.20f;
                }
            }

            strings.update([this](int note) {
                float lift = 0.f;
                for (float pedal : sustain)
                    lift = std::max(lift, pedal);
                for (const auto& voice : voices) {
                    if (!voice.active || voice.note != note)
                        continue;
                    if (voice.held)
                        return 1.f;
                    if (voice.sustained)
                        lift = std::max(lift, voice.sustainPedalAmount());
                }
                return lift;
            });
            strings.process(tone.resonance * 3.6f, left, right, count);

            for (int i = 0; i < count; ++i) {
                const float send = (left[i] + right[i]) * 0.5f * tone.space * 0.90f;
                reverb.process(send, left[i], right[i]);

                const float l = std::clamp(left[i] * outputGain, -1.0f, 1.0f);
                const float r = std::clamp(right[i] * outputGain, -1.0f, 1.0f);
                output[(offset + i) * 2] = static_cast<short>(l * 32767.0f);
                output[(offset + i) * 2 + 1] = static_cast<short>(r * 32767.0f);
            }

            offset += count;
        }
    }

private:
    void applyQueuedCommands() {
        Command command;
        while (commandQueue.pop(command)) {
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
                        ++voiceStamp, softPedal[static_cast<size_t>(channel)]);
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
        if (controller == 64) {
            sustain[ch] = float(std::clamp(value, 0, 127)) / 127.f;
            for (auto& voice : voices) {
                if (voice.active && voice.channel == channel)
                    voice.setSustainAmount(sustain[ch]);
            }
        } else if (controller == 67) {
            softPedal[ch] = value >= 64 ? 1.0f : 0.0f;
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

    void applyParameter(int id, float value) {
        value = std::clamp(value, 0.0f, 1.0f);
        switch (id) {
            case kBrightness: tone.brightness = value; break;
            case kWarmth: tone.warmth = value; break;
            case kResonance: tone.resonance = value; break;
            case kRoom: tone.space = value; break;
            case kOutput: outputGain = value; break;
            default: break;
        }
    }

    CommandQueue& commandQueue;
    std::array<PianoVoice, kVoiceCount> voices {};
    std::array<float, 16> sustain {};
    std::array<float, 16> softPedal {};
    PianoTone tone {};
    Sympathetic strings;
    Reverb reverb;
    double rate = kDefaultAudioRate;
    uint64_t voiceStamp = 0;
    float outputGain = 0.80f;
};

struct AudioBuffer {
    WAVEHDR header {};
    std::array<short, kMaximumAudioFrames * 2> samples {};
    std::atomic<bool> ready {false};
};

struct Slider {
    int controlId = 0;
    int parameterId = 0;
    const wchar_t* title = L"";
    HWND track = nullptr;
    HWND valueLabel = nullptr;
    int defaultValue = 50;
};

class App {
public:
    App() : renderer(std::make_unique<PianoRenderer>(commands)) {
        controlBackgroundBrush = CreateSolidBrush(RGB(31, 38, 49));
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
        stopMidi();
        stopAudio();
        if (audioBufferEvent != nullptr) {
            CloseHandle(audioBufferEvent);
            audioBufferEvent = nullptr;
        }
        if (controlBackgroundBrush != nullptr)
            DeleteObject(controlBackgroundBrush);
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

        hwnd = CreateWindowExW(
            0, kWindowClass, kWindowTitle, WS_OVERLAPPEDWINDOW,
            CW_USEDEFAULT, CW_USEDEFAULT, 1160, 800,
            nullptr, nullptr, instance, this);
        if (hwnd == nullptr)
            return 2;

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
                refreshAudioDevices();
                renderer->prepare(currentAudioRate);
                startAudio();
                refreshMidiDevices();
                SetTimer(hwnd, 1, 250, nullptr);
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
                SetBkMode(dc, OPAQUE);
                return reinterpret_cast<LRESULT>(controlBackgroundBrush);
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
                if (audioError.load() != MMSYSERR_NOERROR)
                    setStatus(L"Audio output stopped. Choose another output or supported rate above.");
                return 0;

            case WM_GETMINMAXINFO: {
                auto* info = reinterpret_cast<MINMAXINFO*>(lParam);
                info->ptMinTrackSize.x = 1160;
                info->ptMinTrackSize.y = 780;
                return 0;
            }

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
    }

    void initializeUi() {
        INITCOMMONCONTROLSEX controls {};
        controls.dwSize = sizeof(controls);
        controls.dwICC = ICC_BAR_CLASSES;
        InitCommonControlsEx(&controls);

        HFONT font = reinterpret_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));

        auto makeChild = [&](DWORD exStyle, const wchar_t* className,
                             const wchar_t* text, DWORD style,
                             int x, int y, int width, int height, int id) {
            HWND child = CreateWindowExW(exStyle, className, text,
                WS_CHILD | WS_VISIBLE | style, x, y, width, height,
                hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
                reinterpret_cast<HINSTANCE>(GetWindowLongPtrW(hwnd, GWLP_HINSTANCE)),
                nullptr);
            if (child != nullptr)
                SendMessageW(child, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
            return child;
        };

        makeChild(0, L"STATIC", L"MIDI INPUT", SS_LEFT, 24, 28, 94, 24, 2100);
        midiCombo = makeChild(0, WC_COMBOBOXW, L"",
            CBS_DROPDOWNLIST | CBS_HASSTRINGS | WS_VSCROLL,
            124, 22, 320, 220, 2101);
        statusLabel = makeChild(0, L"STATIC", L"Starting audio output...",
            SS_LEFT, 470, 27, 630, 24, 2102);

        makeChild(0, L"STATIC", L"AUDIO OUTPUT", SS_LEFT, 24, 64, 94, 24, 2106);
        audioDeviceCombo = makeChild(0, WC_COMBOBOXW, L"",
            CBS_DROPDOWNLIST | CBS_HASSTRINGS | WS_VSCROLL | WS_TABSTOP,
            124, 58, 260, 220, kAudioDeviceComboId);
        refreshAudioButton = makeChild(0, L"BUTTON", L"REFRESH",
            BS_PUSHBUTTON | WS_TABSTOP, 390, 58, 70, 28, kRefreshAudioButtonId);
        makeChild(0, L"STATIC", L"RATE", SS_LEFT, 474, 64, 42, 24, 2107);
        sampleRateCombo = makeChild(0, WC_COMBOBOXW, L"",
            CBS_DROPDOWNLIST | CBS_HASSTRINGS | WS_VSCROLL | WS_TABSTOP,
            518, 58, 102, 180, kSampleRateComboId);
        makeChild(0, L"STATIC", L"BLOCK SIZE", SS_LEFT, 633, 64, 80, 24, 2108);
        bufferSizeCombo = makeChild(0, WC_COMBOBOXW, L"",
            CBS_DROPDOWNLIST | CBS_HASSTRINGS | WS_VSCROLL | WS_TABSTOP,
            716, 58, 108, 180, kBufferSizeComboId);
        audioInfoLabel = makeChild(0, L"STATIC", L"",
            SS_LEFT, 840, 64, 260, 24, 2109);

        for (size_t i = 0; i < sliderData.size(); ++i) {
            Slider& slider = sliderData[i];
            const int y = 225 + static_cast<int>(i) * 53;
            slider.valueLabel = makeChild(0, L"STATIC", L"",
                SS_RIGHT, 1000, y, 70, 22, slider.controlId + 100);
            makeChild(0, L"STATIC", slider.title, SS_LEFT, 690, y, 285, 22,
                slider.controlId + 200);
            slider.track = makeChild(0, TRACKBAR_CLASSW, L"",
                TBS_HORZ | TBS_NOTICKS | WS_TABSTOP,
                690, y + 22, 380, 29, slider.controlId);
            SendMessageW(slider.track, TBM_SETRANGE, TRUE, MAKELONG(0, 100));
            SendMessageW(slider.track, TBM_SETPOS, TRUE, slider.defaultValue);
            SendMessageW(slider.track, TBM_SETLINESIZE, 0, 1);
            SendMessageW(slider.track, TBM_SETPAGESIZE, 0, 10);
            updateSliderLabel(slider);
            commands.push({kSetParameter, 0, slider.parameterId, 0,
                           slider.defaultValue / 100.0f});
        }

        makeChild(0, L"STATIC", L"Sustain depth", SS_LEFT,
            690, 498, 150, 22, 2204);
        sustainValueLabel = makeChild(0, L"STATIC", L"0%",
            SS_RIGHT, 890, 498, 50, 22, 2205);
        sustainTrack = makeChild(0, TRACKBAR_CLASSW, L"",
            TBS_HORZ | TBS_NOTICKS | WS_TABSTOP,
            690, 519, 195, 28, 2201);
        SendMessageW(sustainTrack, TBM_SETRANGE, TRUE, MAKELONG(0, 100));
        SendMessageW(sustainTrack, TBM_SETPOS, TRUE, 0);
        SendMessageW(sustainTrack, TBM_SETLINESIZE, 0, 1);
        SendMessageW(sustainTrack, TBM_SETPAGESIZE, 0, 10);
        softCheck = makeChild(0, L"BUTTON", L"Soft pedal",
            BS_AUTOCHECKBOX | WS_TABSTOP, 955, 501, 130, 28, 2202);

        SetFocus(hwnd);
    }

    void setStatus(const wchar_t* text) {
        if (statusLabel != nullptr)
            SetWindowTextW(statusLabel, text);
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
        if (id == 2101 && notification == CBN_SELCHANGE) {
            changeMidiDevice();
        } else if (id == kAudioDeviceComboId && notification == CBN_SELCHANGE) {
            changeAudioDevice();
        } else if (id == kSampleRateComboId && notification == CBN_SELCHANGE) {
            changeSampleRate();
        } else if (id == kBufferSizeComboId && notification == CBN_SELCHANGE) {
            changeBufferSize();
        } else if (id == kRefreshAudioButtonId && notification == BN_CLICKED) {
            refreshAudioDeviceList();
        } else if (id == 2202 && notification == BN_CLICKED) {
            const bool down = SendMessageW(softCheck, BM_GETCHECK, 0, 0) == BST_CHECKED;
            commands.push({kControlChange, 0, 67, down ? 127 : 0, 0.0f});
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

    bool isAudioFormatSupported(int sampleRate) const {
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

    void loadAudioSettings() {
        wchar_t appData[MAX_PATH] {};
        const DWORD written = GetEnvironmentVariableW(
            L"APPDATA", appData, static_cast<DWORD>(std::size(appData)));
        if (written > 0 && written < std::size(appData)) {
            std::wstring folder(appData, written);
            folder += L"\\Fmvst Piano";
            CreateDirectoryW(folder.c_str(), nullptr);
            settingsFilePath = folder + L"\\settings.ini";
        }
        if (settingsFilePath.empty())
            settingsFilePath = L".\\FmvstPiano.ini";

        wchar_t savedDevice[256] {};
        GetPrivateProfileStringW(L"Audio", L"OutputDevice",
            L"Windows default output", savedDevice,
            static_cast<DWORD>(std::size(savedDevice)), settingsFilePath.c_str());
        preferredAudioDeviceName = savedDevice;

        const int savedRate = GetPrivateProfileIntW(
            L"Audio", L"SampleRate", kDefaultAudioRate, settingsFilePath.c_str());
        if (savedRate == 44100 || savedRate == 48000 || savedRate == 96000)
            currentAudioRate = savedRate;

        const int savedFrames = GetPrivateProfileIntW(
            L"Audio", L"BlockSize", kDefaultAudioFrames, settingsFilePath.c_str());
        if (savedFrames == 128 || savedFrames == 256 || savedFrames == 512 ||
            savedFrames == 1024 || savedFrames == 2048)
            currentAudioFrames = savedFrames;
    }

    void saveAudioSettings() const {
        if (settingsFilePath.empty())
            return;
        WritePrivateProfileStringW(L"Audio", L"OutputDevice",
            selectedAudioDeviceName.c_str(), settingsFilePath.c_str());

        wchar_t number[24] {};
        swprintf_s(number, L"%d", currentAudioRate);
        WritePrivateProfileStringW(L"Audio", L"SampleRate",
            number, settingsFilePath.c_str());

        swprintf_s(number, L"%d", currentAudioFrames);
        WritePrivateProfileStringW(L"Audio", L"BlockSize",
            number, settingsFilePath.c_str());
    }

    void refreshAudioDevices() {
        SendMessageW(audioDeviceCombo, CB_RESETCONTENT, 0, 0);
        audioDeviceNames.clear();

        const auto addDevice = [this](UINT id, const std::wstring& name) {
            const LRESULT item = SendMessageW(audioDeviceCombo, CB_ADDSTRING, 0,
                                              reinterpret_cast<LPARAM>(name.c_str()));
            if (item == CB_ERR || item == CB_ERRSPACE)
                return;
            SendMessageW(audioDeviceCombo, CB_SETITEMDATA,
                         static_cast<WPARAM>(item), static_cast<LPARAM>(id));
            audioDeviceNames.push_back(name);
        };

        addDevice(WAVE_MAPPER, L"Windows default output");
        const UINT count = waveOutGetNumDevs();
        for (UINT i = 0; i < count; ++i) {
            WAVEOUTCAPSW caps {};
            if (waveOutGetDevCapsW(static_cast<UINT_PTR>(i), &caps, sizeof(caps))
                == MMSYSERR_NOERROR)
                addDevice(i, caps.szPname);
        }

        LRESULT selectedItem = 0;
        for (size_t i = 0; i < audioDeviceNames.size(); ++i) {
            if (audioDeviceNames[i] == preferredAudioDeviceName) {
                selectedItem = static_cast<LRESULT>(i);
                break;
            }
        }
        SendMessageW(audioDeviceCombo, CB_SETCURSEL,
                     static_cast<WPARAM>(selectedItem), 0);
        audioDeviceId = static_cast<UINT>(SendMessageW(
            audioDeviceCombo, CB_GETITEMDATA, static_cast<WPARAM>(selectedItem), 0));
        selectedAudioDeviceName = audioDeviceNames.empty()
            ? L"Windows default output"
            : audioDeviceNames[static_cast<size_t>(selectedItem)];
        preferredAudioDeviceName = selectedAudioDeviceName;
        refreshSampleRates();
        refreshBufferSizes();
        updateAudioInfo();
    }

    void refreshSampleRates() {
        SendMessageW(sampleRateCombo, CB_RESETCONTENT, 0, 0);
        const std::array<int, 3> rates = {44100, 48000, 96000};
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
            SendMessageW(sampleRateCombo, CB_SETITEMDATA,
                         static_cast<WPARAM>(item), static_cast<LPARAM>(rate));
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
        const std::array<int, 5> sizes = {128, 256, 512, 1024, 2048};
        for (const int frames : sizes) {
            wchar_t label[32] {};
            swprintf_s(label, L"%d samples", frames);
            const LRESULT item = SendMessageW(bufferSizeCombo, CB_ADDSTRING, 0,
                                              reinterpret_cast<LPARAM>(label));
            if (item == CB_ERR || item == CB_ERRSPACE)
                continue;
            SendMessageW(bufferSizeCombo, CB_SETITEMDATA,
                         static_cast<WPARAM>(item), static_cast<LPARAM>(frames));
            if (frames == currentAudioFrames)
                SendMessageW(bufferSizeCombo, CB_SETCURSEL,
                             static_cast<WPARAM>(item), 0);
        }
    }

    void updateAudioInfo() {
        if (audioInfoLabel == nullptr)
            return;
        wchar_t info[128] {};
        const double blockMs = currentAudioRate > 0
                                   ? 1000.0 * currentAudioFrames / currentAudioRate : 0.0;
        swprintf_s(info, L"%d samples  |  %.2f ms/block  |  3 queued",
                   currentAudioFrames, blockMs);
        SetWindowTextW(audioInfoLabel, info);
    }

    void refreshAudioDeviceList() {
        preferredAudioDeviceName = selectedAudioDeviceName;
        releaseAllNotes();
        stopAudio();
        refreshAudioDevices();
        renderer->prepare(currentAudioRate);
        updateAudioInfo();
        startAudio();
    }

    void changeAudioDevice() {
        const LRESULT selection = SendMessageW(audioDeviceCombo, CB_GETCURSEL, 0, 0);
        if (selection == CB_ERR)
            return;
        audioDeviceId = static_cast<UINT>(SendMessageW(
            audioDeviceCombo, CB_GETITEMDATA, static_cast<WPARAM>(selection), 0));
        selectedAudioDeviceName = selection >= 0 &&
            static_cast<size_t>(selection) < audioDeviceNames.size()
                ? audioDeviceNames[static_cast<size_t>(selection)]
                : L"Selected output";
        // Close the current waveOut handle before querying formats for the new device.
        stopAudio();
        refreshSampleRates();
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
        if (frames <= 0 || frames > kMaximumAudioFrames || frames == currentAudioFrames)
            return;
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

    void startAudio() {
        audioError.store(MMSYSERR_NOERROR);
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
        swprintf_s(status, L"Audio ready  |  %ls  |  %d Hz",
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
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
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

    void paint() {
        PAINTSTRUCT ps {};
        HDC dc = BeginPaint(hwnd, &ps);
        RECT client {};
        GetClientRect(hwnd, &client);

        HBRUSH background = CreateSolidBrush(RGB(22, 25, 31));
        FillRect(dc, &client, background);
        DeleteObject(background);

        // A single raised control surface groups MIDI and audio setup above the
        // instrument view, matching the application's dark navy visual language.
        RECT setupPanel {14, 12, client.right - 14, 94};
        HBRUSH panelBrush = CreateSolidBrush(RGB(31, 38, 49));
        HPEN panelPen = CreatePen(PS_SOLID, 1, RGB(55, 66, 82));
        HGDIOBJ oldPanelBrush = SelectObject(dc, panelBrush);
        HGDIOBJ oldPanelPen = SelectObject(dc, panelPen);
        RoundRect(dc, setupPanel.left, setupPanel.top, setupPanel.right,
                  setupPanel.bottom, 14, 14);
        SelectObject(dc, oldPanelBrush);
        SelectObject(dc, oldPanelPen);
        DeleteObject(panelPen);
        DeleteObject(panelBrush);

        HPEN dividerPen = CreatePen(PS_SOLID, 1, RGB(58, 70, 86));
        HGDIOBJ oldDividerPen = SelectObject(dc, dividerPen);
        MoveToEx(dc, 24, 50, nullptr);
        LineTo(dc, client.right - 24, 50);
        SelectObject(dc, oldDividerPen);
        DeleteObject(dividerPen);

        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(238, 241, 245));

        RECT heading {24, 102, 640, 140};
        HFONT large = CreateFontW(30, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
                                  DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                  CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
        HGDIOBJ oldFont = SelectObject(dc, large);
        DrawTextW(dc, L"Fmvst Piano", -1, &heading, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        SelectObject(dc, oldFont);
        DeleteObject(large);

        SetTextColor(dc, RGB(165, 176, 190));
        RECT tagline {24, 140, 635, 174};
        wchar_t taglineText[128] {};
        swprintf_s(taglineText, L"Measured piano engine  |  88-key range  |  %d Hz stereo",
                   currentAudioRate);
        DrawTextW(dc, taglineText, -1, &tagline, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        RECT instructions {24, 174, 640, 207};
        DrawTextW(dc, L"Click keys or use MIDI / computer keyboard. Space = full sustain.",
                  -1, &instructions, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

        drawPianoKeyboard(dc, client);
        EndPaint(hwnd, &ps);
    }

    static bool isWhiteKey(int note) {
        const int pitchClass = note % 12;
        return pitchClass == 0 || pitchClass == 2 || pitchClass == 4 ||
               pitchClass == 5 || pitchClass == 7 || pitchClass == 9 ||
               pitchClass == 11;
    }

    int whiteKeyCount() const {
        int count = 0;
        for (int note = 21; note <= 108; ++note)
            if (isWhiteKey(note))
                ++count;
        return count;
    }

    RECT keyboardArea(const RECT& client) const {
        // Reserve a dedicated row below the keys for the A0/C4/C8 labels.
        // Keep this inside the client area even at the minimum window height.
        const LONG bottom = client.bottom - 40;
        return RECT{24, bottom - 140, client.right - 24, bottom};
    }

    RECT noteRect(int note, const RECT& keyboard) const {
        const int totalWhite = whiteKeyCount();
        const double whiteWidth = static_cast<double>(keyboard.right - keyboard.left) / totalWhite;
        int whiteBefore = 0;
        if (isWhiteKey(note)) {
            for (int n = 21; n < note; ++n)
                if (isWhiteKey(n))
                    ++whiteBefore;
            const LONG left = keyboard.left + static_cast<LONG>(whiteBefore * whiteWidth);
            const LONG right = keyboard.left + static_cast<LONG>((whiteBefore + 1) * whiteWidth);
            return RECT{left, keyboard.top, right, keyboard.bottom};
        }

        for (int n = 21; n < note; ++n)
            if (isWhiteKey(n))
                ++whiteBefore;
        const double center = keyboard.left + (whiteBefore - 0.02) * whiteWidth;
        const LONG width = static_cast<LONG>(whiteWidth * 0.62);
        const LONG left = static_cast<LONG>(center - width * 0.5);
        const LONG right = left + width;
        return RECT{left, keyboard.top, right, keyboard.top +
                    static_cast<LONG>((keyboard.bottom - keyboard.top) * 0.62)};
    }

    void drawPianoKeyboard(HDC dc, const RECT& client) {
        const RECT keyboard = keyboardArea(client);
        HBRUSH whiteBrush = CreateSolidBrush(RGB(242, 243, 245));
        HBRUSH blackBrush = CreateSolidBrush(RGB(30, 33, 39));
        HBRUSH activeBrush = CreateSolidBrush(RGB(120, 176, 225));
        HPEN borderPen = CreatePen(PS_SOLID, 1, RGB(110, 119, 130));
        HGDIOBJ oldPen = SelectObject(dc, borderPen);

        for (int note = 21; note <= 108; ++note) {
            if (!isWhiteKey(note))
                continue;
            const RECT rect = noteRect(note, keyboard);
            FillRect(dc, &rect, computerHeldNotes[static_cast<size_t>(note)] ||
                mouseHeldNote == note ? activeBrush : whiteBrush);
            Rectangle(dc, rect.left, rect.top, rect.right, rect.bottom);
        }
        for (int note = 21; note <= 108; ++note) {
            if (isWhiteKey(note))
                continue;
            const RECT rect = noteRect(note, keyboard);
            FillRect(dc, &rect, computerHeldNotes[static_cast<size_t>(note)] ||
                mouseHeldNote == note ? activeBrush : blackBrush);
            Rectangle(dc, rect.left, rect.top, rect.right, rect.bottom);
        }

        SelectObject(dc, oldPen);
        DeleteObject(borderPen);
        DeleteObject(whiteBrush);
        DeleteObject(blackBrush);
        DeleteObject(activeBrush);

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

    void handleMouseDown(int x, int y) {
        const int note = hitTestPiano(x, y);
        if (note < 0)
            return;
        SetCapture(hwnd);
        mouseHeldNote = note;
        commands.push({kNoteOn, 0, note, 100, 0.0f});
        InvalidateRect(hwnd, nullptr, FALSE);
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
                InvalidateRect(hwnd, nullptr, FALSE);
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
        InvalidateRect(hwnd, nullptr, FALSE);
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
        InvalidateRect(hwnd, nullptr, FALSE);
    }

    void releaseComputerKeys() {
        for (int note = 21; note <= 108; ++note) {
            if (computerHeldNotes[static_cast<size_t>(note)]) {
                computerHeldNotes[static_cast<size_t>(note)] = false;
                commands.push({kNoteOff, 0, note, 0, 0.0f});
            }
        }
        setSustainDepth(0);
        InvalidateRect(hwnd, nullptr, FALSE);
    }

    void releaseAllNotes() {
        releaseMouseNote();
        releaseComputerKeys();
        for (int channel = 0; channel < 16; ++channel)
            commands.push({kControlChange, channel, 123, 0, 0.0f});
    }

public:
    static bool runSelfTest() {
        const std::array<int, 3> sampleRates = {44100, 48000, 96000};
        for (const int sampleRate : sampleRates) {
            CommandQueue queue;
            auto testRenderer = std::make_unique<PianoRenderer>(queue);
            testRenderer->prepare(sampleRate);
            queue.push({kNoteOn, 0, 60, 100, 0.0f});

            std::array<short, 256 * 2> pcm {};
            long peak = 0;
            long earlyPeak = 0;
            long bodyPeak = 0;
            long tailPeak = 0;
            const int totalFrames = static_cast<int>(sampleRate * 0.75);
            int rendered = 0;
            while (rendered < totalFrames) {
                const int frames = std::min<int>(256, totalFrames - rendered);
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
        return true;
    }
private:
    CommandQueue commands;
    std::unique_ptr<PianoRenderer> renderer;
    HBRUSH controlBackgroundBrush = nullptr;
    HWND hwnd = nullptr;
    HWND midiCombo = nullptr;
    HWND statusLabel = nullptr;
    HWND audioDeviceCombo = nullptr;
    HWND refreshAudioButton = nullptr;
    HWND sampleRateCombo = nullptr;
    HWND bufferSizeCombo = nullptr;
    HWND audioInfoLabel = nullptr;
    HWND sustainTrack = nullptr;
    HWND sustainValueLabel = nullptr;
    HWND softCheck = nullptr;
    HMIDIIN midiInput = nullptr;
    HWAVEOUT waveOut = nullptr;
    std::array<AudioBuffer, kAudioBufferCount> audioBuffers {};
    std::vector<std::wstring> audioDeviceNames;
    std::wstring selectedAudioDeviceName {L"Windows default output"};
    std::wstring preferredAudioDeviceName {L"Windows default output"};
    std::wstring settingsFilePath;
    UINT audioDeviceId = WAVE_MAPPER;
    int currentAudioRate = kDefaultAudioRate;
    int currentAudioFrames = kDefaultAudioFrames;
    HANDLE audioBufferEvent = nullptr;
    std::thread audioWorker;
    std::array<Slider, 5> sliderData {};
    std::vector<UINT> midiDeviceIds;
    std::array<bool, 128> computerHeldNotes {};
    std::atomic<bool> audioRunning {false};
    std::atomic<MMRESULT> audioError {MMSYSERR_NOERROR};
    int preparedBufferCount = 0;
    int mouseHeldNote = -1;
};

} // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int showCommand) {
    if (wcsstr(GetCommandLineW(), L"--self-test") != nullptr)
        return App::runSelfTest() ? 0 : 3;

    App app;
    return app.run(instance, showCommand);
}
