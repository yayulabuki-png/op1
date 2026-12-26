// Modern, shared measurement-library picker and preflight UI for Windows hosts.
#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shobjidl.h>
#include <commctrl.h>

#include <algorithm>
#include <cwctype>
#include <filesystem>
#include <iterator>
#include <string>
#include <vector>

namespace fmvst::measurement_ui {

inline constexpr int kStartMeasurement = 9101;
inline constexpr int kChooseMapping = 9102;
inline constexpr size_t kMaximumFolderScanFiles = 250000;

struct FolderSummary {
    size_t audioFiles = 0;
    bool scanLimited = false;
    std::vector<std::filesystem::path> rootSfzMaps;
};

class OleApartment {
public:
    OleApartment() : result_(OleInitialize(nullptr)) {}
    ~OleApartment() {
        if (SUCCEEDED(result_))
            OleUninitialize();
    }
    bool ready() const noexcept { return SUCCEEDED(result_); }
private:
    HRESULT result_;
};

template <typename T>
class ComRelease {
public:
    explicit ComRelease(T* value = nullptr) : value_(value) {}
    ~ComRelease() { reset(); }
    ComRelease(const ComRelease&) = delete;
    ComRelease& operator=(const ComRelease&) = delete;
    T** put() {
        reset();
        return &value_;
    }
    T* get() const noexcept { return value_; }
    T* operator->() const noexcept { return value_; }
    void reset() noexcept {
        if (value_ != nullptr) {
            value_->Release();
            value_ = nullptr;
        }
    }
private:
    T* value_ = nullptr;
};

inline const GUID& folderPickerClientGuid() noexcept {
    static const GUID value = {
        0x74e2a935, 0xe4d8, 0x4bc2,
        {0x9f, 0x46, 0x6e, 0x3d, 0x2c, 0xa8, 0x91, 0x50}
    };
    return value;
}

inline const GUID& mappingPickerClientGuid() noexcept {
    static const GUID value = {
        0xa54b2d81, 0xe9a4, 0x4792,
        {0x8f, 0x21, 0x4a, 0x0e, 0x35, 0x8b, 0xc6, 0x73}
    };
    return value;
}

inline const GUID& presetSaveClientGuid() noexcept {
    static const GUID value = {
        0x2f08c6d1, 0x7a45, 0x4df0,
        {0xa4, 0x18, 0x6d, 0x93, 0x20, 0xf7, 0x5b, 0x2e}
    };
    return value;
}

inline void setStartingFolder(IFileDialog* dialog,
                              const std::filesystem::path& folder,
                              bool force = false) {
    if (dialog == nullptr || folder.empty())
        return;
    std::error_code error;
    if (!std::filesystem::is_directory(folder, error) || error)
        return;
    ComRelease<IShellItem> item;
    if (SUCCEEDED(SHCreateItemFromParsingName(
            folder.c_str(), nullptr, IID_PPV_ARGS(item.put())))) {
        // The folder browser remembers its own last-used location. Map and
        // Save dialogs force the just-selected library as their starting point.
        if (force)
            dialog->SetFolder(item.get());
        else
            dialog->SetDefaultFolder(item.get());
    }
}

inline bool getDialogPath(IFileDialog* dialog,
                          std::filesystem::path& selected) {
    ComRelease<IShellItem> item;
    if (FAILED(dialog->GetResult(item.put())))
        return false;
    PWSTR path = nullptr;
    if (FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) || path == nullptr)
        return false;
    selected = path;
    CoTaskMemFree(path);
    return !selected.empty();
}

inline bool chooseFolder(std::filesystem::path& folder, HWND owner,
                         const std::filesystem::path& lastFolder = {}) {
    OleApartment apartment;
    if (!apartment.ready())
        return false;

    ComRelease<IFileOpenDialog> dialog;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr,
            CLSCTX_INPROC_SERVER, IID_PPV_ARGS(dialog.put()))))
        return false;

    DWORD options = 0;
    if (FAILED(dialog->GetOptions(&options)))
        return false;
    options |= FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST | FOS_NOCHANGEDIR;
    if (FAILED(dialog->SetOptions(options)))
        return false;

    dialog->SetClientGuid(folderPickerClientGuid());
    dialog->SetTitle(L"Choose a piano sample library");
    dialog->SetOkButtonLabel(L"Use this folder");
    setStartingFolder(dialog.get(), lastFolder);

    if (FAILED(dialog->Show(owner)))
        return false;
    return getDialogPath(dialog.get(), folder);
}

inline bool chooseMapping(std::filesystem::path& mapping, HWND owner,
                          const std::filesystem::path& initialFolder = {}) {
    OleApartment apartment;
    if (!apartment.ready())
        return false;

    ComRelease<IFileOpenDialog> dialog;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr,
            CLSCTX_INPROC_SERVER, IID_PPV_ARGS(dialog.put()))))
        return false;

    static const COMDLG_FILTERSPEC filters[] = {
        {L"SFZ sample map (*.sfz)", L"*.sfz"},
        {L"CSV note mapping (*.csv)", L"*.csv"},
        {L"Kontakt zone map (*.nka)", L"*.nka"},
        {L"All supported map files", L"*.sfz;*.csv;*.nka"},
        {L"All files (*.*)", L"*.*"}
    };
    dialog->SetFileTypes(static_cast<UINT>(std::size(filters)), filters);
    dialog->SetFileTypeIndex(1);
    DWORD options = 0;
    if (FAILED(dialog->GetOptions(&options)))
        return false;
    options |= FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST | FOS_PATHMUSTEXIST | FOS_NOCHANGEDIR;
    if (FAILED(dialog->SetOptions(options)))
        return false;
    dialog->SetClientGuid(mappingPickerClientGuid());
    dialog->SetTitle(L"Choose an optional sample mapping file");
    dialog->SetOkButtonLabel(L"Use this map");
    setStartingFolder(dialog.get(), initialFolder, true);

    if (FAILED(dialog->Show(owner)))
        return false;
    return getDialogPath(dialog.get(), mapping);
}

inline bool choosePresetOutput(std::filesystem::path& output, HWND owner,
                               const std::filesystem::path& folder,
                               const std::wstring& suggestedName) {
    OleApartment apartment;
    if (!apartment.ready())
        return false;

    ComRelease<IFileSaveDialog> dialog;
    if (FAILED(CoCreateInstance(CLSID_FileSaveDialog, nullptr,
            CLSCTX_INPROC_SERVER, IID_PPV_ARGS(dialog.put()))))
        return false;

    static const COMDLG_FILTERSPEC filters[] = {
        {L"PURE PIANO measured tone preset (*.fmpreset)", L"*.fmpreset"}
    };
    dialog->SetFileTypes(static_cast<UINT>(std::size(filters)), filters);
    dialog->SetFileTypeIndex(1);
    dialog->SetDefaultExtension(L"fmpreset");
    dialog->SetFileName(suggestedName.empty()
        ? L"Measured Tone.fmpreset" : suggestedName.c_str());

    DWORD options = 0;
    if (FAILED(dialog->GetOptions(&options)))
        return false;
    options |= FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST | FOS_OVERWRITEPROMPT | FOS_NOCHANGEDIR;
    if (FAILED(dialog->SetOptions(options)))
        return false;
    dialog->SetClientGuid(presetSaveClientGuid());
    dialog->SetTitle(L"Save your measured piano tone");
    dialog->SetOkButtonLabel(L"Save preset");
    setStartingFolder(dialog.get(), folder, true);

    if (FAILED(dialog->Show(owner)))
        return false;
    return getDialogPath(dialog.get(), output);
}

inline bool isAudioFile(const std::filesystem::path& path) {
    std::wstring extension = path.extension().wstring();
    std::transform(extension.begin(), extension.end(), extension.begin(),
                   [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    static const wchar_t* supported[] = {
        L".wav", L".wave", L".rf64", L".w64", L".aif", L".aiff",
        L".aifc", L".flac", L".caf", L".au", L".ncw"
    };
    for (const wchar_t* item : supported)
        if (extension == item)
            return true;
    return false;
}

inline FolderSummary inspectFolder(const std::filesystem::path& folder) {
    FolderSummary summary;
    std::error_code error;
    for (std::filesystem::directory_iterator it(
             folder, std::filesystem::directory_options::skip_permission_denied,
             error), end;
         !error && it != end; it.increment(error)) {
        std::error_code fileError;
        if (it->is_regular_file(fileError) && !fileError) {
            std::wstring extension = it->path().extension().wstring();
            std::transform(extension.begin(), extension.end(), extension.begin(),
                [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
            if (extension == L".sfz")
                summary.rootSfzMaps.push_back(it->path());
        }
    }

    error.clear();
    std::filesystem::recursive_directory_iterator iterator(
        folder, std::filesystem::directory_options::skip_permission_denied, error);
    const std::filesystem::recursive_directory_iterator end;
    while (!error && iterator != end) {
        std::error_code fileError;
        if (iterator->is_regular_file(fileError) && !fileError &&
            isAudioFile(iterator->path())) {
            ++summary.audioFiles;
            if (summary.audioFiles >= kMaximumFolderScanFiles) {
                summary.scanLimited = true;
                break;
            }
        }
        iterator.increment(error);
    }
    return summary;
}

inline std::wstring mappingDescription(
    const std::filesystem::path& mapping,
    const FolderSummary& summary) {
    if (!mapping.empty()) {
        std::wstring type = mapping.extension().wstring();
        std::transform(type.begin(), type.end(), type.begin(),
            [](wchar_t c) { return static_cast<wchar_t>(std::towupper(c)); });
        return type + L" map · " + mapping.filename().wstring();
    }
    if (summary.rootSfzMaps.size() == 1)
        return L"Automatic · " + summary.rootSfzMaps.front().filename().wstring() +
               L" (key and velocity zones included)";
    return L"Automatic · infer notes from audio file names";
}

enum class PreflightAction { Start, ChooseMapping, Cancel };

inline PreflightAction showPreflight(HWND owner,
                                     const std::filesystem::path& folder,
                                     const FolderSummary& summary,
                                     const std::filesystem::path& mapping) {
    const std::wstring fileCount = summary.audioFiles == 0
        ? L"No supported audio files found"
        : (std::to_wstring(summary.audioFiles) +
           (summary.scanLimited ? L"+ supported audio files" : L" supported audio files"));
    const std::wstring content =
        L"LIBRARY FOLDER\n" + folder.wstring() +
        L"\n\nAUDIO FILES\n" + fileCount +
        L"\n\nNOTE MAPPING\n" + mappingDescription(mapping, summary) +
        L"\n\nThe source recordings stay in this folder. PURE PIANO saves a separate measured preset.";
    const TASKDIALOG_BUTTON buttons[] = {
        {kStartMeasurement,
         L"Start measurement\nAnalyze this library and create a measured tone preset."},
        {kChooseMapping,
         L"Choose a mapping file…\nOptional · CSV, SFZ or Kontakt NKA. Automatic detection stays the default."}
    };
    TASKDIALOGCONFIG config {};
    config.cbSize = sizeof(config);
    config.hwndParent = owner;
    config.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION |
                    TDF_USE_COMMAND_LINKS | TDF_SIZE_TO_CONTENT;
    config.dwCommonButtons = TDCBF_CANCEL_BUTTON;
    config.pszWindowTitle = L"PURE PIANO  ·  Library measurement";
    config.pszMainIcon = TD_INFORMATION_ICON;
    config.pszMainInstruction = L"Your sample library is ready";
    config.pszContent = content.c_str();
    config.cButtons = static_cast<UINT>(std::size(buttons));
    config.pButtons = buttons;
    config.nDefaultButton = kStartMeasurement;
    config.pszFooter =
        L"SFZ already contains its own mapping. CSV is only needed when file names do not identify MIDI notes or velocity layers.";
    config.pszFooterIcon = TD_INFORMATION_ICON;

    using TaskDialogIndirectFunction =
        HRESULT (WINAPI *)(const TASKDIALOGCONFIG*, int*, int*, BOOL*);
    // Resolve the v6 entry point at runtime: hosts without a Common Controls
    // v6 activation context can still use the MessageBox fallback below.
    HMODULE commonControls = LoadLibraryW(L"comctl32.dll");
    const auto showTaskDialog = commonControls != nullptr
        ? reinterpret_cast<TaskDialogIndirectFunction>(
              GetProcAddress(commonControls, "TaskDialogIndirect"))
        : nullptr;
    int selected = IDCANCEL;
    const HRESULT dialogResult = showTaskDialog != nullptr
        ? showTaskDialog(&config, &selected, nullptr, nullptr) : E_NOTIMPL;
    if (commonControls != nullptr)
        FreeLibrary(commonControls);
    if (FAILED(dialogResult)) {
        // Older hosts without the Common Controls v6 task dialog still get a
        // clear, usable confirmation rather than an empty or dead wizard.
        const std::wstring fallback = content +
            L"\n\nYes: start measurement.  No: choose a mapping file.  Cancel: go back.";
        const int choice = MessageBoxW(
            owner, fallback.c_str(), L"PURE PIANO  ·  Library measurement",
            MB_YESNOCANCEL | MB_ICONINFORMATION);
        if (choice == IDYES)
            return PreflightAction::Start;
        if (choice == IDNO)
            return PreflightAction::ChooseMapping;
        return PreflightAction::Cancel;
    }
    if (selected == kStartMeasurement)
        return PreflightAction::Start;
    if (selected == kChooseMapping)
        return PreflightAction::ChooseMapping;
    return PreflightAction::Cancel;
}

inline std::wstring suggestedPresetName(const std::filesystem::path& folder) {
    std::wstring name = folder.filename().wstring();
    if (name.empty())
        name = L"Measured Tone";
    for (wchar_t& c : name) {
        if (c == L'\\' || c == L'/' || c == L':' || c == L'*' ||
            c == L'?' || c == L'"' || c == L'<' || c == L'>' || c == L'|')
            c = L'-';
    }
    return name + L".fmpreset";
}

} // namespace fmvst::measurement_ui
