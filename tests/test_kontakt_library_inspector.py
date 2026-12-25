"""Tests for the read-only Kontakt library inspector."""
from __future__ import annotations

import struct
import tempfile
import unittest
import zlib
from pathlib import Path

from tools.inspect_kontakt_library import (
    inspect_library,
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
            (root / "sample-b.ncw").write_bytes(b"sample placeholder")
            inventory = inventory_library(root)

        self.assertEqual(inventory["files_scanned"], 4)
        self.assertEqual(inventory["extension_counts"][".nkx"], 1)
        self.assertEqual(inventory["extension_counts"][".ncw"], 1)

    def test_combines_nicnt_nki_and_extension_inventory(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            make_nicnt(root / "Example.nicnt")
            make_xml_nki(root / "Piano.nki")
            (root / "C4.ncw").write_bytes(b"not decoded by inspector")
            report = inspect_library(root)

        self.assertEqual(report["summary"]["nicnt_count"], 1)
        self.assertEqual(report["summary"]["nki_count"], 1)
        self.assertEqual(report["summary"]["nki_xml_parsed_count"], 1)
        self.assertEqual(report["summary"]["parsed_zone_count"], 1)
        self.assertEqual(report["inventory"]["kontakt_and_audio_files"][".ncw"], 1)
        self.assertTrue(report["read_only"])
        self.assertFalse(report["sample_audio_uploaded_or_copied"])

    def test_selecting_an_nki_inside_instruments_finds_library_root(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            instruments = root / "Instruments"
            instruments.mkdir()
            nicnt = root / "Example.nicnt"
            make_nicnt(nicnt)
            nki = instruments / "Piano.nki"
            make_xml_nki(nki)
            (root / "Samples").mkdir()
            (root / "Samples" / "C4.ncw").write_bytes(b"placeholder")
            report = inspect_library(nki)

            self.assertTrue(Path(report["source_root"]).samefile(root))
            self.assertEqual(report["summary"]["nicnt_count"], 1)
            self.assertEqual(report["summary"]["nki_count"], 1)
            self.assertEqual(
                report["inventory"]["kontakt_and_audio_files"][".ncw"], 1
            )


if __name__ == "__main__":
    unittest.main()
