"""Synthetic regression tests for the bounded-memory NCW block decoder."""
from __future__ import annotations

import hashlib
import struct
import tempfile
import unittest
from unittest import mock
from pathlib import Path

import numpy as np
import soundfile as sf

from tools import generate_meta_piano_data as analysis
from measurement_engine.cli import discover_profiles, measure_folder

from tools.ncw_stream import (
    BLOCK_FRAMES, BLOCK_SIGNATURE, FILE_SIGNATURES, NcwDecodeError,
    decode_ncw_to_memmap, estimate_ncw_decoded_bytes,
)


def _pack_signed(values, width):
    mask = (1 << width) - 1
    accumulator = available = 0
    output = bytearray()
    for item in values:
        accumulator |= (int(item) & mask) << available
        available += width
        while available >= 8:
            output.append(accumulator & 0xFF)
            accumulator >>= 8
            available -= 8
    if available:
        output.append(accumulator & 0xFF)
    return bytes(output)


def _subblock(values, bits, flags=0):
    values = np.asarray(values, dtype=np.int64)
    if bits > 0:
        deltas = np.zeros(BLOCK_FRAMES, dtype=np.int64)
        deltas[:-1] = np.diff(values)
        payload = _pack_signed(deltas, bits)
    else:
        payload = _pack_signed(values, -bits)
    base = int(values[0])
    base = ((base + 2**31) & 0xFFFFFFFF) - 2**31
    return BLOCK_SIGNATURE + struct.pack("<ihHI", base, bits, flags, 0) + payload


def _make_ncw(groups, frames, channels, depth, is_float=False,
              corrupt_table=None):
    encoded_groups = [
        b"".join(_subblock(samples, bits, flags) for samples in channel_arrays)
        for channel_arrays, bits, flags in groups
    ]
    offsets = [0]
    for group in encoded_groups:
        offsets.append(offsets[-1] + len(group))
    data_size = offsets[-1]
    if corrupt_table == "sentinel":
        offsets[-1] -= 1
    if corrupt_table == "nonmonotonic":
        offsets[1] = offsets[2]

    table = b"".join(struct.pack("<I", value) for value in offsets)
    data_offset = 120 + len(table)
    header = bytearray(120)
    header[:8] = FILE_SIGNATURES[0]
    struct.pack_into(
        "<HHIIIII", header, 8,
        channels, depth, 48000, frames, 120, data_offset, data_size,
    )
    struct.pack_into("<I", header, 32, 1 if is_float else 0)
    return bytes(header) + table + b"".join(encoded_groups)


def _padded(values):
    block = np.zeros(BLOCK_FRAMES, dtype=np.int64)
    values = np.asarray(values, dtype=np.int64)
    block[:len(values)] = values
    return block


class NcwStreamTests(unittest.TestCase):
    def _decode(self, payload):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        root = Path(temp.name)
        source, output = root / "input.ncw", root / "samples.float64"
        source.write_bytes(payload)
        mapped, info = decode_ncw_to_memmap(source, output)
        self.addCleanup(mapped._mmap.close)
        return mapped, info

    def test_pcm16_mid_side_and_direct_groups_stream_to_memmap(self):
        n = np.arange(BLOCK_FRAMES, dtype=np.int64)
        left, right = 2 * n, 2 * n + 20
        mid, side = (left + right) // 2, (left - right) // 2
        second_left = _padded(np.full(88, -200))
        second_right = _padded(np.full(88, 100))
        payload = _make_ncw([
            ([mid, side], 4, 1),
            ([second_left, second_right], -16, 0),
        ], frames=600, channels=2, depth=16)

        mapped, info = self._decode(payload)
        self.assertIsInstance(mapped, np.memmap)
        self.assertEqual(mapped.shape, (600, 2))
        self.assertEqual((info.blocks, info.mid_side_blocks), (2, 1))
        expected_left = np.concatenate((left, np.full(88, -200))) / 32768.0
        expected_right = np.concatenate((right, np.full(88, 100))) / 32768.0
        np.testing.assert_array_equal(mapped[:, 0], expected_left)
        np.testing.assert_array_equal(mapped[:, 1], expected_right)

    def test_sign_extends_packed_pcm24_values(self):
        values = np.resize(
            np.array([-8388608, -123456, -1, 0, 1, 123456, 8388607]), 512
        )
        mapped, info = self._decode(
            _make_ncw([([values], -24, 0)], 512, 1, 24)
        )
        np.testing.assert_array_equal(mapped[:, 0], values.astype(np.float64) / 8388608.0)
        self.assertEqual(info.bits_per_sample, 24)

    def test_decodes_float32_raw_blocks(self):
        samples = np.linspace(-0.8, 0.8, 512, dtype=np.float32)
        bits = samples.view(np.int32).astype(np.int64)
        payload = bytearray(
            _make_ncw([([bits], -32, 2)], 512, 1, 32, is_float=True)
        )
        # The header's 0x20 word is not the authority for sample decoding.
        struct.pack_into("<I", payload, 32, 0)
        mapped, info = self._decode(bytes(payload))
        np.testing.assert_array_equal(mapped[:, 0], samples.astype(np.float64))
        self.assertEqual(info.sample_format, "float32")

    def test_decodes_float32_delta_blocks(self):
        samples = np.linspace(-0.2, 0.2, 512, dtype=np.float32)
        raw = samples.view(np.uint32).astype(np.uint64)
        delta_u = np.zeros(512, dtype=np.uint64)
        delta_u[:-1] = (raw[1:] - raw[:-1]) & 0xFFFFFFFF
        delta = ((delta_u.astype(np.int64) + 2**31) & 0xFFFFFFFF) - 2**31
        base = int(raw[0])
        base = ((base + 2**31) & 0xFFFFFFFF) - 2**31
        block = (
            BLOCK_SIGNATURE + struct.pack("<ihHI", base, 32, 2, 0)
            + _pack_signed(delta, 32)
        )
        header = bytearray(120)
        header[:8] = FILE_SIGNATURES[0]
        data_offset = 128
        struct.pack_into("<HHIIIII", header, 8, 1, 32, 48000, 512, 120, data_offset, len(block))
        struct.pack_into("<I", header, 32, 1)
        payload = bytes(header) + struct.pack("<II", 0, len(block)) + block
        mapped, _ = self._decode(payload)
        np.testing.assert_array_equal(mapped[:, 0], samples.astype(np.float64))

    def test_ncw_decoded_size_estimate_uses_frames_and_channels(self):
        left = np.zeros(BLOCK_FRAMES, dtype=np.int64)
        right = np.ones(BLOCK_FRAMES, dtype=np.int64)
        payload = _make_ncw([([left, right], -16, 0)], 512, 2, 16)
        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory) / "estimate.ncw"
            source.write_bytes(payload)
            self.assertEqual(estimate_ncw_decoded_bytes(source), 512 * 2 * 8)
            with self.assertRaisesRegex(NcwDecodeError, "exceeding the configured limit"):
                estimate_ncw_decoded_bytes(source, max_output_bytes=1024)

    def test_auto_worker_count_uses_decoded_ncw_size_not_compressed_size(self):
        from measurement_engine.cli import automatic_worker_count

        with tempfile.TemporaryDirectory() as directory:
            paths = []
            for index in range(8):
                path = Path(directory) / f"sample-{index}.ncw"
                path.write_bytes(b"tiny")
                paths.append(path)
            with mock.patch(
                "measurement_engine.cli.sf.info", side_effect=RuntimeError("NCW is not SoundFile")
            ):
                with mock.patch(
                    "tools.ncw_stream.estimate_ncw_decoded_bytes", return_value=1024 ** 3
                ):
                    with mock.patch("measurement_engine.cli.os.cpu_count", return_value=8):
                        workers = automatic_worker_count(paths)
        self.assertEqual(workers, 1)

    def test_rejects_decoded_output_above_configured_limit_before_file_creation(self):
        header = bytearray(120)
        header[:8] = FILE_SIGNATURES[0]
        struct.pack_into("<HHIIIII", header, 8, 1, 16, 48000, 512, 120, 120, 0)
        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory) / "large.ncw"
            output = Path(directory) / "decoded.bin"
            source.write_bytes(header)
            with self.assertRaisesRegex(NcwDecodeError, "exceeding the configured limit"):
                decode_ncw_to_memmap(source, output, max_output_bytes=1024)
            self.assertFalse(output.exists())

    def test_existing_output_file_is_never_truncated_or_deleted(self):
        values = np.zeros(BLOCK_FRAMES, dtype=np.int64)
        payload = bytearray(_make_ncw([([values], -16, 0)], 512, 1, 16))
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            source = root / "input.ncw"
            output = root / "existing.bin"
            source.write_bytes(payload)
            output.write_bytes(b"caller-owned output")
            with self.assertRaises(FileExistsError):
                decode_ncw_to_memmap(source, output)
            self.assertEqual(output.read_bytes(), b"caller-owned output")

    def test_header_gap_before_offset_table_is_rejected(self):
        values = np.zeros(BLOCK_FRAMES, dtype=np.int64)
        payload = bytearray(_make_ncw([([values], -16, 0)], 512, 1, 16))
        struct.pack_into("<I", payload, 20, 124)
        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory) / "header-gap.ncw"
            output = Path(directory) / "decoded.bin"
            source.write_bytes(payload)
            with self.assertRaisesRegex(NcwDecodeError, "unsupported header/table offsets"):
                decode_ncw_to_memmap(source, output)
            self.assertFalse(output.exists())

    def test_rejects_non_finite_float32_samples(self):
        samples = np.zeros(BLOCK_FRAMES, dtype=np.float32)
        samples[37] = np.nan
        bits = samples.view(np.int32).astype(np.int64)
        payload = _make_ncw([([bits], -32, 2)], 512, 1, 32, is_float=True)
        with self.assertRaisesRegex(NcwDecodeError, "non-finite samples"):
            self._decode(payload)

    def test_rejects_truncated_header_and_audio_region(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            source, output = root / "short.ncw", root / "decoded.bin"
            source.write_bytes(bytes(119))
            with self.assertRaisesRegex(NcwDecodeError, "truncated NCW header"):
                decode_ncw_to_memmap(source, output)
            self.assertFalse(output.exists())

            values = np.zeros(BLOCK_FRAMES, dtype=np.int64)
            payload = _make_ncw([([values], -16, 0)], 512, 1, 16)
            source.write_bytes(payload[:-1])
            with self.assertRaisesRegex(NcwDecodeError, "audio data region extends beyond end of file"):
                decode_ncw_to_memmap(source, output)
            self.assertFalse(output.exists())

    def test_accepts_second_known_file_signature(self):
        values = np.resize(np.array([-32768, -1, 0, 1, 32767]), BLOCK_FRAMES)
        payload = bytearray(_make_ncw([([values], -16, 0)], 512, 1, 16))
        payload[:8] = FILE_SIGNATURES[1]
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            source, output = root / "signature-2.ncw", root / "decoded.bin"
            source.write_bytes(payload)
            mapped, info = decode_ncw_to_memmap(source, output)
            try:
                self.assertEqual(info.frames, 512)
                np.testing.assert_array_equal(
                    mapped[:, 0], values.astype(np.float64) / 32768.0
                )
            finally:
                mapped._mmap.close()

    def test_rejects_bad_terminal_offset(self):
        values = np.zeros(512, dtype=np.int64)
        payload = _make_ncw(
            [([values], -16, 0)], 512, 1, 16, corrupt_table="sentinel"
        )
        with self.assertRaisesRegex(NcwDecodeError, "terminal block offset"):
            self._decode(payload)

    def test_rejects_nonmonotonic_offsets_before_writing_samples(self):
        values = np.zeros(1024, dtype=np.int64)
        payload = _make_ncw([
            ([_padded(values[:512])], -16, 0),
            ([_padded(values[512:])], -16, 0),
        ], 1024, 1, 16, corrupt_table="nonmonotonic")
        with self.assertRaisesRegex(NcwDecodeError, "strictly increasing"):
            self._decode(payload)

    def test_rejects_unverified_zero_and_one_bit_blocks(self):
        for bits in (0, 1):
            with self.subTest(bits=bits):
                body = (
                    BLOCK_SIGNATURE + struct.pack("<ihHI", 0, bits, 0, 0)
                    + bytes(1024)
                )
                header = bytearray(120)
                header[:8] = FILE_SIGNATURES[0]
                struct.pack_into("<HHIIIII", header, 8, 1, 16, 48000, 512, 120, 128, len(body))
                payload = bytes(header) + struct.pack("<II", 0, len(body)) + body
                with self.assertRaisesRegex(NcwDecodeError, "width"):
                    self._decode(payload)

    def test_rejects_unknown_flags_and_mono_mid_side(self):
        values = np.zeros(512, dtype=np.int64)
        for flags, message in ((4, "flags"), (1, "mid/side")):
            with self.subTest(flags=flags):
                body = (
                    BLOCK_SIGNATURE + struct.pack("<ihHI", 0, -16, flags, 0)
                    + _pack_signed(values, 16)
                )
                header = bytearray(120)
                header[:8] = FILE_SIGNATURES[0]
                struct.pack_into("<HHIIIII", header, 8, 1, 16, 48000, 512, 120, 128, len(body))
                payload = bytes(header) + struct.pack("<II", 0, len(body)) + body
                with self.assertRaisesRegex(NcwDecodeError, message):
                    self._decode(payload)

    def test_rejects_mid_side_flag_mismatch_between_stereo_channels(self):
        values = np.zeros(BLOCK_FRAMES, dtype=np.int64)
        payload = bytearray(
            _make_ncw([([values, values], -16, 0)], 512, 2, 16)
        )
        second_channel_header = 128 + 16 + (BLOCK_FRAMES * 16 // 8)
        struct.pack_into("<H", payload, second_channel_header + 10, 1)
        with self.assertRaisesRegex(NcwDecodeError, "mid/side flag changes"):
            self._decode(bytes(payload))

    def test_cli_discovers_and_measures_supported_ncw_audio(self):
        sample_rate = 48000
        frames = sample_rate * 2
        time = np.arange(frames, dtype=np.float64) / sample_rate
        left_float = (
            0.55 * np.sin(2.0 * np.pi * 440.0 * time)
            + 0.16 * np.sin(2.0 * np.pi * 880.0 * time + 0.3)
        )
        right_float = (
            0.48 * np.sin(2.0 * np.pi * 440.0 * time + 0.04)
            + 0.14 * np.sin(2.0 * np.pi * 880.0 * time + 0.5)
        )
        left = np.rint(left_float * 32767.0).astype(np.int64)
        right = np.rint(right_float * 32767.0).astype(np.int64)
        groups = []
        for first in range(0, frames, BLOCK_FRAMES):
            groups.append((
                [
                    _padded(left[first:first + BLOCK_FRAMES]),
                    _padded(right[first:first + BLOCK_FRAMES]),
                ],
                -16,
                0,
            ))
        payload = _make_ncw(groups, frames, 2, 16)

        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            input_root = root / "input"
            input_root.mkdir()
            ncw_path = input_root / "INSPiano_Vel03_A4_01.ncw"
            wav_path = root / "INSPiano_Vel03_A4_01.wav"
            ncw_path.write_bytes(payload)
            sf.write(
                wav_path,
                np.column_stack((left, right)).astype(np.float64) / 32768.0,
                sample_rate,
                format="WAV",
                subtype="PCM_16",
            )

            discovered = discover_profiles(input_root, None)
            self.assertEqual(len(discovered), 1)
            ncw_profile = next(item for item in discovered if item[0].suffix == ".ncw")
            self.assertEqual((ncw_profile[1], ncw_profile[2]), (69, 80))

            with self.assertRaisesRegex(ValueError, "expected 48kHz PCM_24 stereo"):
                analysis.analyze_wav("INSPiano_Vel03_A4_01.wav", ncw_path)
            measured = analysis.analyze_wav(
                "INSPiano_Vel03_A4_01.wav", ncw_path, strict_format=False
            )
            reference = analysis.analyze_wav(
                "INSPiano_Vel03_A4_01.wav", wav_path, strict_format=False
            )

            self.assertEqual(measured["sha256"], hashlib.sha256(payload).hexdigest())
            self.assertEqual(measured["sample_rate"], sample_rate)
            self.assertEqual(measured["channels"], 2)
            self.assertGreater(measured["partial_detected_count"], 0)
            for key in (
                "analysis_channel", "channel_rms", "sample_rms",
                "pitch_cents", "partial_detected_count",
                "partial_searchable_count", "stereo_corr",
                "stereo_width_db", "clipping_fraction",
            ):
                self.assertEqual(measured[key], reference[key])
            np.testing.assert_allclose(
                measured["envelope"], reference["envelope"], rtol=0.0, atol=1e-15
            )
            self.assertEqual(measured["partials"], reference["partials"])

            preset_path = root / "Measured-NCW.fmpreset"
            with mock.patch.object(
                Path, "write_text",
                side_effect=AssertionError("whole-string measurement reports are forbidden"),
            ):
                report = measure_folder(
                    input_root, preset_path, "Measured NCW", None, None, workers=1
                )
            self.assertTrue(preset_path.is_file())
            self.assertTrue(preset_path.with_suffix(".fmpreset.json").is_file())
            self.assertEqual(report["measurement_runtime"]["parallel_strategy"], "serial")
            self.assertEqual(
                report["source_sha256"][ncw_path.name], hashlib.sha256(payload).hexdigest()
            )


    def test_rejects_extra_bytes_inside_a_block_group(self):
        values = np.zeros(512, dtype=np.int64)
        payload = bytearray(_make_ncw([([values], -16, 0)], 512, 1, 16))
        data_offset = 128
        payload.append(0x55)
        terminal = struct.unpack_from("<I", payload, 124)[0] + 1
        struct.pack_into("<I", payload, 124, terminal)
        struct.pack_into("<I", payload, 28, terminal)
        with self.assertRaisesRegex(NcwDecodeError, "unconsumed payload"):
            self._decode(bytes(payload))

    def test_removes_partial_memmap_after_decode_failure(self):
        values = np.zeros(512, dtype=np.int64)
        payload = bytearray(_make_ncw([([values], -16, 0)], 512, 1, 16))
        payload[128] ^= 0xFF  # corrupt the first block signature after the map is created
        with tempfile.TemporaryDirectory() as directory:
            source, output = Path(directory) / "bad.ncw", Path(directory) / "failed.bin"
            source.write_bytes(payload)
            with self.assertRaisesRegex(NcwDecodeError, "channel block signature"):
                decode_ncw_to_memmap(source, output)
            self.assertFalse(output.exists())


if __name__ == "__main__":
    unittest.main()
