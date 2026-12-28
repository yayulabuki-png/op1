// Shared native progress window for the Standalone and VST3 measurement workflows.
// The JSON snapshot is a transport boundary: the native C++ engine can publish
// the same schema directly once the Python worker has been retired.
#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <commctrl.h>

#include <algorithm>
#include <cmath>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace fmvst::measurement_ui {

struct ProgressSnapshot {
    std::wstring stage;
    std::wstring currentFile;
    std::wstring message;
    int completed = 0;
    int total = 0;
    int successes = 0;
    int failures = 0;
    int midi = -1;
    int velocity = -1;
    double elapsedSeconds = 0.0;
    double remainingSeconds = -1.0;
    bool terminal = false;
    bool failed = false;
    bool cancelled = false;
};

inline std::string readUtf8File(const std::filesystem::path& path) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream)
        return {};
    return std::string(std::istreambuf_iterator<char>(stream),
                       std::istreambuf_iterator<char>());
}

inline std::wstring utf8ToWide(const std::string& value) {
    if (value.empty())
        return {};
    const int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
        value.data(), static_cast<int>(value.size()), nullptr, 0);
    if (count <= 0)
        return {};
    std::wstring result(static_cast<size_t>(count), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
        static_cast<int>(value.size()), result.data(), count);
    return result;
}

inline std::string jsonString(const std::string& json, const char* key) {
    const std::string token = std::string("\"") + key + "\"";
    size_t at = json.find(token);
    if (at == std::string::npos)
        return {};
    at = json.find(':', at + token.size());
    if (at == std::string::npos)
        return {};
    at = json.find('"', at + 1);
    if (at == std::string::npos)
        return {};
    ++at;
    std::string value;
    bool escaped = false;
    for (; at < json.size(); ++at) {
        const char c = json[at];
        if (escaped) {
            switch (c) {
            case '"': value.push_back('"'); break;
            case '\\': value.push_back('\\'); break;
            case '/': value.push_back('/'); break;
            case 'n': value.push_back('\n'); break;
            case 'r': value.push_back('\r'); break;
            case 't': value.push_back('\t'); break;
            default: value.push_back(c); break;
            }
            escaped = false;
        } else if (c == '\\') {
            escaped = true;
        } else if (c == '"') {
            break;
        } else {
            value.push_back(c);
        }
    }
    return value;
}

inline double jsonNumber(const std::string& json, const char* key,
                         double fallback = 0.0) {
    const std::string token = std::string("\"") + key + "\"";
    size_t at = json.find(token);
    if (at == std::string::npos)
        return fallback;
    at = json.find(':', at + token.size());
    if (at == std::string::npos)
        return fallback;
    ++at;
    while (at < json.size() && (json[at] == ' ' || json[at] == '\t'))
        ++at;
    try {
        size_t consumed = 0;
        const double result = std::stod(json.substr(at), &consumed);
        return consumed > 0 && std::isfinite(result) ? result : fallback;
    } catch (...) {
        return fallback;
    }
}

inline bool jsonBool(const std::string& json, const char* key,
                     bool fallback = false) {
    const std::string token = std::string("\"") + key + "\"";
    size_t at = json.find(token);
    if (at == std::string::npos)
        return fallback;
    at = json.find(':', at + token.size());
    if (at == std::string::npos)
        return fallback;
    const size_t value = json.find_first_not_of(" \t\r\n", at + 1);
    if (value == std::string::npos)
        return fallback;
    if (json.compare(value, 4, "true") == 0)
        return true;
    if (json.compare(value, 5, "false") == 0)
        return false;
    return fallback;
}

inline ProgressSnapshot readProgressSnapshot(const std::filesystem::path& path) {
    ProgressSnapshot result;
    const std::string json = readUtf8File(path);
    if (json.empty())
        return result;
    result.stage = utf8ToWide(jsonString(json, "stage"));
    result.currentFile = utf8ToWide(jsonString(json, "current_file"));
    result.message = utf8ToWide(jsonString(json, "message"));
    result.completed = std::max(0, static_cast<int>(jsonNumber(json, "completed")));
    result.total = std::max(0, static_cast<int>(jsonNumber(json, "total")));
    result.successes = std::max(0, static_cast<int>(jsonNumber(json, "successes")));
    result.failures = std::max(0, static_cast<int>(jsonNumber(json, "failures")));
    result.midi = static_cast<int>(jsonNumber(json, "midi", -1));
    result.velocity = static_cast<int>(jsonNumber(json, "velocity", -1));
    result.elapsedSeconds = std::max(0.0, jsonNumber(json, "elapsed_seconds"));
    result.remainingSeconds = jsonNumber(json, "remaining_seconds", -1.0);
    result.terminal = jsonBool(json, "terminal");
    result.failed = jsonBool(json, "failed");
    result.cancelled = jsonBool(json, "cancelled");
    return result;
}

class ProgressWindow {
public:
    ProgressWindow() = default;
    ~ProgressWindow() { close(); }
    ProgressWindow(const ProgressWindow&) = delete;
    ProgressWindow& operator=(const ProgressWindow&) = delete;

    bool show(HWND owner, const std::filesystem::path& progressFile,
              const wchar_t* title = L"PURE PIANO  ·  Measurement",
              bool allowCancel = false) {
        close();
        progressFile_ = progressFile;
        allowCancel_ = allowCancel;
        cancelRequested_ = false;
        INITCOMMONCONTROLSEX controls {};
        controls.dwSize = sizeof(controls);
        controls.dwICC = ICC_PROGRESS_CLASS;
        InitCommonControlsEx(&controls);
        if (!registerClass())
            return false;
        window_ = CreateWindowExW(
            WS_EX_DLGMODALFRAME,
            className(), title,
            WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_VISIBLE,
            CW_USEDEFAULT, CW_USEDEFAULT, 620, 340,
            owner, nullptr, GetModuleHandleW(nullptr), this);
        if (window_ == nullptr)
            return false;
        RECT bounds {};
        GetWindowRect(window_, &bounds);
        const int width = bounds.right - bounds.left;
        const int height = bounds.bottom - bounds.top;
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &bounds, 0);
        SetWindowPos(window_, HWND_TOP,
            bounds.left + ((bounds.right - bounds.left) - width) / 2,
            bounds.top + ((bounds.bottom - bounds.top) - height) / 2,
            0, 0, SWP_NOSIZE | SWP_NOACTIVATE);
        refresh();
        SetTimer(window_, 1, 250, nullptr);
        return true;
    }

    void close() noexcept {
        if (window_ != nullptr) {
            KillTimer(window_, 1);
            DestroyWindow(window_);
            window_ = nullptr;
        }
        stageLabel_ = nullptr;
        fileLabel_ = nullptr;
        noteLabel_ = nullptr;
        countsLabel_ = nullptr;
        timeLabel_ = nullptr;
        detailLabel_ = nullptr;
        progressBar_ = nullptr;
        cancelButton_ = nullptr;
        allowCancel_ = false;
        cancelRequested_ = false;
        hasHostOverride_ = false;
        hostOverride_ = {};
    }

    bool visible() const noexcept {
        return window_ != nullptr && IsWindowVisible(window_) != FALSE;
    }

    void setHostResult(const std::wstring& message, bool failed) {
        hostOverride_ = readProgressSnapshot(progressFile_);
        const bool keepWorkerDiagnostic =
            failed && hostOverride_.terminal && hostOverride_.failed &&
            !hostOverride_.message.empty();
        const bool keepWorkerCancellation =
            !failed && hostOverride_.terminal && hostOverride_.cancelled;
        if (!keepWorkerDiagnostic && !keepWorkerCancellation) {
            hostOverride_.stage = failed ? L"Measurement failed" : L"Measurement complete";
            hostOverride_.message = message;
            hostOverride_.terminal = true;
            hostOverride_.failed = failed;
        }
        hasHostOverride_ = true;
        refresh();
    }

private:
    static constexpr int kPadding = 22;
    static const wchar_t* className() {
        return L"PurePianoMeasurementProgressWindow";
    }

    static bool registerClass() {
        static const bool registered = [] {
            WNDCLASSEXW wc {};
            wc.cbSize = sizeof(wc);
            wc.lpfnWndProc = &ProgressWindow::windowProc;
            wc.hInstance = GetModuleHandleW(nullptr);
            wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
            wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
            wc.lpszClassName = className();
            return RegisterClassExW(&wc) != 0 ||
                   GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
        }();
        return registered;
    }

    static LRESULT CALLBACK windowProc(HWND window, UINT message,
                                       WPARAM wParam, LPARAM lParam) {
        auto* self = reinterpret_cast<ProgressWindow*>(
            GetWindowLongPtrW(window, GWLP_USERDATA));
        if (message == WM_NCCREATE) {
            const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lParam);
            self = static_cast<ProgressWindow*>(create->lpCreateParams);
            if (self != nullptr) {
                self->window_ = window;
                SetWindowLongPtrW(window, GWLP_USERDATA,
                                  reinterpret_cast<LONG_PTR>(self));
            }
        }
        if (self != nullptr)
            return self->handleMessage(message, wParam, lParam);
        return DefWindowProcW(window, message, wParam, lParam);
    }

    HWND makeLabel(const wchar_t* text, int x, int y, int width, int height,
                   DWORD style = SS_LEFT) {
        return CreateWindowExW(0, L"STATIC", text,
            WS_CHILD | WS_VISIBLE | style,
            x, y, width, height, window_, nullptr,
            GetModuleHandleW(nullptr), nullptr);
    }

    void createControls() {
        const int width = 576;
        makeLabel(L"MEASUREMENT STAGE", kPadding, 18, width, 18);
        stageLabel_ = makeLabel(L"Preparing library…", kPadding, 38, width, 25);
        progressBar_ = CreateWindowExW(0, PROGRESS_CLASSW, L"",
            WS_CHILD | WS_VISIBLE | PBS_SMOOTH | PBS_MARQUEE,
            kPadding, 72, width, 20, window_, nullptr,
            GetModuleHandleW(nullptr), nullptr);
        SendMessageW(progressBar_, PBM_SETRANGE32, 0, 1000);
        makeLabel(L"CURRENT FILE", kPadding, 108, width, 16);
        fileLabel_ = makeLabel(L"Waiting for worker…", kPadding, 127, width, 22);
        noteLabel_ = makeLabel(L"Note / velocity: —", kPadding, 153, width, 20);
        countsLabel_ = makeLabel(L"Profiles: 0 / 0     Succeeded: 0     Failed: 0",
            kPadding, 178, width, 20);
        timeLabel_ = makeLabel(L"Elapsed: 0:00     Remaining: estimating…",
            kPadding, 202, width, 20);
        detailLabel_ = makeLabel(L"Starting measurement…", kPadding, 230,
            width, 40, SS_LEFT);
        if (allowCancel_) {
            cancelButton_ = CreateWindowExW(
                0, L"BUTTON", L"Cancel measurement",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                430, 278, 146, 28, window_,
                reinterpret_cast<HMENU>(static_cast<INT_PTR>(1001)),
                GetModuleHandleW(nullptr), nullptr);
        }
    }

    void setText(HWND control, const std::wstring& value) {
        if (control != nullptr)
            SetWindowTextW(control, value.c_str());
    }

    static std::wstring formatDuration(double seconds) {
        if (!std::isfinite(seconds) || seconds < 0.0)
            return L"estimating…";
        const auto total = static_cast<unsigned long long>(seconds);
        const auto hours = total / 3600;
        const auto minutes = (total / 60) % 60;
        const auto remainder = total % 60;
        wchar_t buffer[48] {};
        if (hours > 0)
            swprintf_s(buffer, L"%llu:%02llu:%02llu", hours, minutes, remainder);
        else
            swprintf_s(buffer, L"%llu:%02llu", minutes, remainder);
        return buffer;
    }

    void refresh() {
        if (window_ == nullptr)
            return;
        const ProgressSnapshot state = hasHostOverride_
            ? hostOverride_ : readProgressSnapshot(progressFile_);
        if (!state.stage.empty())
            setText(stageLabel_, state.stage);
        if (!state.currentFile.empty())
            setText(fileLabel_, state.currentFile);
        wchar_t note[96] {};
        if (state.midi >= 0 && state.velocity >= 0) {
            static const wchar_t* names[] = {
                L"C", L"C#", L"D", L"D#", L"E", L"F",
                L"F#", L"G", L"G#", L"A", L"A#", L"B"
            };
            wchar_t noteName[16] {};
            swprintf_s(noteName, L"%ls%d", names[state.midi % 12],
                       state.midi / 12 - 1);
            swprintf_s(note, L"Key: %d (%ls)     Velocity: %d",
                state.midi, noteName, state.velocity);
        } else {
            swprintf_s(note, L"Note / velocity: —");
        }
        setText(noteLabel_, note);

        wchar_t counts[192] {};
        if (state.total > 0) {
            swprintf_s(counts,
                L"Profiles: %d / %d     Succeeded: %d     Failed: %d",
                state.completed, state.total, state.successes, state.failures);
            const int position = static_cast<int>(std::clamp(
                1000.0 * state.completed / state.total, 0.0, 1000.0));
            SendMessageW(progressBar_, PBM_SETPOS, position, 0);
        } else {
            swprintf_s(counts, L"Profiles: discovering…     Succeeded: %d     Failed: %d",
                state.successes, state.failures);
            SendMessageW(progressBar_, PBM_SETMARQUEE, TRUE, 0);
        }
        setText(countsLabel_, counts);

        const std::wstring time = L"Elapsed: " +
            formatDuration(state.elapsedSeconds) + L"     Remaining: " +
            formatDuration(state.remainingSeconds);
        setText(timeLabel_, time);
        setText(detailLabel_, state.message.empty()
            ? L"Analyzing isolated note recordings…" : state.message);

        if (cancelButton_ != nullptr) {
            if (state.cancelled) {
                setText(stageLabel_, L"Measurement cancelled");
                EnableWindow(cancelButton_, FALSE);
            } else if (state.terminal) {
                EnableWindow(cancelButton_, FALSE);
                setText(cancelButton_, L"Finished");
            } else if (cancelRequested_) {
                EnableWindow(cancelButton_, FALSE);
                setText(cancelButton_, L"Cancelling…");
            }
        }
        if (state.terminal) {
            KillTimer(window_, 1);
            SendMessageW(progressBar_, PBM_SETMARQUEE, FALSE, 0);
            if (state.cancelled) {
                setText(stageLabel_, L"Measurement cancelled");
            } else if (state.failed) {
                setText(stageLabel_, L"Measurement failed");
            } else {
                SendMessageW(progressBar_, PBM_SETPOS, 1000, 0);
                setText(stageLabel_, L"Measurement complete");
            }
        }
    }

    LRESULT handleMessage(UINT message, WPARAM wParam, LPARAM lParam) {
        switch (message) {
        case WM_CREATE:
            createControls();
            return 0;
        case WM_TIMER:
            if (wParam == 1) {
                refresh();
                return 0;
            }
            break;
        case WM_COMMAND:
            if (LOWORD(wParam) == 1001 && HIWORD(wParam) == BN_CLICKED &&
                allowCancel_ && !cancelRequested_) {
                const std::filesystem::path cancelPath(
                    progressFile_.wstring() + L".cancel");
                std::ofstream marker(cancelPath, std::ios::binary | std::ios::trunc);
                marker << "cancel";
                marker.close();
                if (marker.good()) {
                    cancelRequested_ = true;
                    EnableWindow(cancelButton_, FALSE);
                    setText(cancelButton_, L"Cancelling…");
                    setText(detailLabel_,
                        L"Cancellation requested. Waiting for the current analysis block to stop safely…");
                } else {
                    setText(detailLabel_,
                        L"Could not create the cancellation signal file.");
                }
                return 0;
            }
            break;
        case WM_CLOSE:
            // Closing the view hides progress but does not silently kill the worker.
            ShowWindow(window_, SW_HIDE);
            return 0;
        case WM_DESTROY:
            return 0;
        case WM_NCDESTROY: {
            const HWND destroyed = window_;
            SetWindowLongPtrW(destroyed, GWLP_USERDATA, 0);
            window_ = nullptr;
            return DefWindowProcW(destroyed, message, wParam, lParam);
        }
        }
        return DefWindowProcW(window_, message, wParam, lParam);
    }

    HWND window_ = nullptr;
    HWND stageLabel_ = nullptr;
    HWND fileLabel_ = nullptr;
    HWND noteLabel_ = nullptr;
    HWND countsLabel_ = nullptr;
    HWND timeLabel_ = nullptr;
    HWND detailLabel_ = nullptr;
    HWND progressBar_ = nullptr;
    HWND cancelButton_ = nullptr;
    std::filesystem::path progressFile_;
    bool allowCancel_ = false;
    bool cancelRequested_ = false;
    ProgressSnapshot hostOverride_ {};
    bool hasHostOverride_ = false;
};

} // namespace fmvst::measurement_ui
