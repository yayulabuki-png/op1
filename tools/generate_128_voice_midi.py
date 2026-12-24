#!/usr/bin/env python3
"""Generate a deterministic Standard MIDI File with 128 simultaneous piano notes.

The fixture uses eight distinct pitches on each of the sixteen MIDI channels.
All note-ons occur at tick zero and matching note-offs occur after the requested
number of 4/4 bars. No external MIDI package is required.
"""

from __future__ import annotations

import argparse
import struct
from pathlib import Path

TICKS_PER_QUARTER = 480
CHANNEL_COUNT = 16
NOTES_PER_CHANNEL = 8
FIRST_NOTE = 36
DEFAULT_VELOCITY = 92


def encode_variable_length(value: int) -> bytes:
    """Encode a non-negative MIDI variable-length quantity."""
    if not 0 <= value <= 0x0FFFFFFF:
        raise ValueError("MIDI delta time must be between 0 and 0x0FFFFFFF")

    buffer = value & 0x7F
    value >>= 7
    while value:
        buffer <<= 8
        buffer |= (value & 0x7F) | 0x80
        value >>= 7

    encoded = bytearray()
    while True:
        encoded.append(buffer & 0xFF)
        if buffer & 0x80:
            buffer >>= 8
        else:
            break
    return bytes(encoded)


def _meta_event(meta_type: int, payload: bytes) -> bytes:
    return (
        encode_variable_length(0)
        + bytes((0xFF, meta_type))
        + encode_variable_length(len(payload))
        + payload
    )


def build_midi(duration_bars: int = 4, velocity: int = DEFAULT_VELOCITY) -> bytes:
    """Return a format-0 MIDI file with exactly 128 overlapping note pairs."""
    if duration_bars < 1:
        raise ValueError("duration_bars must be at least 1")
    if not 1 <= velocity <= 127:
        raise ValueError("velocity must be between 1 and 127")

    track = bytearray()
    track.extend(_meta_event(0x03, b"Fmvst Piano - 128 simultaneous notes"))
    # 120 BPM (500,000 microseconds per quarter note).
    track.extend(_meta_event(0x51, bytes((0x07, 0xA1, 0x20))))
    # 4/4 time signature, MIDI clocks = 24, 32nd notes per quarter = 8.
    track.extend(_meta_event(0x58, bytes((4, 2, 24, 8))))

    # Eight pitches per channel creates 16 * 8 = 128 distinct channel/pitch
    # pairs, all accepted by the instrument's MIDI 21-108 note range.
    notes = [
        (channel, note)
        for channel in range(CHANNEL_COUNT)
        for note in range(FIRST_NOTE, FIRST_NOTE + NOTES_PER_CHANNEL)
    ]
    for channel, note in notes:
        track.extend(encode_variable_length(0))
        track.extend(bytes((0x90 | channel, note, velocity)))

    hold_ticks = duration_bars * 4 * TICKS_PER_QUARTER
    for index, (channel, note) in enumerate(notes):
        track.extend(encode_variable_length(hold_ticks if index == 0 else 0))
        track.extend(bytes((0x80 | channel, note, 0)))

    track.extend(encode_variable_length(0) + b"\xFF\x2F\x00")

    header = b"MThd" + struct.pack(">IHHH", 6, 0, 1, TICKS_PER_QUARTER)
    return header + b"MTrk" + struct.pack(">I", len(track)) + track


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--output",
        type=Path,
        default=Path("128-voice-stress.mid"),
        help="output MIDI file (default: 128-voice-stress.mid)",
    )
    parser.add_argument(
        "--duration-bars",
        type=int,
        default=4,
        help="number of 4/4 bars to hold all 128 notes (default: 4)",
    )
    parser.add_argument(
        "--velocity",
        type=int,
        default=DEFAULT_VELOCITY,
        help="MIDI velocity 1-127 (default: 92)",
    )
    args = parser.parse_args()

    midi = build_midi(args.duration_bars, args.velocity)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_bytes(midi)
    duration_seconds = args.duration_bars * 2.0  # 4/4 at 120 BPM
    print(
        f"Wrote {args.output}: 128 simultaneous notes, "
        f"{args.duration_bars} bars ({duration_seconds:g} seconds at 120 BPM), "
        f"velocity {args.velocity}."
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
