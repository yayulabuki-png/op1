"""Tests for the read-only Kontakt library inspector."""
from __future__ import annotations

import struct
import tempfile
import unittest
import zlib
from pathlib import Path

from tools.inspect_kontakt_library import (
    inspect_library,
    inspect_ncw_header,
    inspect_nicnt,
    inspect_nki,
    inventory_library,
)


def make_nicnt(path: Path) -> None:
    xml = b"""<?xml version="1.0" encoding="UTF-8"?>
<ProductHints spec="1.0.16">
  <Product version="2">
    <UPID>12345678-1234-1234-1234-123456789012</UPID>
    <Name>Example Grand</Name>
    <Type>Content</Type>
    <Company>Example Audio</Company>
    <AuthSystem>RAS2</AuthSystem>
    <SNPID>ABC</SNPID>
    <RegKey>Example Grand</RegKey>
    <PoweredBy>Kontakt</PoweredBy>
    <Relevance><Application minVersion="5.0.0.0">kontakt</Application></Relevance>
  </Product>
</ProductHints>"""
    path.write_bytes(b"/\\\\ NI FC MTD  /\\\\\\0" + bytes(224) + xml)


def make_xml_nki(path: Path) -> None:
    xml = b"""<?xml version="1.0"?>
<K2_Container index="0" type="single_program" version="0.50">
  <Programs>
    <K2_Program index="0" name="Piano">
      <Groups>
        <K2_Group index="0" name="Main">
          <Zones>
            <Zone>
              <V name="rootKey" value="60"/>
              <V name="lowKey" value="59"/>
              <V name="highKey" value="61"/>
              <V name="lowVelo" value="1"/>
              <V name="highVelo" value="127"/>
              <V name="sampleFile" value="Samples/C4.ncw"/>
              <V name="loopMode" value="1"/>
            </Zone>
          </Zones>
        </K2_Group>
      </Groups>
    </K2_Program>
  </Programs>
</K2_Container>"""
    payload = zlib.compress(xml)
    data = bytearray(170 + len(payload))
    struct.pack_into("<I", data, 0, len(data))
    data[170:] = payload
    path.write_bytes(data)


def make_opaque_native_nki(path: Path) -> None:
    metadata = "Sample Instrument\0Grand Piano\0Tone\0Color\0Hammer\0".encode("utf-16le")
    data = bytearray(64)
    data[16:20] = b"DSIN"
    data.extend(metadata)
    data.extend(bytes(range(1, 65)))
    struct.pack_into("<I", data, 0, len(data))
    path.write_bytes(data)


def make_ncw(
    path: Path,
    channels: int = 2,
    bits_per_sample: int = 24,
    sample_rate: int = 48000,
    frames: int = 513,
) -> None:
    block_count = (frames + 511) // 512
    blocks_offset = 120
    data_offset = blocks_offset + (block_count + 1) * 4
    block_group_bytes = channels * 80
    offsets = [index * block_group_bytes for index in range(block_count)]
    data_size = block_count * block_group_bytes

    header = bytearray(120)
    header[:8] = bytes.fromhex("01 A8 9E D6 31 01 00 00")
    struct.pack_into(
        "<HHIIIII",
        header,
        8,
        channels,
        bits_per_sample,
        sample_rate,
        frames,
        blocks_offset,
        data_offset,
        data_size,
    )
    struct.pack_into("<I", header, 32, 0)

    table = b"".join(struct.pack("<I", value) for value in offsets + [data_size])
    path.write_bytes(bytes(header) + table + bytes(data_size))


class NcwHeaderInspectionTests(unittest.TestCase):
    def test_reads_header_and_offset_table_without_reading_audio_payload(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "C4.ncw"
            make_ncw(path)
            result = inspect_ncw_header(path)

        self.assertEqual(result["status"], "header_and_block_table_valid")
        self.assertEqual(result["channels"], 2)
        self.assertEqual(result["bits_per_sample"], 24)
        self.assertEqual(result["sample_rate_hz"], 48000)
        self.assertEqual(result["frames_per_channel"], 513)
        self.assertEqual(result["block_count"], 2)
        self.assertEqual(result["audio_payload_bytes"], 320)
        self.assertEqual(result["metadata_bytes_read"], 132)
        self.assertFalse(result["audio_payload_read"])
        self.assertFalse(result["measurement_ready"])

    def test_rejects_unknown_signature_without_reading_payload(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "unknown.ncw"
            make_ncw(path)
            with path.open("r+b") as stream:
                stream.write(b"NOT-NCW!")
            with self.assertRaisesRegex(ValueError, "signature"):
                inspect_ncw_header(path)

    def test_rejects_inconsistent_terminal_offset(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "bad-table.ncw"
            make_ncw(path)
            with path.open("r+b") as stream:
                stream.seek(120 + 2 * 4)
                stream.write(struct.pack("<I", 1))
            with self.assertRaisesRegex(ValueError, "terminal block offset"):
                inspect_ncw_header(path)

    def test_rejects_non_monotonic_block_offsets(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "non-monotonic.ncw"
            make_ncw(path, frames=1025)
            with path.open("r+b") as stream:
                stream.seek(120 + 2 * 4)
                stream.write(struct.pack("<I", 0))
            with self.assertRaisesRegex(ValueError, "minimum channel framing"):
                inspect_ncw_header(path)

    def test_rejects_offset_tables_above_the_configured_limit_before_reading(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "oversized-table.ncw"
            block_count = 17
            frame_count = block_count * 512
            header = bytearray(120)
            header[:8] = bytes.fromhex("01 A8 9E D6 31 01 00 00")
            data_offset = 120 + (block_count + 1) * 4
            struct.pack_into(
                "<HHIIIII",
                header,
                8,
                2,
                24,
                48000,
                frame_count,
                120,
                data_offset,
                0,
            )
            path.write_bytes(bytes(header) + bytes(data_offset - 120))
            with self.assertRaisesRegex(ValueError, "inspection limit"):
                inspect_ncw_header(path, max_table_bytes=64)



class NicntInspectionTests(unittest.TestCase):
    def test_reads_product_hints_without_treating_file_as_audio(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "Example.nicnt"
            make_nicnt(path)
            result = inspect_nicnt(path)

        self.assertTrue(result["product_hints_found"])
        self.assertEqual(result["product"]["name"], "Example Grand")
        self.assertEqual(result["product"]["company"], "Example Audio")
        self.assertEqual(result["product"]["auth_system"], "RAS2")
        self.assertEqual(result["product"]["snpid"], "ABC")
        self.assertIn("not an audio sample", result["interpretation"])


class NkiInspectionTests(unittest.TestCase):
    def test_parses_documented_zlib_k2_container_and_zone_reference(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "Piano.nki"
            make_xml_nki(path)
            result = inspect_nki(path)

        self.assertEqual(result["format"], "nki_k2_container_xml")
        self.assertEqual(result["payload_encoding"], "zlib_xml")
        self.assertEqual(result["program_count"], 1)
        self.assertEqual(result["group_count"], 1)
        self.assertEqual(result["zone_count"], 1)
        self.assertEqual(result["sample_reference_count"], 1)
        reference = result["sample_references"][0]
        self.assertEqual(reference["sample_file"], "Samples/C4.ncw")
        self.assertEqual(reference["extension"], ".ncw")
        self.assertEqual(reference["root_key"], "60")
        self.assertEqual(result["protection_status"], "not_determined")

    def test_reports_opaque_native_binary_without_claiming_it_is_encrypted(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "Native.nki"
            make_opaque_native_nki(path)
            result = inspect_nki(path)

        self.assertEqual(result["format"], "kontakt_native_binary_unparsed")
        self.assertEqual(result["dsin_marker_count"], 1)
        self.assertIn("Sample Instrument", result["visible_metadata_strings"])
        self.assertIn("Grand Piano", result["visible_metadata_strings"])
        self.assertEqual(result["sample_reference_count"], 0)
        self.assertEqual(result["protection_status"], "not_determined")
        self.assertEqual(
            result["zone_metadata_status"],
            "not_extracted_from_this_binary_variant",
        )

    def test_rejects_files_larger_than_metadata_scan_limit(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "large.nki"
            path.write_bytes(b"x" * 32)
            with self.assertRaisesRegex(ValueError, "scan limit"):
                inspect_nki(path, max_bytes=16)


class LibraryInventoryTests(unittest.TestCase):
    def test_counts_extensions_without_reading_sample_contents(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "Library.nicnt").write_bytes(b"metadata")
            (root / "Piano.nki").write_bytes(b"metadata")
            (root / "sample-a.nkx").write_bytes(b"sample container placeholder")
            make_ncw(root / "sample-b.ncw")
            inventory = inventory_library(root)

        self.assertEqual(inventory["files_scanned"], 4)
        self.assertEqual(inventory["extension_counts"][".nkx"], 1)
        self.assertEqual(inventory["extension_counts"][".ncw"], 1)

    def test_combines_nicnt_nki_and_extension_inventory(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            make_nicnt(root / "Example.NICNT")
            make_xml_nki(root / "Piano.nki")
            make_ncw(root / "C4.ncw")
            report = inspect_library(root)

        self.assertEqual(report["summary"]["nicnt_count"], 1)
        self.assertEqual(report["summary"]["nki_count"], 1)
        self.assertEqual(report["summary"]["nki_xml_parsed_count"], 1)
        self.assertEqual(report["summary"]["parsed_zone_count"], 1)
        self.assertEqual(report["inventory"]["kontakt_and_audio_files"][".ncw"], 1)
        ncw_scan = report["inventory"]["ncw_header_inspection"]
        self.assertEqual(ncw_scan["files_inspected"], 1)
        self.assertEqual(ncw_scan["files"][0]["status"], "header_and_block_table_valid")
        self.assertFalse(ncw_scan["audio_payloads_read"])
        self.assertFalse(report["ncw_sample_payload_read_or_copied"])
        self.assertIn("direct NCW decoding", report["recommendation"])
        self.assertTrue(report["read_only"])
        self.assertFalse(report["sample_audio_uploaded_or_copied"])

    def test_selecting_an_nki_inside_instruments_finds_library_root(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            instruments = root / "Instruments"
            instruments.mkdir()
            nicnt = root / "Example.nicnt"
            make_nicnt(nicnt)
            nki = instruments / "Piano.NKI"
            make_xml_nki(nki)
            (root / "Samples").mkdir()
            make_ncw(root / "Samples" / "C4.ncw")
            report = inspect_library(nki)

            self.assertTrue(Path(report["source_root"]).samefile(root))
            self.assertEqual(report["summary"]["nicnt_count"], 1)
            self.assertEqual(report["summary"]["nki_count"], 1)
            self.assertEqual(
                report["inventory"]["kontakt_and_audio_files"][".ncw"], 1
            )


if __name__ == "__main__":
    unittest.main()
