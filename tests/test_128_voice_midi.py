import struct
import unittest

from tools.generate_128_voice_midi import build_midi, encode_variable_length


def decode_vlq(data, offset):
    value = 0
    while True:
        byte = data[offset]
        offset += 1
        value = (value << 7) | (byte & 0x7F)
        if not byte & 0x80:
            return value, offset


def decode_track_events(midi):
    if midi[:4] != b"MThd":
        raise AssertionError("missing MIDI header")
    header_length, fmt, track_count, division = struct.unpack(">IHHH", midi[4:14])
    if header_length != 6 or fmt != 0 or track_count != 1:
        raise AssertionError("unexpected MIDI header")
    if midi[14:18] != b"MTrk":
        raise AssertionError("missing track chunk")
    track_length = struct.unpack(">I", midi[18:22])[0]
    track = midi[22:22 + track_length]
    if len(track) != track_length:
        raise AssertionError("truncated track")

    offset = 0
    absolute_tick = 0
    events = []
    while offset < len(track):
        delta, offset = decode_vlq(track, offset)
        absolute_tick += delta
        status = track[offset]
        offset += 1
        if status == 0xFF:
            meta_type = track[offset]
            offset += 1
            length, offset = decode_vlq(track, offset)
            payload = track[offset:offset + length]
            offset += length
            events.append((absolute_tick, "meta", meta_type, payload))
        elif status & 0xF0 in (0x80, 0x90):
            note = track[offset]
            velocity = track[offset + 1]
            offset += 2
            events.append((absolute_tick, status & 0xF0, status & 0x0F, note, velocity))
        else:
            raise AssertionError(f"unexpected MIDI status 0x{status:02x}")
    return division, events


class MidiFixtureTests(unittest.TestCase):
    def test_variable_length_quantity_boundaries(self):
        self.assertEqual(encode_variable_length(0), b"\x00")
        self.assertEqual(encode_variable_length(127), b"\x7f")
        self.assertEqual(encode_variable_length(128), b"\x81\x00")
        self.assertEqual(encode_variable_length(1920), b"\x8f\x00")

    def test_contains_128_simultaneous_notes_and_matching_note_offs(self):
        division, events = decode_track_events(build_midi(duration_bars=4))
        self.assertEqual(division, 480)
        note_ons = [event for event in events if isinstance(event[1], int) and event[1] == 0x90]
        note_offs = [event for event in events if isinstance(event[1], int) and event[1] == 0x80]

        self.assertEqual(len(note_ons), 128)
        self.assertEqual(len(note_offs), 128)
        self.assertEqual({event[0] for event in note_ons}, {0})
        self.assertEqual({event[0] for event in note_offs}, {4 * 4 * 480})

        on_pairs = {(event[2], event[3]) for event in note_ons}
        off_pairs = {(event[2], event[3]) for event in note_offs}
        self.assertEqual(on_pairs, off_pairs)
        self.assertEqual(len(on_pairs), 128)
        self.assertEqual({channel for channel, _ in on_pairs}, set(range(16)))
        self.assertEqual({note for _, note in on_pairs}, set(range(36, 44)))
        self.assertTrue(all(event[4] == 92 for event in note_ons))

    def test_duration_and_velocity_are_configurable(self):
        division, events = decode_track_events(build_midi(duration_bars=300, velocity=100))
        note_offs = [event for event in events if isinstance(event[1], int) and event[1] == 0x80]
        self.assertEqual(len(note_offs), 128)
        self.assertEqual({event[0] for event in note_offs}, {300 * 4 * division})

    def test_rejects_invalid_options(self):
        with self.assertRaises(ValueError):
            build_midi(duration_bars=0)
        with self.assertRaises(ValueError):
            build_midi(velocity=0)
        with self.assertRaises(ValueError):
            build_midi(velocity=128)


if __name__ == "__main__":
    unittest.main()
