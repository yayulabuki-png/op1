"""Regression tests for the PURE PIANO Kontakt zone-map importer."""
from __future__ import annotations

import tempfile
import json
import unittest
from unittest import mock

import numpy as np
import soundfile as sf
from pathlib import Path

from measurement_engine.kontakt import (
    KONTAKT_MAX_SOURCE_DECODED_BYTES,
    expand_kontakt_zones, parse_kontakt_nka, _apply_zone_playback,
    _DecodedSampleCache, _resolve_sample, write_kontakt_playback_bank,
    measure_kontakt_zone_map,
)
from measurement_engine.library import aggregate_note_takes


def zone_row(zone_id=7, sample="Samples/C4.wav", low_key=59, high_key=60,
             root_key=60, low_vel=1, high_vel=127, group_index=0):
    return "|".join(map(str, [
        "ZONE", 0, zone_id, sample, "wav", low_key, high_key, root_key,
        low_vel, high_vel, 0, 0, 0, 0, 0, 0, 0, group_index, 0, 0, 0, 44100,
    ]))


class KontaktZoneMapTests(unittest.TestCase):
    def test_parses_zone_and_loop_metadata_from_nka(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "kontakt-map.nka"
            path.write_text(
                "zone_rows\nPURE_PIANO_KONTAKT_MAP|1\n"
                + zone_row()
                + "\nLOOP|7|0|1|120|4000|64|0|0\n",
                encoding="utf-8",
            )
            zones, loops = parse_kontakt_nka(path)
        self.assertEqual(len(zones), 1)
        self.assertEqual(zones[0]["root_key"], 60)
        self.assertEqual(zones[0]["sample_extension"], ".wav")
        self.assertEqual(zones[0]["low_velocity"], 1)
        self.assertEqual(len(zones[0]["loops"]), 1)
        self.assertEqual(loops[0]["length"], 4000)


    def test_parses_group_cycle_round_robin_classes_and_positions(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "kontakt-map.nka"
            path.write_text(
                "rows\nPURE_PIANO_KONTAKT_MAP|1\n"
                "GROUP|4|3\nGROUP|2|3\n"
                + zone_row(zone_id=8, low_key=60, high_key=60, group_index=4)
                + "\n"
                + zone_row(zone_id=9, low_key=61, high_key=61, group_index=2),
                encoding="utf-8",
            )
            zones, _ = parse_kontakt_nka(path)
        by_id = {zone["zone_id"]: zone for zone in zones}
        self.assertEqual(by_id[8]["round_robin_class"], 4)
        self.assertEqual(by_id[8]["round_robin_position"], 2)
        self.assertEqual(by_id[9]["round_robin_class"], 4)
        self.assertEqual(by_id[9]["round_robin_position"], 1)

    def test_writes_distinct_pcm_playback_bank_and_zone_metadata(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            source = root / "C4.wav"
            sf.write(source, np.linspace(-0.25, 0.25, 512), 44100, subtype="PCM_24")
            zone = {
                "zone_id": 7, "group_index": 0,
                "round_robin_class": 1, "round_robin_position": 1,
                "low_key": 60, "high_key": 60, "root_key": 60,
                "low_velocity": 1, "high_velocity": 127,
                "fade_low_key": 0, "fade_high_key": 0,
                "fade_low_velocity": 0, "fade_high_velocity": 0,
                "sample_start": 4, "sample_end": 500,
                "sample_mod_range": 64, "sample_rate": 44100,
                "tune_raw": 0, "volume_raw": -125, "pan_raw": 150,
                "loops": [{
                    "mode": 3, "start": 100, "length": 200,
                    "crossfade": 5000, "count": 0, "tuning": 25,
                }],
            }
            output = root / "Measured.fmpreset"
            report = write_kontakt_playback_bank(
                root, [zone], {7: source}, output
            )
            bank = root / report["file"]
            data = bank.read_bytes()

        self.assertEqual(data[:8], b"PPKTBK1\0")
        import struct
        version, sample_count, zone_count = struct.unpack_from("<III", data, 8)
        self.assertEqual((version, sample_count, zone_count), (1, 1, 1))
        self.assertEqual(report["unique_source_sample_count"], 1)
        self.assertEqual(report["zone_count"], 1)
        self.assertEqual(report["contains_pcm_audio"], True)
        self.assertEqual(len(report["sha256"]), 64)
        self.assertGreater(len(data), 512 * 4)

    def test_kontakt_workflow_streams_manifest_sidecar_hash_and_report(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            sample_folder = root / "Samples"
            sample_folder.mkdir()
            sample = sample_folder / "C4.wav"
            sf.write(
                sample, np.sin(np.arange(4096) * 2.0 * np.pi * 440.0 / 44100.0),
                44100, subtype="PCM_24",
            )
            map_file = root / "kontakt.nka"
            map_file.write_text(
                "zone_rows\nPURE_PIANO_KONTAKT_MAP|1\n"
                + zone_row(sample="Samples/C4.wav", low_key=60, high_key=60),
                encoding="utf-8",
            )
            output = root / "Measured.fmpreset"

            def fake_measure_library(input_dir, manifest_path, preset_path,
                                     preset_name, body_modes_file, workers=0):
                preset_path.write_bytes(b"fake-parameter-preset")
                sidecar_path = preset_path.with_suffix(
                    preset_path.suffix + ".acoustics.json"
                )
                with sidecar_path.open("w", encoding="utf-8") as stream:
                    json.dump({"event_models": [], "microphones": []}, stream)
                    stream.write("\n")
                return {
                    "format_version": 4,
                    "acoustic_sidecar_file": sidecar_path.name,
                }

            with (
                mock.patch(
                    "measurement_engine.library.measure_library_manifest",
                    side_effect=fake_measure_library,
                ),
                mock.patch.object(
                    Path, "read_bytes",
                    side_effect=AssertionError("whole-file Kontakt reads are forbidden"),
                ),
                mock.patch.object(
                    Path, "write_text",
                    side_effect=AssertionError("whole-string Kontakt writes are forbidden"),
                ),
            ):
                report = measure_kontakt_zone_map(
                    root, map_file, output, "Kontakt test", workers=1
                )

            sidecar_path = output.with_suffix(".fmpreset.acoustics.json")
            report_path = output.with_suffix(".fmpreset.json")
            with sidecar_path.open("r", encoding="utf-8") as stream:
                sidecar = json.load(stream)
            with report_path.open("r", encoding="utf-8") as stream:
                report_file = json.load(stream)

            self.assertTrue(output.with_suffix(".kontaktbank").is_file())
            self.assertEqual(len(report["acoustic_sidecar_sha256"]), 64)
            self.assertEqual(
                report["acoustic_sidecar_sha256"],
                report_file["acoustic_sidecar_sha256"],
            )
            self.assertEqual(
                sidecar["kontakt_zone_measurement"]["expanded_zone_key_velocity_take_count"],
                1,
            )

    def test_kontakt_zone_workdir_is_cleaned_when_total_temp_audio_cap_is_exceeded(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            samples = root / "Samples"
            samples.mkdir()
            sf.write(
                samples / "C4.wav",
                np.sin(np.arange(4096) * 2.0 * np.pi * 440.0 / 44100.0),
                44100, subtype="PCM_24",
            )
            map_file = root / "kontakt.nka"
            map_file.write_text(
                "zone_rows\nPURE_PIANO_KONTAKT_MAP|1\n"
                + zone_row(sample="Samples/C4.wav", low_key=60, high_key=60),
                encoding="utf-8",
            )
            original_temporary_directory = tempfile.TemporaryDirectory
            owners = []

            def capture_temporary_directory(*args, **kwargs):
                owner = original_temporary_directory(*args, **kwargs)
                owners.append(owner)
                return owner

            with (
                mock.patch(
                    "measurement_engine.kontakt.KONTAKT_MAX_TEMPORARY_AUDIO_BYTES",
                    1,
                ),
                mock.patch(
                    "measurement_engine.kontakt.tempfile.TemporaryDirectory",
                    side_effect=capture_temporary_directory,
                ),
            ):
                with self.assertRaisesRegex(ValueError, "total disk limit"):
                    measure_kontakt_zone_map(
                        root, map_file, root / "Measured.fmpreset",
                        "Kontakt cap test", workers=1,
                    )

            self.assertEqual(len(owners), 1)
            self.assertFalse(Path(owners[0].name).exists())

    def test_playback_bank_refuses_to_overwrite_existing_output(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            source = root / "C4.wav"
            sf.write(source, np.zeros(512, dtype=np.float64), 44100, subtype="PCM_24")
            output = root / "Measured.fmpreset"
            bank_path = output.with_suffix(".kontaktbank")
            original = b"existing user playback bank"
            bank_path.write_bytes(original)

            with self.assertRaises(FileExistsError):
                write_kontakt_playback_bank(
                    root, [{"zone_id": 7}], {7: source}, output
                )
            self.assertEqual(bank_path.read_bytes(), original)

    def test_playback_bank_rejects_samples_outside_selected_root(self):
        with tempfile.TemporaryDirectory() as directory:
            parent = Path(directory)
            root = parent / "SelectedSamples"
            root.mkdir()
            outside = parent / "Outside.wav"
            outside.write_bytes(b"not audio; path check must happen first")
            with self.assertRaisesRegex(ValueError, "outside the selected folder"):
                write_kontakt_playback_bank(
                    root, [{"zone_id": 7}], {7: outside}, root / "Measured.fmpreset"
                )

    def test_zone_key_range_expands_and_uses_velocity_midpoint(self):
        zones = [{
            "zone_id": 11, "low_key": 58, "high_key": 61,
            "low_velocity": 32, "high_velocity": 95,
        }]
        expanded = expand_kontakt_zones(zones)
        self.assertEqual(
            [(midi, velocity) for _, midi, velocity in expanded],
            [(58, 63), (59, 63), (60, 63), (61, 63)],
        )

    def test_overlapping_zones_are_kept_as_separate_takes(self):
        zones = [
            {"zone_id": 1, "low_key": 60, "high_key": 60,
             "low_velocity": 1, "high_velocity": 127},
            {"zone_id": 2, "low_key": 60, "high_key": 60,
             "low_velocity": 1, "high_velocity": 127},
        ]
        expanded = expand_kontakt_zones(zones)
        self.assertEqual(len(expanded), 2)
        self.assertEqual({zone["zone_id"] for zone, _, _ in expanded}, {1, 2})


    def test_zone_root_key_pitch_shift_is_applied_to_analysis_audio(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            sample_rate = 44100
            time = np.arange(sample_rate, dtype=np.float64) / sample_rate
            source_audio = 0.2 * np.sin(2.0 * np.pi * 440.0 * time)
            source = root / "C4.wav"
            destination = root / "shifted-C-sharp-4.wav"
            sf.write(source, source_audio, sample_rate, subtype="PCM_16")
            zone = {
                "zone_id": 9,
                "root_key": 60,
                "tune_raw": 0,
                "volume_raw": 0,
                "pan_raw": 0,
            }

            metadata = _apply_zone_playback(source, destination, zone, 61)
            shifted, actual_rate = sf.read(destination, always_2d=True)

        expected_ratio = 2.0 ** (1.0 / 12.0)
        peak_bin = int(np.argmax(np.abs(np.fft.rfft(shifted[:, 0]))))
        measured_hz = peak_bin * actual_rate / len(shifted)
        self.assertEqual(actual_rate, sample_rate)
        self.assertEqual(shifted.shape[1], 2)
        self.assertLess(len(shifted), len(source_audio))
        self.assertAlmostEqual(metadata["pitch_ratio"], expected_ratio, places=6)
        self.assertAlmostEqual(measured_hz, 440.0 * expected_ratio, delta=1.5)


    def test_decoded_sample_cache_reads_and_hashes_a_zone_source_once(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            source = root / "C4.wav"
            signal = np.zeros(44100, dtype=np.float64)
            signal[100] = 0.25
            sf.write(source, signal, 44100, subtype="PCM_16")
            cache = _DecodedSampleCache(max_bytes=1024 * 1024)

            first = cache.get(source)
            second = cache.get(source)

        self.assertIs(first[0], second[0])
        self.assertEqual(first[1], 44100)
        self.assertEqual(first[2], second[2])
        self.assertEqual(cache.misses, 1)
        self.assertEqual(cache.hits, 1)
        self.assertGreater(cache.current_bytes, 0)

    def test_cache_refuses_oversized_source_before_decoding(self):
        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory) / "large.wav"
            source.write_bytes(b"metadata fixture")
            fake_info = type(
                "AudioInfo", (),
                {"subtype": "PCM_24", "samplerate": 48000,
                 "frames": KONTAKT_MAX_SOURCE_DECODED_BYTES // 8 + 1,
                 "channels": 1},
            )()
            cache = _DecodedSampleCache()
            with (
                mock.patch(
                    "measurement_engine.kontakt.sf.info", return_value=fake_info
                ),
                mock.patch(
                    "measurement_engine.kontakt.sf.read",
                    side_effect=AssertionError("oversized sample must not be decoded"),
                ) as read_audio,
            ):
                with self.assertRaisesRegex(ValueError, "in-memory zone-transform limit"):
                    cache.get(source)
                read_audio.assert_not_called()
            self.assertEqual(cache.current_bytes, 0)
            self.assertEqual(len(cache.entries), 0)

    def test_cache_does_not_keep_single_entry_larger_than_its_budget(self):
        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory) / "sample.wav"
            sf.write(source, np.zeros(44100, dtype=np.float64), 44100, subtype="PCM_16")
            cache = _DecodedSampleCache(max_bytes=1024)
            audio, sample_rate, digest = cache.get(source)
            self.assertEqual(sample_rate, 44100)
            self.assertEqual(len(digest), 64)
            self.assertGreater(audio.nbytes, cache.max_bytes)
            self.assertEqual(cache.current_bytes, 0)
            self.assertEqual(len(cache.entries), 0)

    def test_zone_pitch_expansion_is_rejected_before_resampling_over_memory_limit(self):
        source_audio = np.ones((8192, 2), dtype=np.float64) * 0.1
        zone = {
            "zone_id": 91,
            "root_key": 108,
            "tune_raw": 0,
            "volume_raw": 0,
            "pan_raw": 0,
        }
        with (
            mock.patch(
                "measurement_engine.kontakt.KONTAKT_MAX_TRANSFORMED_AUDIO_BYTES",
                1024,
            ),
            mock.patch(
                "scipy.signal.resample_poly",
                side_effect=AssertionError("oversized resample must not be allocated"),
            ) as resample,
            tempfile.TemporaryDirectory() as directory,
        ):
            destination = Path(directory) / "shifted.wav"
            with self.assertRaisesRegex(ValueError, "pitch-transformed audio would require"):
                _apply_zone_playback(
                    Path("unused.wav"), destination, zone, 21,
                    (source_audio, 48000, "0" * 64),
                )
            resample.assert_not_called()
            self.assertFalse(destination.exists())

    def test_ncW_map_can_resolve_to_unique_exported_wav_with_same_stem(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            audio = root / "C4.wav"
            audio.write_bytes(b"authorized-export")
            zone = {
                "zone_id": 4, "sample_path": "Library/C4.ncw",
                "sample_extension": ".ncw",
            }
            self.assertEqual(_resolve_sample(root, zone), audio.resolve())

    def test_rejects_relative_sample_path_outside_selected_folder(self):
        with tempfile.TemporaryDirectory() as directory:
            parent = Path(directory)
            root = parent / "SelectedSamples"
            root.mkdir()
            outside = parent / "Outside.wav"
            outside.write_bytes(b"external-audio")
            zone = {
                "zone_id": 12,
                "sample_path": "../Outside.wav",
                "sample_extension": ".wav",
            }
            with self.assertRaisesRegex(ValueError, "sample path escapes the selected folder"):
                _resolve_sample(root, zone)

    def test_contact_zone_map_rejects_direct_ncw_without_wav_export(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            ncw = root / "C4.ncw"
            ncw.write_bytes(b"NCW fixture is not needed for resolution")
            zone = {
                "zone_id": 9, "sample_path": "C4.ncw",
                "sample_extension": ".ncw",
            }
            with self.assertRaisesRegex(ValueError, "ordinary NCW folder-measurement mode"):
                _resolve_sample(root, zone)

    def test_same_stem_fallback_ignores_symlinks_outside_selected_folder(self):
        with tempfile.TemporaryDirectory() as directory:
            parent = Path(directory)
            root = parent / "SelectedSamples"
            root.mkdir()
            outside = parent / "Outside.wav"
            outside.write_bytes(b"external-audio")
            link = root / "Outside.wav"
            try:
                link.symlink_to(outside)
            except (OSError, NotImplementedError):
                self.skipTest("symlink creation is not available on this platform")
            zone = {
                "zone_id": 13,
                "sample_path": "Library/Outside.ncw",
                "sample_extension": ".ncw",
            }
            with self.assertRaisesRegex(ValueError, "references NCW audio"):
                _resolve_sample(root, zone)

    def test_rejects_non_pure_piano_nka(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "other.nka"
            path.write_text("some_array\n1\n2\n", encoding="utf-8")
            with self.assertRaisesRegex(ValueError, "not a PURE PIANO"):
                parse_kontakt_nka(path)


    def test_explicit_worker_count_is_validated_and_capped_by_task_count(self):
        from measurement_engine.cli import automatic_worker_count
        with tempfile.TemporaryDirectory() as directory:
            first = Path(directory) / "one.wav"
            second = Path(directory) / "two.wav"
            first.write_bytes(b"header")
            second.write_bytes(b"header")
            self.assertEqual(automatic_worker_count([first, second], requested=1), 1)
            self.assertEqual(automatic_worker_count([first], requested=12), 1)
            self.assertEqual(automatic_worker_count([], requested=12), 1)
            with self.assertRaises(ValueError):
                automatic_worker_count([first], requested=-1)


class KontaktTakeAggregationTests(unittest.TestCase):
    def test_round_robin_takes_are_median_aggregated(self):
        takes = [
            {
                "pitch_cents": -4.0, "envelope": [1.0, 0.5],
                "partials": [{"phase": 0.0, "secondary_phase": 0.0,
                              "amplitude": [0.2, 0.4], "ratio": [1.0, 1.0]}],
            },
            {
                "pitch_cents": 2.0, "envelope": [1.4, 0.7],
                "partials": [{"phase": 0.2, "secondary_phase": 0.2,
                              "amplitude": [0.4, 0.6], "ratio": [1.02, 1.02]}],
            },
            {
                "pitch_cents": 0.0, "envelope": [0.8, 0.3],
                "partials": [{"phase": 0.1, "secondary_phase": 0.1,
                              "amplitude": [0.3, 0.5], "ratio": [1.01, 1.01]}],
            },
        ]
        merged = aggregate_note_takes(takes)
        self.assertEqual(merged["pitch_cents"], 0.0)
        self.assertEqual(merged["envelope"].tolist(), [1.0, 0.5])
        self.assertEqual(merged["kontakt_zone_take_count"], 3)
        self.assertAlmostEqual(merged["partials"][0]["amplitude"][0], 0.3)
        self.assertAlmostEqual(merged["partials"][0]["ratio"][0], 1.01)


if __name__ == "__main__":
    unittest.main()
