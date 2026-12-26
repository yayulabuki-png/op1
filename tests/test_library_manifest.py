"""Tests for manifest-driven multi-capture library measurement."""
from __future__ import annotations

import json
import tempfile
import unittest
from unittest import mock
from pathlib import Path

import numpy as np
import soundfile as sf

from measurement_engine.library import (
    load_library_manifest,
    measure_library_manifest,
)


class LibraryManifestTests(unittest.TestCase):
    def _library(self, root: Path):
        sr = 48000
        time = np.arange(sr * 2, dtype=np.float64) / sr
        envelope = np.exp(-time * 1.1)
        note = envelope * (
            0.55 * np.sin(2.0 * np.pi * 261.625565 * time) +
            0.20 * np.sin(2.0 * np.pi * 523.25113 * time)
        )
        sf.write(root / "C4_velocity32.wav", note.astype(np.float32), sr,
                 subtype="PCM_24")
        room_note = np.zeros_like(note)
        room_note[48:] = 0.5 * note[:-48]
        sf.write(root / "C4_velocity32_room.wav", room_note.astype(np.float32), sr,
                 subtype="PCM_24")
        event_time = np.arange(sr // 2, dtype=np.float64) / sr
        local = np.maximum(0.0, event_time - 0.025)
        event = (event_time >= 0.025) * np.exp(-local * 24.0) * (
            0.7 * np.sin(2.0 * np.pi * 1200.0 * local) +
            0.15 * np.random.default_rng(9).normal(size=len(local))
        )
        sf.write(root / "pedal_down.wav", event.astype(np.float32), sr,
                 subtype="PCM_24")
        sf.write(root / "pedal_down_take02.wav", (0.75 * event).astype(np.float32),
                 sr, subtype="PCM_24")
        manifest = {
            "schema_version": 1,
            "reference_microphone": "close",
            "microphones": [
                {
                    "id": "close",
                    "type": "condenser",
                    "model": "test mic",
                    "distance_m": 0.25,
                    "azimuth_deg": 15.0,
                },
                {
                    "id": "room",
                    "type": "omnidirectional pair",
                    "model": "room test",
                    "distance_m": 3.0,
                    "position": "room",
                },
            ],
            "recordings": [
                {
                    "file": "C4_velocity32.wav",
                    "kind": "note",
                    "midi": 60,
                    "velocity": 32,
                    "microphone_id": "close",
                    "take_id": "C4-V32-A",
                },
                {
                    "file": "C4_velocity32_room.wav",
                    "kind": "note",
                    "midi": 60,
                    "velocity": 32,
                    "microphone_id": "room",
                    "take_id": "C4-V32-A",
                },
                {
                    "file": "pedal_down.wav",
                    "kind": "event",
                    "event_type": "pedal_sustain_down",
                    "microphone_id": "close",
                    "take_id": "pedal-down-A",
                },
                {
                    "file": "pedal_down_take02.wav",
                    "kind": "event",
                    "event_type": "pedal_sustain_down",
                    "microphone_id": "close",
                    "take_id": "pedal-down-B",
                },
            ],
        }
        manifest_path = root / "library.json"
        manifest_path.write_text(json.dumps(manifest), encoding="utf-8")
        return manifest_path

    def test_manifest_validates_and_normalizes_all_recording_kinds(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            manifest_path = self._library(root)
            manifest = load_library_manifest(root, manifest_path)
            self.assertEqual(manifest["reference_microphone"], "close")
            self.assertEqual(len(manifest["recordings"]), 4)
            self.assertEqual(
                {record["kind"] for record in manifest["recordings"]},
                {"note", "event"},
            )
            self.assertTrue(all(len(record["sha256"]) == 64
                                for record in manifest["recordings"]))
            self.assertTrue(all("payload" not in record
                                for record in manifest["recordings"]))
            self.assertTrue(all(isinstance(record["path"], Path)
                                for record in manifest["recordings"]))

    def test_manifest_rejects_path_escape(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            manifest_path = root / "library.json"
            manifest_path.write_text(json.dumps({
                "schema_version": 1,
                "microphones": [{"id": "close"}],
                "recordings": [{
                    "file": "../outside.wav",
                    "kind": "event",
                    "event_type": "key_down",
                    "microphone_id": "close",
                }],
            }), encoding="utf-8")
            with self.assertRaises(ValueError):
                load_library_manifest(root, manifest_path)

    def test_manifest_generates_note_preset_and_parameter_only_event_sidecar(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            manifest_path = self._library(root)
            output = root / "Measured.fmpreset"
            # The generated sidecar hash must stream from disk instead of
            # reading the complete JSON file into one bytes object.
            with mock.patch.object(
                Path, "read_bytes",
                side_effect=AssertionError("whole-file sidecar read is forbidden"),
            ):
                report = measure_library_manifest(
                    root, manifest_path, output, "Manifest test",
                )
            sidecar_path = output.with_suffix(".fmpreset.acoustics.json")
            sidecar = json.loads(sidecar_path.read_text(encoding="utf-8"))
            self.assertTrue(output.is_file())
            import struct
            preset_bytes = output.read_bytes()
            self.assertEqual(preset_bytes[:8], b"FMVSTP4\0")
            header = struct.unpack_from("<9I", preset_bytes, 8)
            self.assertEqual(header[0], 4)
            self.assertEqual(struct.unpack_from("<II", preset_bytes, 8 + 9 * 4), (2, 2))
            self.assertEqual(report["format_version"], 4)
            self.assertEqual(report["acoustic_event_count"], 2)
            self.assertEqual(report["microphone_profile_count"], 2)
            self.assertEqual(report["event_type_count"], 1)
            self.assertEqual(report["event_take_count"], 2)
            self.assertFalse(report["measurement_runtime"]["source_audio_retained_in_memory"])
            self.assertEqual(report["measurement_runtime"]["worker_processes"], 2)
            self.assertEqual(report["measurement_runtime"]["parallel_strategy"],
                             "bounded-process-pool")
            self.assertEqual(sidecar["event_models"][0]["event_type"],
                             "pedal_sustain_down")
            self.assertEqual(sidecar["event_models"][0]["take_count"], 2)
            self.assertEqual(
                [item["variant_index"] for item in sidecar["event_models"][0]["take_models"]],
                [0, 1],
            )
            self.assertEqual(len(sidecar["microphones"]), 2)
            self.assertEqual(sidecar["microphones"][0]["id"], "close")
            self.assertEqual(sidecar["microphones"][1]["id"], "room")
            self.assertAlmostEqual(
                sidecar["microphones"][1]["relative_delay_ms"], 1.0, delta=0.15
            )
            self.assertFalse(sidecar["contains_pcm_audio"])
            self.assertFalse(sidecar["runtime_audio_sample_playback"])
            self.assertFalse(sidecar["runtime_wavetable_playback"])
            self.assertNotIn("samples", sidecar)


if __name__ == "__main__":
    unittest.main()
