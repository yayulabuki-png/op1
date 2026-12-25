#!/usr/bin/env python3
"""Inspect a local Kontakt library without extracting or uploading sample audio.

This is a read-only metadata and inventory probe. It recognizes NICNT ProductHints
XML and the documented zlib/XML NKI variant. Other NKI variants are reported as
opaque native binary metadata; the tool does not attempt to decrypt or bypass
library protection.
"""
from __future__ import annotations

import argparse
import json
import re
import struct
import sys
import zlib
from collections import Counter
from pathlib import Path
from typing import Any
from xml.etree import ElementTree as ET

MAX_METADATA_BYTES = 128 * 1024 * 1024
MAX_XML_BYTES = 16 * 1024 * 1024
KNOWN_LIBRARY_EXTENSIONS = {
    ".nicnt", ".nki", ".nkm", ".nkb", ".nkx", ".nkc", ".nkr",
    ".ncw", ".wav", ".wave", ".aif", ".aiff", ".flac",
}
SAMPLE_EXTENSIONS = {".ncw", ".wav", ".wave", ".aif", ".aiff", ".flac"}
ZLIB_SECOND_BYTES = {0x01, 0x5E, 0x9C, 0xDA}


def _read_file(path: Path, max_bytes: int) -> bytes:
    size = path.stat().st_size
    if size > max_bytes:
        raise ValueError(
            f"{path.name} is {size} bytes; metadata scan limit is {max_bytes}."
        )
    return path.read_bytes()


def _product_hints(data: bytes) -> dict[str, Any] | None:
    """Extract the ProductHints XML block embedded in a NICNT resource file."""
    start = data.find(b"<ProductHints")
    if start < 0:
        return None
    end_tag = b"</ProductHints>"
    end = data.find(end_tag, start)
    if end < 0:
        return None
    end += len(end_tag)
    if end - start > MAX_XML_BYTES:
        return None
    try:
        root = ET.fromstring(data[start:end])
    except ET.ParseError:
        return None
    product = root.find("Product")
    if product is None:
        return None

    def child_text(name: str) -> str | None:
        node = product.find(name)
        if node is None or node.text is None:
            return None
        value = node.text.strip()
        return value or None

    applications = []
    relevance = product.find("Relevance")
    if relevance is not None:
        for app in relevance.findall("Application"):
            applications.append({
                "name": (app.text or "").strip(),
                "min_version": app.get("minVersion"),
                "native_content": app.get("nativeContent"),
            })
    return {
        "spec": root.get("spec"),
        "product_version": product.get("version"),
        "name": child_text("Name"),
        "type": child_text("Type"),
        "company": child_text("Company"),
        "auth_system": child_text("AuthSystem"),
        "snpid": child_text("SNPID"),
        "upid": child_text("UPID"),
        "registration_key": child_text("RegKey"),
        "powered_by": child_text("PoweredBy"),
        "applications": applications,
    }


def inspect_nicnt(path: Path, max_bytes: int = MAX_METADATA_BYTES) -> dict[str, Any]:
    data = _read_file(path, max_bytes)
    product = _product_hints(data)
    header = data[:16]
    return {
        "path": str(path),
        "size_bytes": len(data),
        "header_hex": header.hex(" "),
        "product_hints_found": product is not None,
        "product": product,
        "interpretation": (
            "NICNT product/library metadata was found; this file is not an audio sample."
            if product is not None
            else "No recognizable ProductHints XML block was found."
        ),
    }


def _wide_strings(data: bytes, min_chars: int = 3) -> list[str]:
    """Return printable UTF-16LE strings, preserving order and removing duplicates."""
    found: list[tuple[int, str]] = []
    pattern = rb"(?:[\x20-\x7e]\x00){%d,}" % min_chars
    for parity in (0, 1):
        for match in re.finditer(pattern, data[parity:]):
            offset = parity + match.start()
            try:
                value = match.group().decode("utf-16le")
            except UnicodeDecodeError:
                continue
            found.append((offset, value))
    found.sort()
    seen: set[str] = set()
    result: list[str] = []
    for _, value in found:
        if value not in seen:
            result.append(value)
            seen.add(value)
    return result


def _sample_references_from_xml(root: ET.Element) -> list[dict[str, str]]:
    references: list[dict[str, str]] = []
    for zone in root.findall(".//Zone"):
        values = {
            node.get("name"): node.get("value", "")
            for node in zone.findall(".//V")
            if node.get("name")
        }
        sample = values.get("sampleFile", "").strip()
        if sample:
            references.append({
                "sample_file": sample,
                "extension": Path(sample.replace("\\", "/")).suffix.lower(),
                "root_key": values.get("rootKey", ""),
                "low_key": values.get("lowKey", ""),
                "high_key": values.get("highKey", ""),
                "low_velocity": values.get("lowVelo", ""),
                "high_velocity": values.get("highVelo", ""),
                "loop_mode": values.get("loopMode", ""),
            })
    return references


def _try_nki_xml(data: bytes) -> tuple[int | None, ET.Element | None, str | None]:
    """Try only the documented gzip/zlib XML envelopes; never guess at opaque payloads."""
    if data.startswith(b"\x1f\x8b"):
        try:
            decoder = zlib.decompressobj(16 + zlib.MAX_WBITS)
            decoded = decoder.decompress(data, MAX_XML_BYTES + 1)
            if (
                len(decoded) <= MAX_XML_BYTES
                and not decoder.unconsumed_tail
                and decoder.eof
                and decoded.lstrip().startswith(b"<")
            ):
                return 0, ET.fromstring(decoded), "gzip_xml"
        except (zlib.error, ET.ParseError):
            pass

    for offset in range(min(256, max(0, len(data) - 1))):
        if data[offset] != 0x78 or data[offset + 1] not in ZLIB_SECOND_BYTES:
            continue
        try:
            decoder = zlib.decompressobj()
            decoded = decoder.decompress(data[offset:], MAX_XML_BYTES + 1)
            if len(decoded) > MAX_XML_BYTES or decoder.unconsumed_tail:
                continue
            if not decoder.eof or not decoded.lstrip().startswith(b"<"):
                continue
            root = ET.fromstring(decoded)
            if root.tag == "K2_Container":
                return offset, root, "zlib_xml"
        except (zlib.error, ET.ParseError):
            continue
    return None, None, None


def inspect_nki(path: Path, max_bytes: int = MAX_METADATA_BYTES) -> dict[str, Any]:
    data = _read_file(path, max_bytes)
    size_field = struct.unpack_from("<I", data, 0)[0] if len(data) >= 4 else None
    xml_offset, xml_root, xml_kind = _try_nki_xml(data)

    if xml_root is not None:
        programs = xml_root.findall(".//K2_Program")
        groups = xml_root.findall(".//K2_Group")
        references = _sample_references_from_xml(xml_root)
        return {
            "path": str(path),
            "size_bytes": len(data),
            "format": "nki_k2_container_xml",
            "header_size_field": size_field,
            "header_size_matches_file": size_field == len(data),
            "payload_encoding": xml_kind,
            "payload_offset": xml_offset,
            "program_count": len(programs),
            "group_count": len(groups),
            "zone_count": len(xml_root.findall(".//Zone")),
            "sample_reference_count": len(references),
            "sample_references": references[:500],
            "zone_metadata_status": "parsed",
            "protection_status": "not_determined",
        }

    wide = _wide_strings(data)
    marker_offsets = [m.start() for m in re.finditer(b"DSIN", data)]
    sample_ref_hits = []
    for value in wide:
        extension = Path(value.replace("\\", "/")).suffix.lower()
        if extension in SAMPLE_EXTENSIONS:
            sample_ref_hits.append(value)
    for match in re.finditer(
        rb"(?i)(?:[A-Z0-9_./ -]{1,180}\.(?:ncw|wav|wave|aif|aiff|flac))",
        data,
    ):
        try:
            value = match.group().decode("ascii").strip()
        except UnicodeDecodeError:
            continue
        if value not in sample_ref_hits:
            sample_ref_hits.append(value)

    metadata_terms = (
        "kontakt", "grand piano", "piano/keys", "sample-based",
        "sample instrument", "tone",
        "color", "anatomy", "dynamic", "hammer", "damper", "pedal",
        "native instruments",
    )
    visible_metadata = [
        value for value in wide
        if any(term in value.lower() for term in metadata_terms)
    ][:100]

    return {
        "path": str(path),
        "size_bytes": len(data),
        "format": "kontakt_native_binary_unparsed",
        "header_size_field": size_field,
        "header_size_matches_file": size_field == len(data),
        "payload_encoding": "unrecognized",
        "zlib_signature_in_first_256_bytes": any(
            data[i] == 0x78 and data[i + 1] in ZLIB_SECOND_BYTES
            for i in range(min(256, max(0, len(data) - 1)))
        ),
        "dsin_marker_count": len(marker_offsets),
        "dsin_marker_offsets": marker_offsets[:64],
        "visible_metadata_strings": visible_metadata,
        "sample_reference_count": len(sample_ref_hits),
        "sample_references": sample_ref_hits[:500],
        "zone_metadata_status": "not_extracted_from_this_binary_variant",
        # Opaque bytes alone do not prove encryption or protection.
        "protection_status": "not_determined",
        "interpretation": (
            (
                "Some readable instrument labels are present, but this file does not "
                "expose the recognized K2_Container XML payload. No decryption or "
                "protection bypass was attempted; zone/sample mapping remains unverified."
            )
            if visible_metadata
            else (
                "This file does not expose the recognized K2_Container XML payload. "
                "No decryption or protection bypass was attempted; zone/sample mapping "
                "remains unverified."
            )
        ),
    }


def inventory_library(root: Path, max_files: int = 1_000_000) -> dict[str, Any]:
    counts: Counter[str] = Counter()
    total = 0
    truncated = False
    errors = 0
    for path in root.rglob("*"):
        try:
            if path.is_symlink() or not path.is_file():
                continue
            total += 1
            if total > max_files:
                truncated = True
                total -= 1
                break
            extension = path.suffix.lower() or "[no extension]"
            counts[extension] += 1
        except OSError:
            errors += 1
    return {
        "root": str(root),
        "files_scanned": total,
        "truncated": truncated,
        "filesystem_errors": errors,
        "extension_counts": dict(sorted(counts.items())),
        "kontakt_and_audio_files": {
            extension: count
            for extension, count in sorted(counts.items())
            if extension in KNOWN_LIBRARY_EXTENSIONS
        },
    }


def inspect_library(
    path: Path,
    include_inventory: bool = True,
    max_instrument_files: int = 500,
    max_bytes: int = MAX_METADATA_BYTES,
) -> dict[str, Any]:
    path = path.expanduser().resolve()
    if not path.exists():
        raise FileNotFoundError(path)

    if path.is_dir():
        root = path
        nicnt_files = sorted(root.rglob("*.nicnt"))
        nki_files = sorted(root.rglob("*.nki"))
    elif path.suffix.lower() == ".nicnt":
        root = path.parent
        nicnt_files = [path]
        nki_files = sorted(root.rglob("*.nki"))
    elif path.suffix.lower() == ".nki":
        root = path.parent
        # NKI files commonly live in an Instruments subfolder. Walk upward to
        # the nearest directory containing the library's NICNT registration file.
        for ancestor in (path.parent, *path.parents):
            try:
                if any(
                    child.is_file() and child.suffix.lower() == ".nicnt"
                    for child in ancestor.iterdir()
                ):
                    root = ancestor
                    break
            except OSError:
                continue
        nicnt_files = sorted(root.rglob("*.nicnt"))
        nki_files = sorted(root.rglob("*.nki"))
        if path not in nki_files:
            nki_files.insert(0, path)
    else:
        raise ValueError("Choose a .nicnt file, .nki file, or library folder.")

    nicnt_files = nicnt_files[:max_instrument_files]
    nki_files = nki_files[:max_instrument_files]
    report: dict[str, Any] = {
        "schema_version": 1,
        "report_type": "kontakt_local_library_inspection",
        "read_only": True,
        "sample_audio_uploaded_or_copied": False,
        "source_root": str(root),
        "nicnt_files": [],
        "nki_files": [],
    }

    for candidate in nicnt_files:
        try:
            report["nicnt_files"].append(inspect_nicnt(candidate, max_bytes))
        except (OSError, ValueError) as exc:
            report["nicnt_files"].append({"path": str(candidate), "error": str(exc)})

    for candidate in nki_files:
        try:
            report["nki_files"].append(inspect_nki(candidate, max_bytes))
        except (OSError, ValueError) as exc:
            report["nki_files"].append({"path": str(candidate), "error": str(exc)})

    if include_inventory:
        report["inventory"] = inventory_library(root)

    parsed_zones = sum(item.get("zone_count", 0) for item in report["nki_files"])
    sample_refs = sum(item.get("sample_reference_count", 0) for item in report["nki_files"])
    report["summary"] = {
        "nicnt_count": len(report["nicnt_files"]),
        "nki_count": len(report["nki_files"]),
        "nki_xml_parsed_count": sum(
            item.get("format") == "nki_k2_container_xml"
            for item in report["nki_files"]
        ),
        "parsed_zone_count": parsed_zones,
        "sample_reference_count": sample_refs,
    }
    if parsed_zones and sample_refs:
        recommendation = (
            "NKI sample mapping is directly readable. Resolve the referenced local audio "
            "files, then pass supported PCM/NCW sources to the measurement pipeline."
        )
    elif report["nki_files"]:
        recommendation = (
            "This scan did not recover a complete zone/sample map from the NKI files. "
            "Keep them as metadata-only inputs until another documented, non-protected "
            "container variant can be supported."
        )
    else:
        recommendation = (
            "No NKI instrument files were found. Locate the Instruments folder or "
            "select an individual .nki file."
        )
    report["recommendation"] = recommendation
    return report


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Read-only local inventory and metadata inspection for Kontakt libraries."
    )
    parser.add_argument("path", type=Path, help="NICNT, NKI, or library folder")
    parser.add_argument("--json-out", type=Path, help="Optional local JSON report path")
    parser.add_argument("--no-inventory", action="store_true",
                        help="Skip the recursive extension-only folder inventory")
    parser.add_argument("--max-instrument-files", type=int, default=500)
    parser.add_argument("--max-file-mib", type=int, default=128)
    args = parser.parse_args(argv)

    if args.max_instrument_files < 1:
        parser.error("--max-instrument-files must be positive")
    if args.max_file_mib < 1:
        parser.error("--max-file-mib must be positive")

    try:
        report = inspect_library(
            args.path,
            include_inventory=not args.no_inventory,
            max_instrument_files=args.max_instrument_files,
            max_bytes=args.max_file_mib * 1024 * 1024,
        )
    except (OSError, ValueError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2

    rendered = json.dumps(report, ensure_ascii=False, indent=2)
    if args.json_out:
        args.json_out.parent.mkdir(parents=True, exist_ok=True)
        args.json_out.write_text(rendered + "\n", encoding="utf-8")
    print(rendered)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
