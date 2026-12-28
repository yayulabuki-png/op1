"""Regression tests for the offline measurement module and .fmpreset writer."""
from __future__ import annotations

import copy
import hashlib
import io
import json
import struct
import tempfile
import sys
from contextlib import redirect_stdout
from unittest.mock import patch
import unittest
import zipfile
from pathlib import Path
from unittest import mock

import numpy as np
import soundfile as sf

from tools import generate_meta_piano_data as analysis

from measurement_engine.cli import (
    canonical_filename, discover_profiles, infer_mapping, normalize_layer, normalize_velocity, SUPPORTED, bounded_process_map, ProgressReporter, main as measurement_main,
)
from measurement_engine.preset import MAGIC, write_preset


class MeasurementProgressReporterTests(unittest.TestCase):
    def test_progress_snapshots_track_file_counts_and_eta(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "measurement-progress.json"
            progress = ProgressReporter(path)
            progress.update("Scanning library", "Checking selected folder")
            progress.begin_profiles(4)
            progress.profile_completed("C3_vel40.wav", 48, 40, True)
            progress.profile_completed("C3_vel80.wav", 48, 80, True)
            snapshot = json.loads(path.read_text(encoding="utf-8"))

            self.assertEqual(snapshot["stage"], "Analyzing note recordings")
            self.assertEqual(snapshot["current_file"], "C3_vel80.wav")
            self.assertEqual(snapshot["completed"], 2)
            self.assertEqual(snapshot["total"], 4)
            self.assertEqual(snapshot["successes"], 2)
            self.assertEqual(snapshot["failures"], 0)
            self.assertEqual(snapshot["midi"], 48)
            self.assertEqual(snapshot["velocity"], 80)
            self.assertGreaterEqual(snapshot["elapsed_seconds"], 0.0)
            self.assertGreaterEqual(snapshot["remaining_seconds"], 0.0)
            self.assertFalse(snapshot["terminal"])
            self.assertEqual(list(Path(directory).iterdir()), [path])

    def test_progress_failure_is_terminal_and_keeps_diagnostic(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "measurement-progress.json"
            progress = ProgressReporter(path)
            progress.fail("bad sample: unsupported audio subtype")
            snapshot = json.loads(path.read_text(encoding="utf-8"))

            self.assertEqual(snapshot["stage"], "Failed")
            self.assertEqual(
                snapshot["message"], "bad sample: unsupported audio subtype"
            )
            self.assertTrue(snapshot["terminal"])
            self.assertTrue(snapshot["failed"])

    def test_progress_completion_marks_output_path(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "measurement-progress.json"
            progress = ProgressReporter(path)
            progress.begin_profiles(0)
            progress.complete("Preset saved: MyPiano.fmpreset")
            snapshot = json.loads(path.read_text(encoding="utf-8"))

            self.assertEqual(snapshot["stage"], "Complete")
            self.assertEqual(snapshot["message"], "Preset saved: MyPiano.fmpreset")
            self.assertTrue(snapshot["terminal"])
            self.assertFalse(snapshot["failed"])


class BoundedProcessMapTests(unittest.TestCase):
    def test_completed_results_remain_inside_the_in_flight_window(self):
        class FakeFuture:
            def __init__(self, index, value, done):
                self.index = index
                self.value = value
                self.done = done

            def result(self):
                if not self.done:
                    raise AssertionError("result requested before the future completed")
                return self.value

        class RecordingExecutor:
            def __init__(self, max_workers):
                self.max_workers = max_workers
                self.submitted = []

            def __enter__(self):
                return self

            def __exit__(self, exc_type, exc_value, traceback):
                return False

            def submit(self, worker, task):
                index = len(self.submitted)
                self.submitted.append(task)
                # Task zero remains active while every later task can finish.
                return FakeFuture(index, worker(task), done=(index != 0))

        executors = []

        def create_executor(max_workers):
            executor = RecordingExecutor(max_workers)
            executors.append(executor)
            return executor

        def complete_available_futures(futures, return_when):
            pending = tuple(futures)
            done = {future for future in pending if future.done}
            if not done and pending:
                # Once only the deliberately slow first task remains, finish it.
                first = min(pending, key=lambda future: future.index)
                first.done = True
                done = {first}
            return done, set(pending) - done

        with (
            mock.patch(
                "measurement_engine.cli.ProcessPoolExecutor",
                side_effect=create_executor,
            ),
            mock.patch(
                "measurement_engine.cli.wait",
                side_effect=complete_available_futures,
            ),
        ):
            results = bounded_process_map(lambda value: value, range(30), max_workers=3)
            self.assertEqual(next(results), 0)
            # The limit is 2 * workers, including ready results waiting for
            # task zero soaks up the ordering slot.
            self.assertEqual(executors[0].submitted, list(range(6)))
            self.assertEqual(list(results), list(range(1, 30)))
            self.assertEqual(executors[0].submitted, list(range(30)))


class MeasurementAnalysisTests(unittest.TestCase):
    def test_mono_pcm_wav_is_accepted_for_user_imports(self):
        sample_rate = 48000
        time = np.arange(sample_rate * 2, dtype=np.float64) / sample_rate
        envelope = np.exp(-time * 1.1)
        mono = (0.6 * np.sin(2.0 * np.pi * 440.0 * time) +
                0.18 * np.sin(2.0 * np.pi * 880.0 * time)) * envelope
        stream = io.BytesIO()
        sf.write(stream, mono.astype(np.float32), sample_rate,
                 format="WAV", subtype="PCM_16")
        payload = stream.getvalue()
        with self.assertRaises(ValueError):
            analysis.analyze_wav("INSPiano_Vel03_A4_01.wav", payload)
        measured = analysis.analyze_wav(
            "INSPiano_Vel03_A4_01.wav", payload, strict_format=False)
        self.assertEqual(measured["midi"], 69)
        self.assertEqual(measured["layer"], 3)
        self.assertGreater(measured["partial_detected_count"], 0)


    def test_lossless_flac_sample_path_is_supported(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            sample_rate = 96000
            time = np.arange(sample_rate * 2, dtype=np.float64) / sample_rate
            envelope = np.exp(-time * 1.0)
            audio = envelope * (
                0.55 * np.sin(2.0 * np.pi * 261.625565 * time)
                + 0.18 * np.sin(2.0 * np.pi * 523.25113 * time)
            )
            source = root / "C4_vel80.flac"
            sf.write(source, audio, sample_rate, format="FLAC", subtype="PCM_24")

            self.assertIn(".flac", SUPPORTED)
            profiles = discover_profiles(root, None)
            self.assertEqual(len(profiles), 1)
            self.assertEqual((profiles[0][1], profiles[0][2]), (60, 80))
            measured = analysis.analyze_wav(
                "INSPiano_Vel03_C4_01.wav", source, strict_format=False
            )
            self.assertEqual(measured["sample_rate"], sample_rate)
            self.assertGreater(measured["partial_detected_count"], 0)



    def test_lossy_companded_audio_is_rejected_for_precision_analysis(self):
        with tempfile.TemporaryDirectory() as directory:
            sample_rate = 48000
            time = np.arange(sample_rate, dtype=np.float64) / sample_rate
            audio = 0.25 * np.sin(2.0 * np.pi * 440.0 * time)
            source = Path(directory) / "C4_vel80-ulaw.wav"
            sf.write(source, audio, sample_rate, format="WAV", subtype="ULAW")
            with self.assertRaisesRegex(ValueError, "linear PCM or IEEE float"):
                analysis.analyze_wav(
                    "INSPiano_Vel03_C4_01.wav", source, strict_format=False
                )

class StreamingAudioInputTests(unittest.TestCase):
    def test_chunked_frame_rms_matches_zero_padded_reference(self):
        rng = np.random.default_rng(6421)
        signal = rng.normal(0.0, 0.2, 10_037)
        sample_rate = 48000
        frame = max(1, int(round(sample_rate * 2.5 / 1000.0)))
        count = int(np.ceil(len(signal) / frame))
        padded = np.zeros(count * frame, dtype=np.float64)
        padded[:len(signal)] = signal
        expected = np.sqrt(
            np.mean(padded.reshape(count, frame) ** 2, axis=1) + 1e-30
        )

        actual, step = analysis.frame_rms(
            signal, sample_rate, max_frames_per_chunk=7
        )

        np.testing.assert_array_equal(actual, expected)
        self.assertEqual(step, frame / sample_rate)
        with self.assertRaisesRegex(ValueError, "must be positive"):
            analysis.frame_rms(signal, sample_rate, max_frames_per_chunk=0)

    def test_file_audio_is_decoded_to_float64_memmap_in_bounded_chunks(self):
        sample_rate = 48000
        time = np.arange(20_003, dtype=np.float64) / sample_rate
        left = 0.4 * np.sin(2.0 * np.pi * 440.0 * time)
        right = -0.25 * np.sin(2.0 * np.pi * 440.0 * time + 0.2)
        expected = np.column_stack((left, right))

        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory) / "C4.wav"
            sf.write(source, expected, sample_rate, format="WAV", subtype="DOUBLE")
            info = sf.info(source)
            mapped = analysis._read_audio_to_memmap(
                source, info, Path(directory) / "scratch", chunk_frames=997
            )
            try:
                self.assertIsInstance(mapped, np.memmap)
                self.assertEqual(mapped.dtype, np.float64)
                np.testing.assert_array_equal(mapped, expected)

                summary = analysis._summarize_audio(
                    mapped, channels=2, chunk_frames=701
                )
                mid = 0.5 * (expected[:, 0] + expected[:, 1])
                side = 0.5 * (expected[:, 0] - expected[:, 1])
                expected_rms = {
                    "mid": float(np.sqrt(np.mean(mid * mid) + 1e-30)),
                    "left": float(np.sqrt(np.mean(left * left) + 1e-30)),
                    "right": float(np.sqrt(np.mean(right * right) + 1e-30)),
                    "side": float(np.sqrt(np.mean(side * side) + 1e-30)),
                }
                for name, value in expected_rms.items():
                    self.assertAlmostEqual(summary["channel_rms"][name], value, places=14)
                expected_corr = float(np.corrcoef(left, right)[0, 1])
                self.assertAlmostEqual(
                    summary["stereo_correlation"], expected_corr, places=12
                )
                self.assertAlmostEqual(summary["audio_peak"], float(np.max(np.abs(expected))), places=14)
            finally:
                mapped._mmap.close()

    def test_keyboard_interrupt_removes_partial_file_backed_decode(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            source = root / "cancelled.wav"
            sf.write(
                source,
                np.zeros((4096, 2), dtype=np.float64),
                48000,
                format="WAV",
                subtype="DOUBLE",
            )
            scratch = root / "scratch"

            def interrupt_read(reader, *args, **kwargs):
                raise KeyboardInterrupt("simulated cancellation")

            with mock.patch.object(sf.SoundFile, "read", new=interrupt_read):
                with self.assertRaises(KeyboardInterrupt):
                    analysis._read_audio_to_memmap(
                        source, sf.info(source), scratch, chunk_frames=997
                    )

            self.assertTrue(scratch.is_dir())
            self.assertEqual(list(scratch.iterdir()), [])

    def test_memmap_creation_failure_removes_partial_file(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            source = root / "allocation-failure.wav"
            sf.write(
                source,
                np.zeros((1024, 2), dtype=np.float64),
                48000,
                format="WAV",
                subtype="DOUBLE",
            )
            scratch = root / "scratch"
            partial_map = scratch / "source-audio-float64.bin"

            def create_partial_map_then_fail(path, *args, **kwargs):
                Path(path).touch()
                raise OSError("simulated memmap allocation failure")

            with mock.patch.object(
                np, "memmap", new=create_partial_map_then_fail
            ):
                with self.assertRaisesRegex(OSError, "allocation failure"):
                    analysis._read_audio_to_memmap(
                        source, sf.info(source), scratch, chunk_frames=997
                    )

            self.assertTrue(scratch.is_dir())
            self.assertFalse(partial_map.exists())

    def test_memmap_analysis_channel_preserves_mid_and_side_views(self):
        sample_rate = 48000
        time = np.arange(4097, dtype=np.float64) / sample_rate
        left = np.sin(2.0 * np.pi * 440.0 * time)
        right = -0.9 * left
        audio_values = np.column_stack((left, right))
        expected_mid = 0.05 * left
        expected_side = 0.95 * left

        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            path = root / "stereo.bin"
            audio = np.memmap(
                path, dtype=np.float64, mode="w+", shape=audio_values.shape
            )
            audio[:] = audio_values
            audio.flush()
            derived = []
            try:
                summary = analysis._summarize_audio(audio, channels=2, chunk_frames=127)
                channel = max(summary["channel_rms"], key=summary["channel_rms"].get)
                selected = analysis._analysis_channel_view(audio, channel, root)
                derived.append(selected)
                self.assertEqual(channel, "left")
                np.testing.assert_array_equal(selected, left)

                mid = analysis._analysis_channel_view(audio, "mid", root)
                derived.append(mid)
                side = analysis._analysis_channel_view(audio, "side", root)
                derived.append(side)
                np.testing.assert_allclose(mid, expected_mid, rtol=0.0, atol=1e-15)
                np.testing.assert_allclose(side, expected_side, rtol=0.0, atol=1e-15)
                self.assertLess(summary["channel_rms"]["mid"], 0.06)
                self.assertAlmostEqual(
                    summary["channel_rms"]["side"],
                    0.95 * summary["channel_rms"]["left"],
                    places=14,
                )
            finally:
                for mapped in derived:
                    if isinstance(mapped, np.memmap):
                        mapped._mmap.close()
                audio._mmap.close()

    def test_path_and_in_memory_analysis_produce_equivalent_metrics(self):
        sample_rate = 48000
        time = np.arange(sample_rate * 2, dtype=np.float64) / sample_rate
        envelope = np.exp(-time * 1.15)
        left = envelope * (
            0.55 * np.sin(2.0 * np.pi * 440.0 * time)
            + 0.16 * np.sin(2.0 * np.pi * 880.0 * time + 0.3)
        )
        right = envelope * (
            0.48 * np.sin(2.0 * np.pi * 440.0 * time + 0.04)
            + 0.14 * np.sin(2.0 * np.pi * 880.0 * time + 0.5)
        )
        stereo = np.column_stack((left, right))

        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory) / "C4_vel80.wav"
            sf.write(source, stereo, sample_rate, format="WAV", subtype="DOUBLE")
            payload = source.read_bytes()
            from_path = analysis.analyze_wav(
                "INSPiano_Vel03_A4_01.wav", source, strict_format=False
            )
            from_memory = analysis.analyze_wav(
                "INSPiano_Vel03_A4_01.wav", payload, strict_format=False
            )

        for key in (
            "sample_rate", "subtype", "channels", "analysis_channel",
            "channel_rms", "sample_rms", "clipping_fraction",
            "stereo_corr", "stereo_width_db", "pitch_cents",
            "partial_detected_count", "partial_searchable_count",
            "analysis_signal_peak", "peak_dbfs", "dc_offset",
        ):
            if isinstance(from_path[key], dict):
                self.assertEqual(from_path[key], from_memory[key])
            elif isinstance(from_path[key], str):
                self.assertEqual(from_path[key], from_memory[key])
            else:
                self.assertAlmostEqual(from_path[key], from_memory[key], places=12)


class MeasurementMappingTests(unittest.TestCase):
    def test_meta_style_filename_mapping(self):
        self.assertEqual(infer_mapping(Path("INSPiano_Vel03_C4_01.wav")), (60, 80))
        self.assertEqual(infer_mapping(Path("INSPiano_Vel03_C4_01.aiff")), (60, 80))
        self.assertEqual(infer_mapping(Path("INSPiano_Vel03_C4_01.aif")), (60, 80))

    def test_note_velocity_filename_mapping(self):
        self.assertEqual(infer_mapping(Path("C3_vel80.wav")), (48, 80))
        self.assertEqual(infer_mapping(Path("MIDI60_layer4.wav")), (60, 112))
        self.assertEqual(infer_mapping(Path("MIDI60_vel3.wav")), (60, 3))

    def test_canonical_filename_and_velocity_normalization(self):
        self.assertEqual(canonical_filename(60, 1), "INSPiano_Vel01_C4_01.wav")
        self.assertEqual(normalize_layer(16), 1)
        self.assertEqual(normalize_layer(48), 2)
        self.assertEqual(normalize_layer(80), 3)
        self.assertEqual(normalize_layer(112), 4)
        with self.assertRaises(ValueError):
            normalize_layer(5)
        with self.assertRaises(ValueError):
            normalize_layer(128)
        self.assertEqual(normalize_velocity(127), 127)
        with self.assertRaises(ValueError):
            normalize_velocity(128)


class PresetWriterTests(unittest.TestCase):
    def test_sparse_profile_writes_versioned_parameter_preset(self):
        item = {
            "midi": 60,
            "layer": 1,
            "velocity": 16,
            "file": "C4_vel16.wav",
            "pitch_cents": 1.25,
            "inharmonicity": 0.0002,
            "attack": 0.028,
            "decay_t20": 2.5,
            "sample_rms": 0.12,
            "sustain_gain": 1.0,
            "stereo_corr": 0.9,
            "stereo_width_db": -18.0,
            "envelope": [1.0] * 27,
            "noise": [[0.0] * 22 for _ in range(10)],
            "noise_stereo": [[0.0] * 22 for _ in range(10)],
            "body_freqs": np.linspace(0.0, 24000.0, 1024),
            "body_residual": np.zeros(1024),
            "body_residual_left": np.zeros(1024),
            "body_residual_right": np.zeros(1024),
            "partials": [None] * 128,
        }
        def partial_fixture(ratio):
            return {
                "phase": 0.25, "secondary_phase": -0.15, "beat": 0.0,
                "unison_level": 0.0, "decay_t20": 1.4,
                "amplitude": [0.22] * 22, "ratio": [ratio] * 22,
                "stereo": [0.0] * 22, "stable_ratio": ratio,
                "frequency_correction": 1.0,
            }

        item["inharmonicity"] = 0.06
        item["partials"][12] = partial_fixture(64.006)
        # An intentionally out-of-range curve is clipped to the shared cap,
        # while its report metadata describes the stored 65.0x limit.
        item["partials"][13] = partial_fixture(0.40)
        item["partials"][14] = partial_fixture(70.0)
        item["partials"][14]["stable_ratio"] = 65.0
        body_metadata = {
            "body_mode_hz": [50.0 + 80.0 * i for i in range(24)],
            "body_mode_tau_s": [0.3] * 24,
            "source_release": "meta-piano-v1.0.1",
        }
        with tempfile.TemporaryDirectory() as directory:
            output = Path(directory) / "measured.fmpreset"
            # Preset hashing and JSON-sidecar serialization must not
            # materialize complete output files through Path.read_bytes/write_text.
            with (
                mock.patch.object(
                    Path, "read_bytes",
                    side_effect=AssertionError("whole-file preset reads are forbidden"),
                ),
                mock.patch.object(
                    Path, "write_text",
                    side_effect=AssertionError("whole-string JSON writes are forbidden"),
                ),
            ):
                report = write_preset([item], output, "Test Tone", body_metadata)
            payload = output.read_bytes()
            self.assertEqual(payload[:8], MAGIC)
            header = struct.unpack_from("<9I", payload, 8)
            self.assertEqual(header, (3, 88, 1, 128, 27, 22, 10, 24, 1))
            offset = 8 + 9 * 4
            name_length, factory_body_modes = struct.unpack_from("<II", payload, offset)
            note_offset = offset + 8 + name_length + 4 + 2 * 24 * 4 + 8
            self.assertAlmostEqual(
                struct.unpack_from("<f", payload, note_offset + 4)[0], 0.06, places=6
            )
            first_partial_offset = (
                note_offset + 8 * 4 + 27 * 4 +
                2 * 10 * 22 * 4 + 2 * 24 * 4
            )
            partial_stride = 5 * 4 + 3 * 22 * 4 + 4
            ratio_offset = first_partial_offset + 5 * 4 + 22 * 4
            self.assertAlmostEqual(
                struct.unpack_from("<f", payload, ratio_offset + 12 * partial_stride)[0],
                64.006, places=5,
            )
            self.assertAlmostEqual(
                struct.unpack_from("<f", payload, ratio_offset + 13 * partial_stride)[0],
                0.40, places=6,
            )
            self.assertAlmostEqual(
                struct.unpack_from("<f", payload, ratio_offset + 14 * partial_stride)[0],
                65.0, places=5,
            )
            self.assertEqual(factory_body_modes, 1)
            self.assertEqual(
                struct.unpack_from("<II", payload, offset + 8 + name_length + 4 + 2 * 24 * 4)[0:2],
                (60, 16),
            )
            self.assertEqual(payload[offset + 8:offset + 8 + name_length], b"Test Tone")
            self.assertGreater(report["preset_bytes"], 1000)
            self.assertEqual(report["preset_file"], "measured.fmpreset")
            self.assertNotIn(str(directory), output.with_suffix(".fmpreset.json").read_text(encoding="utf-8"))
            self.assertFalse(report["contains_pcm_audio"])
            quality = report["measurement_quality"]
            self.assertEqual(quality["sample_rate_range_hz"], [0, 0])
            self.assertEqual(quality["profiles"][0]["analysis_channel"], "unknown")
            self.assertEqual(quality["clipped_profile_count"], 0)
            self.assertAlmostEqual(quality["profiles"][0]["partial_frequency_ratio_max"],
                                   65.0, places=5)
            self.assertAlmostEqual(quality["profiles"][0]["partial_frequency_ratio_min"],
                                   0.40, places=6)
            self.assertEqual(
                quality["profiles"][0]["partial_frequency_ratios_outside_0_90_1_10"], 3
            )
            self.assertTrue(output.with_suffix(".fmpreset.json").is_file())

            # The writer accepts ten independently sampled velocities on one
            # key and stores their actual MIDI values rather than fixed slots.
            velocities = (8, 20, 32, 44, 56, 68, 80, 92, 104, 116)
            profiles = []
            for velocity in velocities:
                profile = copy.deepcopy(item)
                profile["velocity"] = velocity
                profile["file"] = f"C4_vel{velocity}.wav"
                profiles.append(profile)
            expanded = Path(directory) / "ten-velocity.fmpreset"
            expanded_report = write_preset(
                profiles, expanded, "Ten Velocity Profiles", body_metadata
            )
            expanded_payload = expanded.read_bytes()
            expanded_header = struct.unpack_from("<9I", expanded_payload, 8)
            self.assertEqual(expanded_header, (3, 88, 10, 128, 27, 22, 10, 24, 10))
            self.assertEqual(expanded_report["min_velocity_profiles_per_key"], 10)
            self.assertEqual(expanded_report["velocity_values_covered"], list(velocities))
            self.assertFalse(expanded_report["contains_pcm_audio"])


class ArchiveStreamingTests(unittest.TestCase):
    def _write_archive(self, archive_path: Path, sample_bytes: bytes, checksum: bool = True):
        sample_name = "INSPiano_Vel03_A4_01.wav"
        with zipfile.ZipFile(archive_path, "w", compression=zipfile.ZIP_DEFLATED) as zf:
            zf.writestr(sample_name, sample_bytes)
            if checksum:
                manifest = f"{hashlib.sha256(sample_bytes).hexdigest()}  {sample_name}\n"
                zf.writestr("SHA256SUMS", manifest)
        return sample_name

    def test_checksum_manifest_does_not_read_wav_payload(self):
        sample_bytes = bytes(range(256)) * 8193
        with tempfile.TemporaryDirectory() as directory:
            archive_path = Path(directory) / "samples.zip"
            sample_name = self._write_archive(archive_path, sample_bytes)
            original_read = zipfile.ZipFile.read

            def reject_audio_read(archive, name, *args, **kwargs):
                filename = name.filename if isinstance(name, zipfile.ZipInfo) else str(name)
                if filename.lower().endswith(".wav"):
                    raise AssertionError("WAV payload must not be loaded with ZipFile.read")
                return original_read(archive, name, *args, **kwargs)

            with zipfile.ZipFile(archive_path) as zf:
                with mock.patch.object(zipfile.ZipFile, "read", new=reject_audio_read):
                    expected = analysis.read_expected_checksums(zf)

            self.assertEqual(
                expected[sample_name], hashlib.sha256(sample_bytes).hexdigest()
            )

    def test_zip_member_is_spooled_and_hashed_in_one_pass(self):
        sample_bytes = bytes(range(251)) * 5000
        expected_hash = hashlib.sha256(sample_bytes).hexdigest()
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            archive_path = root / "samples.zip"
            sample_name = self._write_archive(archive_path, sample_bytes)
            analysis_root = root / "analysis-temp"
            seen_paths = []
            member_open_count = 0
            original_open = zipfile.ZipFile.open
            original_read = zipfile.ZipFile.read

            def count_member_open(archive, name, *args, **kwargs):
                nonlocal member_open_count
                filename = name.filename if isinstance(name, zipfile.ZipInfo) else str(name)
                if filename == sample_name:
                    member_open_count += 1
                return original_open(archive, name, *args, **kwargs)

            def reject_audio_read(archive, name, *args, **kwargs):
                filename = name.filename if isinstance(name, zipfile.ZipInfo) else str(name)
                if filename.lower().endswith(".wav"):
                    raise AssertionError("WAV payload must not be loaded with ZipFile.read")
                return original_read(archive, name, *args, **kwargs)

            def fake_analyze(name, payload, include_source_hash=True):
                self.assertEqual(name, sample_name)
                self.assertFalse(include_source_hash)
                self.assertIsInstance(payload, Path)
                self.assertTrue(payload.is_file())
                self.assertEqual(payload.stat().st_size, len(sample_bytes))
                self.assertEqual(payload.read_bytes(), sample_bytes)
                seen_paths.append(payload)
                return {"file": name, "source_bytes": payload.stat().st_size, "sha256": None}

            with zipfile.ZipFile(archive_path) as zf:
                with mock.patch.object(zipfile.ZipFile, "open", new=count_member_open):
                    with mock.patch.object(zipfile.ZipFile, "read", new=reject_audio_read):
                        with mock.patch.object(analysis, "analyze_wav", side_effect=fake_analyze):
                            result = analysis.analyze_zip_member(
                                zf, sample_name, analysis_root, expected_hash
                            )

            self.assertEqual(result["source_bytes"], len(sample_bytes))
            self.assertEqual(result["sha256"], expected_hash)
            self.assertEqual(member_open_count, 1)
            self.assertEqual(len(seen_paths), 1)
            self.assertFalse(seen_paths[0].exists())
            self.assertEqual(list(analysis_root.iterdir()), [])

    def test_zip_member_real_audio_measurement_matches_direct_path(self):
        sample_rate = 48000
        time = np.arange(sample_rate * 2, dtype=np.float64) / sample_rate
        envelope = np.exp(-time * 1.15)
        left = envelope * (
            0.55 * np.sin(2.0 * np.pi * 440.0 * time)
            + 0.16 * np.sin(2.0 * np.pi * 880.0 * time + 0.3)
        )
        right = envelope * (
            0.48 * np.sin(2.0 * np.pi * 440.0 * time + 0.04)
            + 0.14 * np.sin(2.0 * np.pi * 880.0 * time + 0.5)
        )
        audio = np.column_stack((left, right))
        sample_name = "INSPiano_Vel03_A4_01.wav"

        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            source_path = root / sample_name
            sf.write(source_path, audio, sample_rate, format="WAV", subtype="PCM_24")
            sample_bytes = source_path.read_bytes()
            archive_path = root / "samples.zip"
            with zipfile.ZipFile(archive_path, "w", compression=zipfile.ZIP_DEFLATED) as zf:
                zf.write(source_path, sample_name)

            expected = analysis.analyze_wav(sample_name, source_path)
            with zipfile.ZipFile(archive_path) as zf:
                actual = analysis.analyze_zip_member(
                    zf, sample_name, root / "analysis-temp",
                    hashlib.sha256(sample_bytes).hexdigest(),
                )

            self.assertEqual(actual["sha256"], expected["sha256"])
            for key in (
                "midi", "layer", "sample_rate", "subtype", "channels",
                "analysis_channel", "pitch_cents", "sample_rms",
                "stereo_corr", "stereo_width_db",
            ):
                self.assertEqual(actual[key], expected[key])
            np.testing.assert_allclose(
                actual["envelope"], expected["envelope"], rtol=0.0, atol=0.0
            )
            self.assertEqual(list((root / "analysis-temp").iterdir()), [])

    def test_zip_checksum_mismatch_fails_before_analysis_and_cleans_temp_file(self):
        sample_bytes = bytes(range(251)) * 100
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            archive_path = root / "samples.zip"
            sample_name = self._write_archive(archive_path, sample_bytes)
            analysis_root = root / "analysis-temp"

            with zipfile.ZipFile(archive_path) as zf:
                with mock.patch.object(analysis, "analyze_wav") as analyser:
                    with self.assertRaisesRegex(ValueError, "source SHA-256 mismatch"):
                        analysis.analyze_zip_member(
                            zf, sample_name, analysis_root, "0" * 64
                        )
                    analyser.assert_not_called()

            self.assertEqual(list(analysis_root.iterdir()), [])

    def test_measurement_details_are_written_record_by_record(self):
        item = {
            "file": "INSPiano_Vel03_A4_01.wav",
            "midi": 69,
            "layer": 3,
            "sha256": "a" * 64,
            "sample_rate": 48000,
            "subtype": "PCM_24",
            "channels": 2,
            "stable_fft_window_seconds": 0.24,
            "partial_amplitude_window_seconds": 0.05,
            "frequency_tracking_window_seconds": 0.1,
            "onset_seconds": 0.01,
            "onset_frame": 480,
            "duration": 2.0,
            "peak_dbfs": -4.0,
            "sample_rms": 0.2,
            "pitch_cents": 0.1,
            "partial_detected_count": 1,
            "partial_searchable_count": 128,
            "partial_detection_ratio": 1.0 / 128.0,
            "sustain_gain": 1.0,
            "inharmonicity": 0.0001,
            "attack": 0.02,
            "decay_t20": 2.0,
            "stereo_corr": 0.98,
            "stereo_width_db": -18.0,
            "envelope": [0.1, 0.2],
            "partials": [
                None,
                {"decay_fit_points": 4, "decay_t20_fitted": True, "amplitude": [0.1]},
            ],
            "noise": [[0.01, 0.02]],
            "noise_stereo": [[0.0, 0.1]],
            "body_modes": [0.05],
            "body_pan": [0.1],
        }
        with tempfile.TemporaryDirectory() as directory:
            output = Path(directory) / "measurements.json"
            with mock.patch.object(
                json, "dumps", side_effect=AssertionError("whole JSON payload must not be built")
            ):
                analysis.write_measurement_details(
                    [item], output, "samples.zip", "b" * 64, [100.0, 200.0]
                )

            payload = output.read_text(encoding="utf-8")
            self.assertTrue(payload.endswith("\n"))
            details = json.loads(payload)
            self.assertEqual(details["source_archive"], "samples.zip")
            self.assertEqual(details["source_zip_sha256"], "b" * 64)
            self.assertEqual(len(details["samples"]), 1)
            sample = details["samples"][0]
            self.assertEqual(sample["velocity_layer"], 3)
            self.assertEqual(sample["sha256"], "a" * 64)
            self.assertEqual(sample["partial_decay_fit_points"], [0, 4])
            self.assertEqual(sample["partial_decay_t20_fitted"], [False, True])
            self.assertEqual(details["measurement_schema"]["body_mode_frequencies_hz"],
                             [100.0, 200.0])

    def test_zip_archive_hash_uses_chunked_file_reads(self):
        sample_bytes = bytes(range(251)) * 8192
        with tempfile.TemporaryDirectory() as directory:
            archive_path = Path(directory) / "samples.zip"
            self._write_archive(archive_path, sample_bytes)
            expected = hashlib.sha256(archive_path.read_bytes()).hexdigest()
            with mock.patch.object(
                Path, "read_bytes", side_effect=AssertionError("whole-file read is not allowed")
            ):
                actual = analysis.sha256_audio_source(archive_path, chunk_bytes=257)
            self.assertEqual(actual, expected)


class OptionalKontaktDependencyTests(unittest.TestCase):
    def test_standard_audio_folder_measurement_does_not_import_kontakt(self):
        sample_rate = 48000
        time = np.arange(sample_rate * 2, dtype=np.float64) / sample_rate
        envelope = np.exp(-time * 1.1)
        left = envelope * (
            0.55 * np.sin(2.0 * np.pi * 261.625565 * time)
            + 0.16 * np.sin(2.0 * np.pi * 523.25113 * time)
        )
        right = envelope * (
            0.52 * np.sin(2.0 * np.pi * 261.625565 * time + 0.025)
            + 0.15 * np.sin(2.0 * np.pi * 523.25113 * time + 0.1)
        )

        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            audio_dir = root / "audio"
            audio_dir.mkdir()
            sf.write(
                audio_dir / "C4_vel80.wav", np.column_stack((left, right)),
                sample_rate, format="WAV", subtype="PCM_24",
            )
            output = root / "Measured.fmpreset"

            # Make any accidental import of the Kontakt-only implementation fail.
            with patch.dict(sys.modules, {
                "measurement_engine.kontakt": None,
                "scipy": None,
                "scipy.signal": None,
            }):
                with redirect_stdout(io.StringIO()):
                    status = measurement_main([
                        "--input-dir", str(audio_dir),
                        "--output", str(output),
                        "--name", "WAV-only fixture",
                        "--workers", "1",
                    ])

            self.assertEqual(status, 0)
            self.assertTrue(output.is_file())
            self.assertTrue(output.with_suffix(".fmpreset.json").is_file())


if __name__ == "__main__":
    unittest.main()
