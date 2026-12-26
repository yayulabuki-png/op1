"""Regression tests for direct SFZ-based sample measurement."""
from __future__ import annotations

import json
import tempfile
import sys
from unittest.mock import patch
import unittest
from pathlib import Path

import numpy as np
import soundfile as sf

from measurement_engine.cli import main
from measurement_engine.sfz import (
    expand_sfz_profiles,
    parse_sfz,
)


class SfzMeasurementTests(unittest.TestCase):
    def _write_sample(self, path: Path, frequency: float = 440.0) -> None:
        sample_rate = 48000
        time = np.arange(sample_rate, dtype=np.float64) / sample_rate
        envelope = np.exp(-time * 1.8)
        audio = envelope * (
            0.48 * np.sin(2.0 * np.pi * frequency * time)
            + 0.20 * np.sin(2.0 * np.pi * frequency * 2.0 * time + 0.2)
            + 0.08 * np.sin(2.0 * np.pi * frequency * 3.0 * time + 0.5)
        )
        path.parent.mkdir(parents=True, exist_ok=True)
        sf.write(path, audio, sample_rate, format="WAV", subtype="PCM_24")

    def test_parses_inherited_scopes_and_samples_with_spaces(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            self._write_sample(root / "samples" / "Grand Piano low.wav")
            self._write_sample(root / "samples" / "Grand Piano high.wav", 442.0)
            sfz = root / "Grand Piano.sfz"
            sfz.write_text(
                '''
<control>
default_path=samples
<global>
volume=-2
<master>
tune=3
<group>
lokey=C4
hikey=C#4
lovel=1
hivel=63
<region>
sample=Grand Piano low.wav
pitch_keycenter=C4
<region>
sample=Grand Piano high.wav
pitch_keycenter=C#4
lovel=64
hivel=127
volume=-1
''',
                encoding="utf-8",
            )

            regions, control = parse_sfz(sfz, root)
            profiles = expand_sfz_profiles(regions)

            self.assertEqual(control["default_path"], "samples")
            self.assertEqual(len(regions), 2)
            self.assertEqual(
                [(midi, velocity) for _, midi, velocity, _ in profiles],
                [(60, 32), (61, 32), (60, 95), (61, 95)],
            )
            self.assertAlmostEqual(regions[0].volume_db, -2.0)
            self.assertAlmostEqual(regions[0].tune_cents, 3.0)
            self.assertAlmostEqual(regions[1].volume_db, -3.0)
            self.assertAlmostEqual(regions[1].tune_cents, 3.0)

    def test_includes_are_expanded_without_external_path_escape(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            self._write_sample(root / "A4.wav")
            (root / "regions.sfz").write_text(
                "<region>\nsample=A4.wav\npitch_keycenter=69\nkey=69\n",
                encoding="utf-8",
            )
            main_map = root / "main.sfz"
            main_map.write_text('#include "regions.sfz"\n', encoding="utf-8")
            regions, _ = parse_sfz(main_map, root)
            self.assertEqual(len(regions), 1)
            self.assertEqual(regions[0].root_key, 69)

            outside = Path(directory).parent / "outside-sfz-test.sfz"
            try:
                outside.write_text("<region>\n", encoding="utf-8")
                main_map.write_text('#include "../outside-sfz-test.sfz"\n', encoding="utf-8")
                with self.assertRaisesRegex(ValueError, "escapes"):
                    parse_sfz(main_map, root)
            finally:
                outside.unlink(missing_ok=True)

    def test_relative_parent_sample_paths_are_allowed_only_inside_selected_root(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            self._write_sample(root / "Samples" / "A4.wav")
            maps = root / "Maps"
            maps.mkdir()
            sfz = maps / "Grand Piano.sfz"
            sfz.write_text(
                "<region>\nsample=../Samples/A4.wav\n"
                "pitch_keycenter=69\nkey=69\n",
                encoding="utf-8",
            )
            regions, _ = parse_sfz(sfz, root)
            self.assertEqual(regions[0].sample, (root / "Samples" / "A4.wav").resolve())

    def test_rejects_dynamic_round_robin_and_overlapping_zones(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            self._write_sample(root / "A4.wav")
            sfz = root / "dynamic.sfz"
            sfz.write_text(
                "<region>\nsample=A4.wav\npitch_keycenter=69\nkey=69\n"
                "seq_length=2\nseq_position=1\n",
                encoding="utf-8",
            )
            with self.assertRaisesRegex(ValueError, "dynamic selection"):
                parse_sfz(sfz, root)

            sfz.write_text(
                "<region>\nsample=A4.wav\npitch_keycenter=69\nkey=69\n"
                "lovel=1\nhivel=80\n"
                "<region>\nsample=A4.wav\npitch_keycenter=69\nkey=69\n"
                "lovel=64\nhivel=127\n",
                encoding="utf-8",
            )
            regions, _ = parse_sfz(sfz, root)
            with self.assertRaisesRegex(ValueError, "Overlapping SFZ velocity ranges"):
                expand_sfz_profiles(regions)

    def test_rejects_unimplemented_audio_altering_opcodes(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            self._write_sample(root / "A4.wav")
            sfz = root / "effects.sfz"
            for opcode in ("cutoff=5000", "ampeg_release=0.2", "xfout_lovel=64"):
                with self.subTest(opcode=opcode):
                    sfz.write_text(
                        "<region>\nsample=A4.wav\n"
                        "pitch_keycenter=69\nkey=69\n" + opcode + "\n",
                        encoding="utf-8",
                    )
                    with self.assertRaisesRegex(ValueError, "unsupported audio/playback opcodes"):
                        parse_sfz(sfz, root)

    def test_transformed_sfZ_audio_preserves_float64_source_precision(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            source = root / "A4-double.wav"
            sample_rate = 48000
            time = np.arange(4096, dtype=np.float64) / sample_rate
            audio = 0.25 * np.sin(2.0 * np.pi * 440.0 * time)
            audio += np.sin(2.0 * np.pi * 997.0 * time) * 1e-9
            sf.write(source, audio, sample_rate, format="WAV", subtype="DOUBLE")
            from measurement_engine.sfz import SfzRegion, _render_profile
            region = SfzRegion(
                sample=source, sample_name=source.name,
                root_key=69, low_key=69, high_key=69,
                low_velocity=1, high_velocity=127,
                tune_cents=0.0, transpose=0.0, volume_db=0.0,
                offset=0, region_index=0,
            )
            output = root / "mapped.wav"
            _render_profile(region, 69, output)
            mapped, _ = sf.read(output, dtype="float64", always_2d=True)
            self.assertEqual(sf.info(output).subtype, "DOUBLE")
            np.testing.assert_array_equal(mapped[:, 0], audio)

    def test_pitch_transform_reports_optional_scipy_dependency(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            source = root / "C4.wav"
            self._write_sample(source)
            from measurement_engine.sfz import SfzRegion, _render_profile
            region = SfzRegion(
                sample=source, sample_name=source.name,
                root_key=69, low_key=70, high_key=70,
                low_velocity=1, high_velocity=127,
                tune_cents=0.0, transpose=0.0, volume_db=0.0,
                offset=0, region_index=0,
            )
            output = root / "mapped.wav"
            with patch.dict(sys.modules, {"scipy": None, "scipy.signal": None}):
                with self.assertRaisesRegex(
                    ValueError, "requires SciPy.*requirements-kontakt.txt"
                ):
                    _render_profile(region, 70, output)
            self.assertFalse(output.exists())

    def test_transformed_audio_budget_is_checked_before_writing(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            source = root / "A4.wav"
            self._write_sample(source)
            from measurement_engine.sfz import SfzRegion, _render_profile
            region = SfzRegion(
                sample=source, sample_name=source.name,
                root_key=69, low_key=69, high_key=69,
                low_velocity=1, high_velocity=127,
                tune_cents=0.0, transpose=0.0, volume_db=0.0,
                offset=0, region_index=0,
            )
            output = root / "mapped.wav"
            with self.assertRaisesRegex(ValueError, "remaining SFZ temporary-audio budget"):
                _render_profile(region, 69, output, max_output_bytes=1024)
            self.assertFalse(output.exists())

    def test_cli_measures_directly_from_sfz_without_mapping_csv(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            self._write_sample(root / "Samples" / "A4 recorded.wav")
            sfz = root / "Grand Piano.sfz"
            sfz.write_text(
                "<control>\ndefault_path=Samples\n"
                "<region>\nsample=A4 recorded.wav\n"
                "pitch_keycenter=69\nkey=A4\n"
                "lovel=1\nhivel=127\n",
                encoding="utf-8",
            )
            output = root / "Measured Piano.fmpreset"

            result = main([
                "--input-dir", str(root),
                "--sfz-map", str(sfz),
                "--output", str(output),
                "--name", "SFZ Direct",
                "--workers", "1",
            ])

            self.assertEqual(result, 0)
            self.assertTrue(output.is_file())
            self.assertEqual(output.read_bytes()[:8], b"FMVSTP3\0")
            report = json.loads(
                output.with_suffix(".fmpreset.json").read_text(encoding="utf-8")
            )
            self.assertIsNone(report["mapping_csv"])
            self.assertEqual(report["sfz_map"], sfz.name)
            self.assertEqual(report["sfz_region_count"], 1)
            self.assertEqual(report["sfz_profile_count"], 1)
            self.assertEqual(report["sfz_sample_count"], 1)
            self.assertEqual(report["source_audio_profiles"], 1)
            self.assertIn("A4 recorded.wav", report["sfz_source_sha256"])



    def test_cli_auto_detects_single_sfz_without_mapping_csv(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            self._write_sample(root / "Samples" / "A4 recorded.wav")
            sfz = root / "Grand Piano.sfz"
            sfz.write_text(
                "<control>\\ndefault_path=Samples\\n"
                "<region>\\nsample=A4 recorded.wav\\n"
                "pitch_keycenter=69\\nkey=A4\\n"
                "lovel=1\\nhivel=127\\n",
                encoding="utf-8",
            )
            output = root / "Auto Detected.fmpreset"

            # The GUI's folder-only workflow discovers the one main SFZ map.
            result = main([
                "--input-dir", str(root),
                "--output", str(output),
                "--name", "SFZ Auto Detect",
                "--workers", "1",
            ])

            self.assertEqual(result, 0)
            report = json.loads(
                output.with_suffix(".fmpreset.json").read_text(encoding="utf-8")
            )
            self.assertIsNone(report["mapping_csv"])
            self.assertEqual(report["sfz_map"], sfz.name)
            self.assertEqual(report["sfz_region_count"], 1)
            self.assertEqual(report["sfz_profile_count"], 1)

    def test_cli_requires_explicit_selection_when_multiple_root_sfz_maps_exist(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            for name in ("Grand Piano.sfz", "Upright Piano.sfz"):
                (root / name).write_text(
                    "<region>\\nsample=missing.wav\\npitch_keycenter=69\\nkey=69\\n",
                    encoding="utf-8",
                )
            output = root / "Ambiguous.fmpreset"

            result = main([
                "--input-dir", str(root),
                "--output", str(output),
                "--workers", "1",
            ])

            self.assertEqual(result, 2)
            self.assertFalse(output.exists())

if __name__ == "__main__":
    unittest.main()
