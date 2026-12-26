"""UI contract: lossless-audio measurement is the default; Kontakt maps are optional."""
from __future__ import annotations

import re
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
UI_SOURCES = (
    ROOT / "standalone" / "windows_app.cpp",
    ROOT / "vst3" / "pure_piano.cpp",
)


class MeasurementUiContractTests(unittest.TestCase):
    def test_measurement_menu_is_audio_first_in_both_editors(self):
        for path in UI_SOURCES:
            with self.subTest(source=path.name):
                source = path.read_text(encoding="utf-8")
                self.assertIn('L"Measure lossless audio folder..."', source)
                self.assertNotIn("Measure lossless audio or Kontakt-exported folder", source)

    def test_csv_or_kontakt_map_picker_is_explicitly_optional(self):
        for path in UI_SOURCES:
            with self.subTest(source=path.name):
                source = path.read_text(encoding="utf-8")
                self.assertIn(
                    'Optional map: select an SFZ file directly; CSV is only for filenames without note/velocity labels. Cancel to auto-select a single SFZ map.',
                    source,
                )
                self.assertRegex(
                    source,
                    re.compile(r"if \(!GetOpenFileNameW\(&dialog\)\)\s*return false;"),
                )


    def test_single_sfz_map_is_auto_selected_without_opening_mapping_picker(self):
        for path in UI_SOURCES:
            with self.subTest(source=path.name):
                source = path.read_text(encoding="utf-8")
                self.assertIn("findSingleSfzMap", source)
                self.assertRegex(
                    source,
                    re.compile(r"findSingleSfzMap\\(inputFolder, mapping\\)\\s*\\|\\|\\s*choose"),
                )
                self.assertIn('SFZ sample map (*.sfz)', source)
                self.assertIn('dialog.nFilterIndex = 1;', source)

    def test_sfZ_path_uses_dedicated_cli_option_not_csv_mapping(self):
        standalone = (ROOT / "standalone" / "windows_app.cpp").read_text(encoding="utf-8")
        vst3 = (ROOT / "vst3" / "pure_piano.cpp").read_text(encoding="utf-8")
        self.assertIn("useSfzMap ? L\\" --sfz-map \\"", standalone)
        self.assertIn('L" --sfz-map "', vst3)

    def test_kontakt_mode_is_selected_only_for_an_explicit_nka_mapping(self):
        standalone = (ROOT / "standalone" / "windows_app.cpp").read_text(encoding="utf-8")
        vst3 = (ROOT / "vst3" / "pure_piano.cpp").read_text(encoding="utf-8")
        self.assertIn("if (useMapping)", standalone)
        self.assertIn('(mapping.extension() == L".nka" || mapping.extension() == L".NKA")', standalone)
        self.assertIn("if (hasMapping)", vst3)
        self.assertIn('(extension == L".nka" || extension == L".NKA")', vst3)


if __name__ == "__main__":
    unittest.main()
