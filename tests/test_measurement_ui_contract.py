"""UI contract: the measurement wizard keeps automatic discovery the easy path."""
from __future__ import annotations

import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
UI_SOURCES = (
    ROOT / "standalone" / "windows_app.cpp",
    ROOT / "vst3" / "pure_piano.cpp",
)
PICKER = ROOT / "src" / "ui" / "MeasurementPicker.h"
PROGRESS_UI = ROOT / "src" / "ui" / "MeasurementProgressWindow.h"


class MeasurementUiContractTests(unittest.TestCase):
    def test_both_editors_use_the_same_modern_measurement_wizard(self):
        picker = PICKER.read_text(encoding="utf-8")
        self.assertIn("IFileOpenDialog", picker)
        self.assertIn("FOS_PICKFOLDERS", picker)
        self.assertIn("SetDefaultFolder", picker)
        self.assertIn("TaskDialogIndirect", picker)
        self.assertIn("Start measurement", picker)
        self.assertIn("Choose a mapping file", picker)
        for path in UI_SOURCES:
            with self.subTest(source=path.name):
                source = path.read_text(encoding="utf-8")
                self.assertIn('L"Measure sample library..."', source)
                self.assertIn("measurement_ui::chooseFolder", source)
                self.assertIn("measurement_ui::inspectFolder", source)
                self.assertIn("measurement_ui::showPreflight", source)
                self.assertIn("measurement_ui::choosePresetOutput", source)
                self.assertNotIn("SHBrowseForFolderW", source)
                self.assertNotIn("findSingleSfzMap", source)

    def test_automatic_mapping_is_default_and_advanced_map_is_optional(self):
        for path in UI_SOURCES:
            with self.subTest(source=path.name):
                source = path.read_text(encoding="utf-8")
                self.assertIn("folderSummary.rootSfzMaps.size() == 1", source)
                self.assertIn("folderSummary.rootSfzMaps.size() > 1", source)
                self.assertIn("measurement_ui::chooseMapping", source)
                self.assertIn("mapping.empty()", source)
                self.assertIn("measurement_ui::suggestedPresetName(inputFolder)", source)

    def test_folder_picker_scans_supported_audio_and_remembers_location(self):
        picker = PICKER.read_text(encoding="utf-8")
        for extension in (
            ".wav", ".wave", ".rf64", ".w64", ".aif", ".aiff",
            ".aifc", ".flac", ".caf", ".au", ".ncw",
        ):
            with self.subTest(extension=extension):
                self.assertIn(f'L"{extension}"', picker)
        standalone = UI_SOURCES[0].read_text(encoding="utf-8")
        vst3 = UI_SOURCES[1].read_text(encoding="utf-8")
        self.assertIn('L"LastFolder"', standalone)
        self.assertIn("lastMeasurementFolder_", vst3)
        self.assertIn("SetClientGuid", picker)

    def test_sfZ_path_uses_dedicated_cli_option_not_csv_mapping(self):
        standalone = UI_SOURCES[0].read_text(encoding="utf-8")
        vst3 = UI_SOURCES[1].read_text(encoding="utf-8")
        self.assertIn('useSfzMap ? L" --sfz-map "', standalone)
        self.assertIn('L" --sfz-map "', vst3)
        self.assertIn("The source recordings stay in this folder", PICKER.read_text(encoding="utf-8"))
        self.assertIn("CSV is only needed", PICKER.read_text(encoding="utf-8"))

    def test_sfZ_mapping_prefers_the_bundled_native_worker(self):
        standalone = UI_SOURCES[0].read_text(encoding="utf-8")
        vst3 = UI_SOURCES[1].read_text(encoding="utf-8")
        cli = (ROOT / "src" / "measurement" / "MeasurementCli.cpp").read_text(encoding="utf-8")
        sfz = (ROOT / "src" / "measurement" / "Sfz.cpp").read_text(encoding="utf-8")
        for source in (standalone, vst3):
            with self.subTest(host="standalone" if source is standalone else "vst3"):
                self.assertIn("useSfzMap", source)
                self.assertIn('L" --sfz-map "', source)
                self.assertIn("std::filesystem::exists(nativeWorker)", source)
                self.assertIn("nativeMappingSupported", source)
        self.assertIn('option == L"--sfz-map"', cli)
        self.assertIn('option == "--sfz-map"', cli)
        self.assertIn("prepareSfzProfiles(", cli)
        self.assertIn("resamplePolyphase(", sfz)
        self.assertIn("Overlapping SFZ velocity ranges", sfz)
        self.assertIn("unsupported audio/playback opcodes", sfz)

    def test_nka_zone_map_uses_the_native_kontakt_importer(self):
        standalone = UI_SOURCES[0].read_text(encoding="utf-8")
        vst3 = UI_SOURCES[1].read_text(encoding="utf-8")
        cli = (ROOT / "src" / "measurement" / "MeasurementCli.cpp").read_text(encoding="utf-8")
        importer = (ROOT / "src" / "measurement" / "KontaktMap.cpp").read_text(encoding="utf-8")
        cmake = (ROOT / "CMakeLists.txt").read_text(encoding="utf-8")
        for source in (standalone, vst3):
            with self.subTest(host="standalone" if source is standalone else "vst3"):
                self.assertIn("useKontaktMap", source)
                self.assertIn('L" --kontakt-map "', source)
                self.assertIn("nativeMappingSupported", source)
                self.assertIn("std::filesystem::exists(nativeWorker)", source)
                self.assertNotIn("findExecutableOnPath(L\\"python.exe\\")", source)
                self.assertNotIn('findExecutable(L"python.exe")', source)
        self.assertIn('option == L"--kontakt-map"', cli)
        self.assertIn('option == "--kontakt-map"', cli)
        self.assertIn("prepareKontaktProfiles(", cli)
        self.assertIn("writeKontaktPlaybackBank(", cli)
        self.assertIn("PURE_PIANO_KONTAKT_MAP", importer)
        self.assertIn("pathIsWithin(", importer)
        self.assertIn("KontaktMap.cpp", cmake)

    def test_dedicated_progress_window_is_shared_by_standalone_and_vst3(self):
        progress_ui = PROGRESS_UI.read_text(encoding="utf-8")
        for token in (
            "class ProgressWindow",
            "currentFile",
            "completed",
            "total",
            "successes",
            "failures",
            "elapsedSeconds",
            "remainingSeconds",
            "PBM_SETPOS",
            "PBM_SETMARQUEE",
            "WM_TIMER",
        ):
            with self.subTest(token=token):
                self.assertIn(token, progress_ui)

        for path in UI_SOURCES:
            with self.subTest(source=path.name):
                source = path.read_text(encoding="utf-8")
                self.assertIn('"src/ui/MeasurementProgressWindow.h"', source)
                self.assertIn("measurement_ui::ProgressWindow", source)
                self.assertIn(" --progress ", source)
                self.assertIn(".progress.json", source)

    def test_native_progress_window_can_cancel_without_touching_existing_preset(self):
        progress_ui = PROGRESS_UI.read_text(encoding="utf-8")
        worker = (ROOT / "src" / "measurement" / "MeasurementCli.cpp").read_text(encoding="utf-8")
        for token in (
            "cancelButton_",
            "L\"Cancel measurement\"",
            "progressFile_.wstring() + L\".cancel\"",
            "state.cancelled",
            "L\"Measurement cancelled\"",
        ):
            with self.subTest(token=token):
                self.assertIn(token, progress_ui)
        for token in (
            "class CancellationWatcher",
            "markerPath_ += L\".cancel\"",
            "const auto& cancel = cancellation.token()",
            "analyzeStablePianoNote(",
            "noteError.code == \"cancelled\"",
            "No preset was written or replaced.",
        ):
            with self.subTest(token=token):
                self.assertIn(token, worker)
        for path in UI_SOURCES:
            with self.subTest(source=path.name):
                source = path.read_text(encoding="utf-8")
                if path.name == "windows_app.cpp":
                    self.assertIn("show(hwnd, progressPath, L\"PURE PIANO  ·  Measurement\", canCancelMeasurement)", source)
                else:
                    self.assertIn("show(hwnd_, progressPath, L\"PURE PIANO  ·  Measurement\", useNativeWorker)", source)

    def test_progress_reporter_publishes_real_profile_results(self):
        cli = (ROOT / "measurement_engine" / "cli.py").read_text(encoding="utf-8")
        self.assertIn('"--progress-file"', cli)
        self.assertIn("progress.profile_completed(", cli)
        self.assertIn("progress.begin_profiles(len(profiles))", cli)
        self.assertIn("progress.complete(", cli)
        self.assertIn("progress.fail(", cli)
        self.assertIn('"remaining_seconds"', cli)

    def test_kontakt_mode_is_selected_only_for_an_explicit_nka_mapping(self):
        standalone = UI_SOURCES[0].read_text(encoding="utf-8")
        vst3 = UI_SOURCES[1].read_text(encoding="utf-8")
        self.assertIn("if (useMapping)", standalone)
        self.assertIn("const bool useKontaktMap = useMapping &&", standalone)
        self.assertIn("if (hasMapping)", vst3)
        self.assertIn("const bool useKontaktMap = mappingExtension ==", vst3)
        for source in (standalone, vst3):
            with self.subTest(source="standalone" if source is standalone else "vst3"):
                self.assertIn('L" --kontakt-map "', source)
                self.assertIn('L" --mapping-csv "', source)


if __name__ == "__main__":
    unittest.main()
