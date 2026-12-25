# Direct Kontakt library inspection and import roadmap

## Goal

Inspect a Kontakt library directly from its installed local folder, without asking
the user to upload multi-gigabyte sample folders or manually export every audio
file. The first milestone is intentionally read-only: it identifies the library,
records the local file inventory, and determines whether an instrument exposes a
documented, parseable zone/sample map.

Run the scanner from the repository root:

~~~powershell
py -3 tools/inspect_kontakt_library.py "D:\Libraries\The Instrument" --json-out .\kontakt-library-report.json
~~~

You may also pass an individual .nicnt or .nki file. The scanner reads NICNT
metadata and bounded NKI metadata only. The recursive folder inventory reads
file names, extensions and file metadata; it does not read sample contents.
No audio is copied, converted, uploaded, or modified. The JSON report is written
only when --json-out is supplied.

## What the scanner recognizes

### NICNT

The scanner finds and parses the embedded ProductHints XML when present. It
reports product name, company, application compatibility, product identifiers,
and the declared authentication-system label. NICNT is a library registration
and identification resource, not an audio source. An AuthSystem value such as
RAS2 is reported as metadata only; it is not treated as proof that every sample
file is encrypted.

### NKI

Two cases are distinguished:

1. Some converter-produced NKI files expose a zlib- or gzip-compressed
   K2_Container XML payload. For that documented variant, the scanner reads
   programs, groups, zones, root/key/velocity ranges, loop mode and sample-file
   references. Decompression is bounded and the XML is parsed as data, not
   executed.
2. Other Kontakt NKI variants use a different native binary representation.
   The scanner reports the file header size field, visible UTF-16 metadata,
   and selected binary marker offsets. It does not claim to understand unknown
   chunks, infer an encryption state from opaque bytes, or attempt decryption.
   Zone/sample mapping remains explicitly unverified.

The NKI format is proprietary and varies between Kontakt versions and producers.
A public format note documents the K2_Container/zlib variant, but it should not
be assumed to describe every commercial NKI:
https://github.com/JefroB/Multisample-format-docs/blob/main/nki.md

## Direct sample decoding strategy

NKI zone/sample mapping and sample-audio decoding are separate problems:

- **Standalone NCW audio:** the public monomadic/ncw Rust project provides an
  NCW reader for mono/stereo PCM16/PCM24 and 32-bit float, including documented
  mid/side blocks. It is a promising decoder dependency for authorized NCW
  files that are already accessible as individual files:
  https://github.com/monomadic/ncw
- **NKX Monolith:** NKX is a container holding Kontakt resources; an NCW decoder
  does not index or unpack NKX. A separate NKX container/index reader is needed
  before its contained sample payloads can be supplied to the NCW decoder.
- **Protected content:** files that require Native Instruments licensing or
  protected access must remain inaccessible to this direct reader. The project
  will not implement key extraction, authentication bypass, or decryption of
  copy-protected commercial libraries. When a source cannot be read through a
  documented, authorized path, the report must state that clearly rather than
  producing guessed or corrupted audio.

An older public NKX extractor exists, but its README says it is hard-coded to
look up registry keys for one instrument. It is GPL-3.0, so it is not an
appropriate drop-in dependency for this project:
https://github.com/maxton/nkxtract

## Implementation phases

### Phase 1 — completed in this branch

- Read-only NICNT ProductHints parser.
- NKI K2_Container XML probe with bounded zlib/gzip decompression.
- Conservative metadata probe for other NKI binary variants.
- Recursive extension-only library inventory.
- JSON report suitable for support diagnostics.
- Synthetic fixtures for NICNT metadata, XML NKI zones, opaque NKI metadata,
  and large-file guard behavior.

### Phase 2 — standalone NCW decoder integration

- Review the NCW crate API, license, format notes, and validation gaps.
- Package a pinned, audited decoder build as a local helper or native library;
  do not rely on a global cargo install in the end-user workflow.
- Stream decoded PCM blocks into the existing measurement reader/cache instead
  of writing multi-gigabyte intermediate WAV files.
- Validate channel count, sample rate, bit depth, frame count, truncation and
  decode errors before admitting a source to measurement.
- Add redistribution-compatible synthetic/redistributable fixtures. No
  commercial library samples or user sample payloads go into this repository.

### Phase 3 — NKX Monolith reader

- Determine the public, non-protected NKX index/container layout independently
  of any product-specific registry keys.
- Resolve NKI sample references to NKX entries only when a documented mapping
  exists and the payload is readable without bypassing access controls.
- Expose a random-access PCM stream interface to the measurement engine.
- Add bounds checks, duplicate/overlap detection, malformed-index tests and
  extraction-free random-access tests.
- If a format variant cannot be parsed or is protected, mark it unsupported.

### Phase 4 — Measurement integration

- Add Import Kontakt Library to the Standalone and VST3 Measurement menus.
- Show a preview of discovered programs, groups, zones, velocity/key coverage,
  sample counts, unsupported resources and missing references before measuring.
- Run analysis locally using bounded memory and a streaming decode cache.
- Generate the existing .fmpreset and optional .kontaktbank outputs.
- Keep source samples at their original location; never rewrite the library.
- Preserve full provenance, source hashes, incomplete-coverage warnings and
  unsupported Kontakt behavior in the acoustic sidecar.

## Completion criteria

Direct import is complete for a library only when every required zone resolves
to a readable authorized audio stream, all required sample frames can be
decoded, the key/velocity mapping is validated, and measurement produces
reproducible reports. A successful NICNT scan or NKI metadata scan alone is not
evidence that the library's audio is readable or that all zones were measured.
