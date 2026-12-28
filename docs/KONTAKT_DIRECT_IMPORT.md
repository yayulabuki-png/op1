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
metadata and bounded NKI metadata. For up to 1,000 .ncw files by default, it
also validates the 120-byte NCW header and block-offset table to report channels,
bit depth, sample rate and frame count. It does not read any NCW sample block or
audio payload. The recursive inventory otherwise reads file names, extensions
and file metadata only. No audio is copied, converted, uploaded, or modified.
Use --max-ncw-files N to change the header-inspection limit. The JSON report is
written only when --json-out is supplied.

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

## Direct sample decoding status

### Standalone NCW audio (Phase 2 — implemented)

The shipped native C++ measurement worker includes a bounded, block-at-a-time
NCW reader in `src/measurement/AudioFile.cpp`. It does not require the Rust
`ncw` crate, a global Cargo installation, or an intermediate multi-gigabyte
WAV file.

The reader accepts the validated standalone-file subset:

- Mono or stereo, 16/24/32-bit integer PCM, and 32-bit IEEE float.
- Raw blocks and integer delta-coded blocks with packed widths from 2 through
  32 bits; floating-point delta blocks are deliberately rejected.
- Validated mid/side channel blocks, decoded to the reader's normal channel
  stream.
- A fixed 120-byte header followed immediately by the block-offset table,
  with known file/block signatures, monotonic in-range offsets, exact terminal
  offset, valid sample metadata and complete block framing.
- Random block access through a bounded one-block decode cache. The reader
  rejects files whose declared decoded float64 sample matrix would exceed its
  4 GiB safety ceiling.

The native C++ audio-reader tests cover block-boundary frame counts, uneven
stream reads, random seeks, recovery after a failed block read, malformed and
truncated offset tables, stereo PCM24/PCM32 and float32, mid/side reconstruction,
and every integer delta width from 2 through 32 bits. These synthetic fixtures
validate the implemented format subset; they are not a claim of compatibility
with every NCW producer or Kontakt version.

NCW input is currently available through the ordinary standalone-file/folder
measurement path. It is not yet accepted by the JSON manifest event/microphone
workflow or the KSP NKA zone-map audio transform. An NKA map that references an
NCW source still requires a unique, authorized same-basename WAV/AIFF export
for the zone-map workflow. Direct NCW file reading does not parse or index an
NKX monolith.

### NKX containers and protected resources (Phase 3 — not implemented)

A standalone NCW decoder cannot locate NCW payloads stored inside an NKX
container. A separate, independently documented NKX index reader would be
required before any such payload could be passed to the audio reader. No
product-specific registry lookup, key extraction, authentication bypass, or
decryption of protected content will be implemented. Unknown or protected
resources must remain explicitly unsupported.

## Implementation phases

### Phase 1 — completed in this branch

- Read-only NICNT ProductHints parser.
- NKI K2_Container XML probe with bounded zlib/gzip decompression.
- Conservative metadata probe for other NKI binary variants.
- Recursive library inventory with bounded NCW header and block-table inspection
  (no NCW sample payload reads).
- JSON report suitable for support diagnostics.
- Synthetic fixtures for NICNT metadata, XML NKI zones, opaque NKI metadata,
  and large-file guard behavior.

### Phase 2 — complete for standalone NCW files

- Pinned Rust dependency integration was not needed: the shipped native C++
  audio reader contains the bounded NCW block decoder.
- Standalone mono/stereo NCW reading is wired into the normal native folder
  measurement input path.
- Header/table validation, packed PCM decoding, float32 handling, mid/side
  reconstruction, frame-count checks, seeking and decode-error recovery have
  synthetic regression coverage.
- Unsupported variants fail closed. The documented NCW subset does not imply
  NKX indexing, NKI/NKM/NKB parsing, JSON-manifest NCW support, or complete
  compatibility with all real-world NCW files.

### Phase 3 — NKX Monolith reader (not started)

- Establish an independently documented, non-protected NKX index/container
  layout before implementing a reader.
- Resolve sample references only when the mapping and payload are documented
  and readable without bypassing access controls.
- Add bounded random-access reads, index bounds checks, duplicate/overlap
  detection and malformed-index tests.
- If a format variant cannot be parsed or is protected, report it as
  unsupported. Do not infer undocumented keys or decode protected payloads.

### Phase 4 — Measurement integration

The existing partial workflow is not a direct Kontakt-library importer:

- Standalone and VST3 can use the native worker with a KSP-exported NKA zone
  map and separately supplied, authorized sample audio.
- Ordinary folder measurement can read the validated standalone NCW subset.
- An NKA zone entry that refers to NCW still needs an authorized same-basename
  WAV/AIFF export; the NKA/SFZ transform path does not consume NCW blocks
  directly.
- The optional `.kontaktbank` output stores PCM zone data. It does not provide
  a compressed-source bank or avoid PCM expansion for large libraries.

Remaining work for a dedicated direct-import experience:

- Add an explicit Import Kontakt Library action for the Standalone/VST3 editors
  that operates only on readable, authorized local resources.
- Preview programs, groups, zones, key/velocity coverage, sample counts,
  unsupported resources and unresolved references before measurement.
- Connect documented NKX entries only after Phase 3 is independently validated.
- Keep analysis local and bounded; report storage estimates before creating
  large PCM companion banks, and require an explicit user choice where needed.
- Preserve source provenance, hashes, incomplete-coverage warnings and
  unsupported Kontakt behavior in the acoustic sidecar.

## Completion criteria

Direct import is complete for a library only when every required zone resolves
to a readable authorized audio stream, all required sample frames can be
decoded, the key/velocity mapping is validated, and measurement produces
reproducible reports. A successful NICNT scan or NKI metadata scan alone is not
evidence that the library's audio is readable or that all zones were measured.
