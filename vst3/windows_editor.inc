// Native Win32 editor view for the VST3 build.
// This file is included from op1_piano.cpp inside its private implementation
// namespace so the editor can talk to the matching processor instance.
class FmvstPianoView final : public FObject, public IPlugView {
public:
    FmvstPianoView(FmvstPiano* processor, IEditController* controller)
        : processor_(processor), controller_(controller) {
        rect_ = {0, 0, kEditorWidth, kEditorHeight};
    }

    ~FmvstPianoView() override {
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
    }

    OBJ_METHODS(FmvstPianoView, FObject)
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
        if (newSize->getWidth() < kEditorWidth ||
            newSize->getHeight() < kEditorHeight)
            return kResultFalse;
        rect_ = *newSize;
        MoveWindow(hwnd_, 0, 0, newSize->getWidth(), newSize->getHeight(), TRUE);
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
    static constexpr int kEditorHeight = 560;
    static constexpr int kKeyboardLeft = 22;
    static constexpr int kKeyboardTop = 408;
    static constexpr int kKeyboardWidth = 776;
    static constexpr int kKeyboardHeight = 126;
    static constexpr int kEditorTimer = 0x5F31;
    static constexpr int kPresetsButton = 8101;
    static constexpr int kMeasurementButton = 8102;
    static constexpr int kSoftButton = 8103;
    static constexpr int kStatusLabel = 8104;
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
        return L"FmvstPianoVst3EditorWindow";
    }

    static bool registerWindowClass() {
        static std::once_flag once;
        static bool registered = false;
        std::call_once(once, [] {
            WNDCLASSEXW wc {};
            wc.cbSize = sizeof(wc);
            wc.style = CS_HREDRAW | CS_VREDRAW;
            wc.lpfnWndProc = &FmvstPianoView::windowProc;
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
        FmvstPianoView* self = reinterpret_cast<FmvstPianoView*>(
            GetWindowLongPtrW(window, GWLP_USERDATA));
        if (message == WM_NCCREATE) {
            const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lParam);
            self = static_cast<FmvstPianoView*>(create->lpCreateParams);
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

        presetsButton_ = makeControl(L"BUTTON", L"PRESETS  v",
                                     BS_PUSHBUTTON | WS_TABSTOP, kPresetsButton);
        measurementButton_ = makeControl(L"BUTTON", L"MEASUREMENT  v",
                                          BS_PUSHBUTTON | WS_TABSTOP,
                                          kMeasurementButton);
        hostLabel_ = makeControl(L"STATIC", L"MIDI INPUT  |  FROM HOST",
                                 SS_LEFT | SS_CENTERIMAGE, 8110);
        statusLabel_ = makeControl(L"STATIC", L"Factory measured piano active",
                                   SS_LEFT | SS_CENTERIMAGE, kStatusLabel);

        sliders_ = {{
            {kBrightnessId, L"BRIGHTNESS", nullptr, nullptr, nullptr, 24, 142},
            {kWarmthId, L"WARMTH", nullptr, nullptr, nullptr, 410, 142},
            {kResonanceId, L"STRING RESONANCE", nullptr, nullptr, nullptr, 24, 222},
            {kSpaceId, L"ROOM", nullptr, nullptr, nullptr, 410, 222},
            {kOutputId, L"OUTPUT", nullptr, nullptr, nullptr, 24, 302},
            {kSustainId, L"SUSTAIN DEPTH", nullptr, nullptr, nullptr, 410, 302}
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
        place(statusLabel_, 22, 79, 776, 28);

        for (auto& slider : sliders_) {
            place(slider.label, slider.x, slider.y, 290, 18);
            place(slider.value, slider.x + 300, slider.y, 66, 18);
            place(slider.track, slider.x, slider.y + 22, 366, 28);
        }
        place(softButton_, 650, 330, 148, 30);
        InvalidateRect(hwnd_, nullptr, TRUE);
    }

    void syncParameters() {
        if (controller_ == nullptr)
            return;
        for (auto& slider : sliders_) {
            const int value = static_cast<int>(std::lround(
                std::clamp(controller_->getParamNormalized(slider.parameter),
                           0.0, 1.0) * 100.0));
            if (slider.track != nullptr)
                SendMessageW(slider.track, TBM_SETPOS, TRUE, value);
            updateSliderValue(slider, value);
        }
        const bool soft = controller_->getParamNormalized(kSoftPedalId) >= 0.5;
        if (softButton_ != nullptr)
            SendMessageW(softButton_, BM_SETCHECK, soft ? BST_CHECKED : BST_UNCHECKED, 0);
    }

    void updateSliderValue(Slider& slider, int value) {
        if (slider.value == nullptr)
            return;
        wchar_t text[24] {};
        swprintf_s(text, L"%d%%", value);
        SetWindowTextW(slider.value, text);
    }

    void performParameterEdit(ParamID id, double value) {
        if (controller_ == nullptr)
            return;
        const double normalized = std::clamp(value, 0.0, 1.0);
        controller_->beginEdit(id);
        controller_->performEdit(id, normalized);
        controller_->endEdit(id);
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
                        L"Measure WAV/AIFF or Kontakt-exported folder...");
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

    static bool chooseFolder(std::filesystem::path& folder, HWND owner) {
        HRESULT ole = OleInitialize(nullptr);
        if (FAILED(ole))
            return false;
        BROWSEINFOW browse {};
        browse.hwndOwner = owner;
        browse.lpszTitle = L"Choose a folder containing isolated piano-note WAV/AIFF recordings";
        browse.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE | BIF_EDITBOX;
        PIDLIST_ABSOLUTE item = SHBrowseForFolderW(&browse);
        bool success = false;
        if (item != nullptr) {
            wchar_t selected[32768] {};
            success = SHGetPathFromIDListW(item, selected) != FALSE;
            if (success)
                folder = selected;
            CoTaskMemFree(item);
        }
        OleUninitialize();
        return success;
    }

    static bool chooseMapping(std::filesystem::path& mapping, HWND owner) {
        wchar_t fileName[32768] {};
        OPENFILENAMEW dialog {};
        dialog.lStructSize = sizeof(dialog);
        dialog.hwndOwner = owner;
        dialog.lpstrFilter = L"Sample mapping CSV (*.csv)\0*.csv\0All files (*.*)\0*.*\0\0";
        dialog.lpstrFile = fileName;
        dialog.nMaxFile = static_cast<DWORD>(std::size(fileName));
        dialog.lpstrTitle = L"Optional: map exported files to MIDI keys and velocity layers";
        dialog.Flags = OFN_EXPLORER | OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST |
                       OFN_NOCHANGEDIR | OFN_HIDEREADONLY;
        if (!GetOpenFileNameW(&dialog))
            return false;
        mapping = fileName;
        return true;
    }

    static bool choosePresetInput(std::filesystem::path& path, HWND owner) {
        wchar_t fileName[32768] {};
        OPENFILENAMEW dialog {};
        dialog.lStructSize = sizeof(dialog);
        dialog.hwndOwner = owner;
        dialog.lpstrFilter = L"Fmvst measured tone preset (*.fmpreset)\0*.fmpreset\0\0";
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

    static bool choosePresetOutput(std::filesystem::path& path, HWND owner) {
        wchar_t fileName[32768] = L"Measured Tone.fmpreset";
        OPENFILENAMEW dialog {};
        dialog.lStructSize = sizeof(dialog);
        dialog.hwndOwner = owner;
        dialog.lpstrFilter = L"Fmvst measured tone preset (*.fmpreset)\0*.fmpreset\0\0";
        dialog.lpstrFile = fileName;
        dialog.nMaxFile = static_cast<DWORD>(std::size(fileName));
        dialog.lpstrDefExt = L"fmpreset";
        dialog.lpstrTitle = L"Save the measured tone as a separate preset";
        dialog.Flags = OFN_EXPLORER | OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST |
                       OFN_NOCHANGEDIR | OFN_HIDEREADONLY;
        if (!GetSaveFileNameW(&dialog))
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
            MessageBoxW(hwnd_, detail.c_str(), L"Fmvst Piano",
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
                reinterpret_cast<LPCWSTR>(&FmvstPianoView::windowProc), &module))
            return {};
        std::vector<wchar_t> buffer(32768, L'\0');
        const DWORD length = GetModuleFileNameW(
            module, buffer.data(), static_cast<DWORD>(buffer.size()));
        if (length == 0 || length >= buffer.size())
            return {};
        const std::filesystem::path binary(buffer.data());
        // The VST3 module is Contents/x86_64-win/Fmvst Piano.vst3.
        return binary.parent_path().parent_path() / L"Resources";
    }

    void beginMeasurement() {
        if (measurementProcess_ != nullptr) {
            setStatus(L"Measurement is already running.");
            return;
        }
        std::filesystem::path inputFolder;
        if (!chooseFolder(inputFolder, hwnd_))
            return;
        std::filesystem::path mapping;
        const bool hasMapping = chooseMapping(mapping, hwnd_);
        std::filesystem::path output;
        if (!choosePresetOutput(output, hwnd_))
            return;

        const auto resources = resourcesDirectory();
        const auto script = resources / L"measurement_engine" / L"cli.py";
        if (resources.empty() || !std::filesystem::exists(script)) {
            MessageBoxW(hwnd_,
                L"The measurement worker is missing from the VST3 bundle. Reinstall the complete VST3 package.",
                L"Fmvst Measurement Engine", MB_OK | MB_ICONERROR);
            return;
        }
        std::wstring python = findExecutable(L"python.exe");
        const bool useLauncher = python.empty();
        if (useLauncher)
            python = findExecutable(L"py.exe");
        if (python.empty()) {
            MessageBoxW(hwnd_,
                L"Python 3 was not found. Install Python 3.8+ and the measurement requirements shipped with the VST3 package.",
                L"Fmvst Measurement Engine", MB_OK | MB_ICONWARNING);
            return;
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

        std::wstring command = quoteArgument(python);
        command += useLauncher ? L" -3 " : L" ";
        command += quoteArgument(script.wstring());
        command += L" --input-dir " + quoteArgument(inputFolder.wstring());
        command += L" --output " + quoteArgument(output.wstring());
        command += L" --name " + quoteArgument(output.stem().wstring());
        if (hasMapping)
            command += L" --mapping " + quoteArgument(mapping.wstring());
        std::vector<wchar_t> mutableCommand(command.begin(), command.end());
        mutableCommand.push_back(L'\0');

        PROCESS_INFORMATION process {};
        const BOOL created = CreateProcessW(
            python.c_str(), mutableCommand.data(), nullptr, nullptr,
            log != INVALID_HANDLE_VALUE, CREATE_NO_WINDOW, nullptr,
            resources.c_str(), &startup, &process);
        if (log != INVALID_HANDLE_VALUE)
            CloseHandle(log);
        if (!created) {
            setStatus(L"Could not launch the offline measurement engine.");
            return;
        }
        CloseHandle(process.hThread);
        measurementProcess_ = process.hProcess;
        measurementExitCode_ = STILL_ACTIVE;
        setStatus(L"Measurement engine running outside the audio callback...");
    }

    void pollMeasurement() {
        if (measurementProcess_ == nullptr ||
            WaitForSingleObject(measurementProcess_, 0) != WAIT_OBJECT_0)
            return;
        GetExitCodeProcess(measurementProcess_, &measurementExitCode_);
        CloseHandle(measurementProcess_);
        measurementProcess_ = nullptr;
        if (measurementExitCode_ != 0) {
            setStatus(L"Measurement failed. Review measurement-engine-vst3.log.");
            MessageBoxW(hwnd_,
                L"Audio measurement failed. Check measurement-engine-vst3.log next to the chosen preset.",
                L"Fmvst Measurement Engine", MB_OK | MB_ICONWARNING);
            return;
        }
        std::string error;
        if (!processor_->loadMeasuredPresetFromFile(measurementOutputPath_, &error)) {
            setStatus(L"Preset was generated but could not be activated.");
            const std::wstring detail(error.begin(), error.end());
            MessageBoxW(hwnd_, detail.c_str(), L"Fmvst Measurement Engine",
                        MB_OK | MB_ICONERROR);
            return;
        }
        setStatus((L"Measured tone active: " +
                   measurementOutputPath_.filename().wstring()).c_str());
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
            FrameRect(dc, &key, GetStockBrush(BLACK_BRUSH));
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
            FrameRect(dc, &key, GetStockBrush(BLACK_BRUSH));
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
        if (hwnd_ != nullptr)
            InvalidateRect(hwnd_, &keyboardBounds(), FALSE);
    }

    void releaseKeyboardNotes() {
        if (mouseNote_ >= 0) {
            processor_->postUiNoteOff(mouseNote_);
            keyHeld_[static_cast<size_t>(mouseNote_)] = false;
            mouseNote_ = -1;
        }
        if (hwnd_ != nullptr)
            InvalidateRect(hwnd_, &keyboardBounds(), FALSE);
    }

    LRESULT handleMessage(UINT message, WPARAM wParam, LPARAM lParam) {
        switch (message) {
            case WM_ERASEBKGND:
                return 1;
            case WM_PAINT: {
                PAINTSTRUCT paint {};
                HDC dc = BeginPaint(hwnd_, &paint);
                RECT client {};
                GetClientRect(hwnd_, &client);
                HBRUSH background = CreateSolidBrush(RGB(16, 23, 33));
                FillRect(dc, &client, background);
                DeleteObject(background);
                RECT header {0, 0, kEditorWidth, 60};
                HBRUSH panel = CreateSolidBrush(RGB(24, 33, 45));
                FillRect(dc, &header, panel);
                DeleteObject(panel);
                SetBkMode(dc, TRANSPARENT);
                SetTextColor(dc, RGB(242, 246, 250));
                HFONT oldFont = titleFont_ != nullptr
                    ? static_cast<HFONT>(SelectObject(dc, titleFont_)) : nullptr;
                RECT title {330, 66, 798, 100};
                DrawTextW(dc, L"FMVST PIANO", -1, &title,
                          DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
                if (oldFont != nullptr)
                    SelectObject(dc, oldFont);
                SetTextColor(dc, RGB(145, 164, 181));
                RECT subtitle {22, 112, 798, 132};
                DrawTextW(dc, L"MEASURED ACOUSTIC MODEL  |  128-VOICE ENGINE",
                          -1, &subtitle, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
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
            case WM_NCDESTROY:
                SetWindowLongPtrW(hwnd_, GWLP_USERDATA, 0);
                hwnd_ = nullptr;
                break;
        }
        return DefWindowProcW(hwnd_, message, wParam, lParam);
    }

    FmvstPiano* processor_ = nullptr;
    IEditController* controller_ = nullptr;
    IPlugFrame* frame_ = nullptr;
    HWND hwnd_ = nullptr;
    HWND presetsButton_ = nullptr;
    HWND measurementButton_ = nullptr;
    HWND hostLabel_ = nullptr;
    HWND statusLabel_ = nullptr;
    HWND softButton_ = nullptr;
    HFONT font_ = nullptr;
    HFONT titleFont_ = nullptr;
    std::array<Slider, 6> sliders_ {};
    ViewRect rect_ {};
    std::array<bool, 128> keyHeld_ {};
    int mouseNote_ = -1;
    HANDLE measurementProcess_ = nullptr;
    DWORD measurementExitCode_ = STILL_ACTIVE;
    std::filesystem::path measurementOutputPath_;
    std::filesystem::path measurementLogPath_;
};

// The combined VST3 controller and processor share this embedded editor view.
IPlugView* PLUGIN_API FmvstPiano::createView(FIDString name) {
    if (name == nullptr || std::strcmp(name, ViewType::kEditor) != 0)
        return nullptr;
    return new FmvstPianoView(this, static_cast<IEditController*>(this));
}
