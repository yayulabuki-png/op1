"""Bounded-memory decoder for a conservative subset of Native Instruments NCW."""
from __future__ import annotations

from dataclasses import dataclass
from pathlib import Path
import os
import struct
from typing import BinaryIO

import numpy as np

HEADER_SIZE = 120
BLOCK_FRAMES = 512
FILE_SIGNATURES = (
    b"\x01\xa8\x9e\xd6\x31\x01\x00\x00",
    b"\x01\xa8\x9e\xd6\x30\x01\x00\x00",
)
BLOCK_SIGNATURE = b"\x16\x0c\x9a\x3e"
SUPPORTED_DEPTHS = (16, 24, 32)


class NcwDecodeError(ValueError):
    """The NCW file is malformed or outside the supported format subset."""


@dataclass(frozen=True)
class NcwInfo:
    frames: int
    channels: int
    sample_rate: int
    bits_per_sample: int
    sample_format: str
    blocks: int
    mid_side_blocks: int


def _read_exact(stream: BinaryIO, count: int, description: str) -> bytes:
    data = stream.read(count)
    if len(data) != count:
        raise NcwDecodeError(
            f"truncated {description}: expected {count} bytes, got {len(data)}"
        )
    return data


def _u32(stream: BinaryIO, description: str) -> int:
    return struct.unpack("<I", _read_exact(stream, 4, description))[0]


def _parse_header(
    stream: BinaryIO, file_size: int, max_output_bytes: int
):
    raw = _read_exact(stream, HEADER_SIZE, "NCW header")
    if raw[:8] not in FILE_SIGNATURES:
        raise NcwDecodeError("unsupported NCW file signature")
    channels, depth, rate, frames, table_offset, data_offset, data_size = (
        struct.unpack_from("<HHIIIII", raw, 8)
    )
    format_word = struct.unpack_from("<I", raw, 32)[0]
    if channels not in (1, 2):
        raise NcwDecodeError(f"only mono/stereo NCW is supported, got {channels}")
    if depth not in SUPPORTED_DEPTHS:
        raise NcwDecodeError("only 16/24/32-bit NCW is enabled; 8-bit is unverified")
    if rate <= 0 or rate > 768_000 or frames <= 0:
        raise NcwDecodeError("invalid sample rate or empty audio")
    if max_output_bytes <= 0:
        raise NcwDecodeError("maximum decoded output size must be positive")
    decoded_bytes = frames * channels * np.dtype(np.float64).itemsize
    if decoded_bytes > max_output_bytes:
        raise NcwDecodeError(
            f"decoded audio requires {decoded_bytes} bytes, exceeding the "
            f"configured limit of {max_output_bytes} bytes"
        )
    # The only table placement implemented and covered by this decoder is
    # immediately after the fixed header. Unknown extension/gap variants fail closed.
    if table_offset != HEADER_SIZE or data_offset < table_offset:
        raise NcwDecodeError("unsupported header/table offsets")
    blocks = (frames + BLOCK_FRAMES - 1) // BLOCK_FRAMES
    if data_offset - table_offset != (blocks + 1) * 4:
        raise NcwDecodeError("block offset table length does not match frame count")
    if data_offset + data_size > file_size:
        raise NcwDecodeError("audio data region extends beyond end of file")
    if format_word not in (0, 1):
        raise NcwDecodeError(f"unsupported sample-format word 0x{format_word:08x}")
    return {
        "channels": channels, "depth": depth, "rate": rate, "frames": frames,
        "table_offset": table_offset, "data_offset": data_offset,
        "data_size": data_size, "format_word": format_word, "blocks": blocks,
    }


def estimate_ncw_decoded_bytes(
    source_path: str | os.PathLike,
    max_output_bytes: int = 4 * 1024 ** 3,
) -> int:
    """Estimate file-backed decoder output size without reading audio blocks."""
    source = Path(source_path)
    with source.open("rb") as stream:
        header = _parse_header(stream, source.stat().st_size, max_output_bytes)
    return header["frames"] * header["channels"] * np.dtype(np.float64).itemsize


def _validate_offset_table(stream: BinaryIO, header) -> None:
    """Validate adjacent offsets in O(1) auxiliary memory."""
    stream.seek(header["table_offset"])
    current = _u32(stream, "first block offset")
    if current != 0:
        raise NcwDecodeError("first block offset must be zero")
    minimum_group_bytes = header["channels"] * (16 + 2 * BLOCK_FRAMES // 8)
    for _ in range(header["blocks"]):
        following = _u32(stream, "block offset or terminal sentinel")
        if following <= current:
            raise NcwDecodeError("block offsets must be strictly increasing")
        if following > header["data_size"]:
            raise NcwDecodeError("block offset exceeds declared audio data size")
        if following - current < minimum_group_bytes:
            raise NcwDecodeError("block group is too short for supported channel framing")
        current = following
    if current != header["data_size"]:
        raise NcwDecodeError("terminal block offset does not match audio data size")


def _unpack_signed(data: bytes, width: int) -> np.ndarray:
    """Unpack 512 signed integers from an LSB-first packed payload."""
    if not 1 <= width <= 32:
        raise NcwDecodeError(f"unsupported packed bit width {width}")
    out = np.empty(BLOCK_FRAMES, dtype=np.int64)
    mask, sign = (1 << width) - 1, 1 << (width - 1)
    acc = available = pos = 0
    for index in range(BLOCK_FRAMES):
        while available < width:
            if pos >= len(data):
                raise NcwDecodeError("packed payload ended before 512 values")
            acc |= data[pos] << available
            pos += 1
            available += 8
        value = acc & mask
        out[index] = value - (1 << width) if value & sign else value
        acc >>= width
        available -= width
    if pos != len(data) or available:
        raise NcwDecodeError("packed block framing is not byte-aligned")
    return out


def _read_subblock_header(stream: BinaryIO):
    raw = _read_exact(stream, 16, "channel block header")
    if raw[:4] != BLOCK_SIGNATURE:
        raise NcwDecodeError("invalid NCW channel block signature")
    base, bits, flags = struct.unpack_from("<ihH", raw, 4)
    if flags & ~0x3:
        raise NcwDecodeError(f"unsupported channel flags 0x{flags:04x}")
    return base, bits, flags


def _decode_subblock(stream: BinaryIO, base: int, bits: int,
                     depth: int, is_float: bool) -> np.ndarray:
    if bits in (0, 1):
        raise NcwDecodeError(f"unsupported or unverified NCW block width {bits}")
    width = abs(bits)
    if width > 32:
        raise NcwDecodeError(f"unsupported NCW block width {bits}")
    if bits > 0:
        packed = _read_exact(stream, BLOCK_FRAMES * width // 8, "delta payload")
        deltas = _unpack_signed(packed, width)
        values = np.empty(BLOCK_FRAMES, dtype=np.int64)
        current = int(base)
        for index, delta in enumerate(deltas):
            values[index] = current
            current = ((current + int(delta) + 2**31) & 0xFFFFFFFF) - 2**31
    else:
        if width != depth or width not in SUPPORTED_DEPTHS:
            raise NcwDecodeError("raw block width must match 16/24/32-bit header depth")
        packed = _read_exact(stream, BLOCK_FRAMES * width // 8, "raw payload")
        values = _unpack_signed(packed, width)
    if is_float:
        if depth != 32 or width != 32:
            raise NcwDecodeError("IEEE float requires 32-bit samples and blocks")
        return values.astype(np.int32).view(np.float32).astype(np.float64)
    lower, upper = -(1 << (depth - 1)), (1 << (depth - 1)) - 1
    if np.any(values < lower) or np.any(values > upper):
        raise NcwDecodeError("decoded PCM sample exceeds declared bit depth")
    return values


def decode_ncw_to_memmap(
    source_path: str | os.PathLike,
    output_path: str | os.PathLike,
    *,
    max_output_bytes: int = 4 * 1024 ** 3,
) -> tuple[np.memmap, NcwInfo]:
    """Decode one 512-frame group at a time to a caller-owned float64 memmap.

    The caller must close mapped._mmap before deleting the output file on Windows.
    Temporary sample memory is independent of the total number of file frames.
    """
    source, target = Path(source_path), Path(output_path)
    if source.resolve() == target.resolve():
        raise NcwDecodeError("input and output paths must differ")
    target.parent.mkdir(parents=True, exist_ok=True)
    mapped = None
    output_created = False
    try:
        with source.open("rb") as stream:
            h = _parse_header(stream, source.stat().st_size, max_output_bytes)
            _validate_offset_table(stream, h)
            # Exclusive creation prevents truncating or later deleting an
            # unrelated caller-owned file when decoding fails.
            descriptor = os.open(
                target, os.O_CREAT | os.O_EXCL | os.O_RDWR, 0o600
            )
            output_created = True
            try:
                os.ftruncate(
                    descriptor,
                    h["frames"] * h["channels"] * np.dtype(np.float64).itemsize,
                )
            finally:
                os.close(descriptor)
            mapped = np.memmap(
                target, dtype=np.float64, mode="r+",
                shape=(h["frames"], h["channels"]),
            )
            detected_float = None
            written = mid_side_count = 0

            for block_index in range(h["blocks"]):
                stream.seek(h["table_offset"] + 4 * block_index)
                group_start_offset = _u32(stream, "current block offset")
                end = _u32(stream, "next block offset")
                group_end = h["data_offset"] + end
                stream.seek(h["data_offset"] + group_start_offset)
                channel_data = []
                is_mid_side = None

                for channel_index in range(h["channels"]):
                    base, bits, flags = _read_subblock_header(stream)
                    block_float = bool(flags & 0x2)
                    if detected_float is None:
                        # Header word 0x20 is not fully understood. Accept only
                        # observed values in the header parser, but use the
                        # per-block flag to determine PCM versus IEEE float.
                        detected_float = block_float
                    elif block_float != detected_float:
                        raise NcwDecodeError("sample format changes between channel blocks")
                    channel_mid_side = bool(flags & 0x1)
                    if is_mid_side is None:
                        is_mid_side = channel_mid_side
                    elif channel_mid_side != is_mid_side:
                        raise NcwDecodeError("mid/side flag changes between channel blocks")
                    channel_data.append(
                        _decode_subblock(stream, base, bits, h["depth"], block_float)
                    )

                if stream.tell() != group_end:
                    raise NcwDecodeError("block group has truncated or unconsumed payload bytes")

                if is_mid_side:
                    if h["channels"] != 2:
                        raise NcwDecodeError("mid/side requires exactly two channels")
                    if detected_float:
                        raise NcwDecodeError("float mid/side has not been validated")
                    if h["depth"] not in (16, 24):
                        raise NcwDecodeError("mid/side is enabled only for validated PCM16/24")
                    mid, side = channel_data
                    left, right = mid + side, mid - side
                    lower, upper = -(1 << (h["depth"] - 1)), (1 << (h["depth"] - 1)) - 1
                    if (np.any(left < lower) or np.any(left > upper)
                            or np.any(right < lower) or np.any(right > upper)):
                        raise NcwDecodeError("mid/side reconstruction exceeds PCM bit depth")
                    channel_data = [left, right]
                    mid_side_count += 1

                count = min(BLOCK_FRAMES, h["frames"] - written)
                block = np.column_stack([c[:count] for c in channel_data])
                if not detected_float:
                    block = block / float(1 << (h["depth"] - 1))
                if not np.isfinite(block).all():
                    raise NcwDecodeError("decoded audio contains non-finite samples")
                mapped[written:written + count, :] = block
                written += count

            if written != h["frames"]:
                raise NcwDecodeError("decoded frame count does not match NCW header")
        mapped.flush()
        return mapped, NcwInfo(
            frames=h["frames"], channels=h["channels"], sample_rate=h["rate"],
            bits_per_sample=h["depth"],
            sample_format="float32" if detected_float else "pcm",
            blocks=h["blocks"], mid_side_blocks=mid_side_count,
        )
    except BaseException:
        if mapped is not None:
            # A failed flush (for example, a full disk) must not prevent
            # closing the mapping and deleting the partial file we created.
            try:
                mapped.flush()
            except Exception:
                pass
            try:
                mapped._mmap.close()
            except Exception:
                pass
        if output_created:
            try:
                target.unlink()
            except OSError:
                pass
        raise
