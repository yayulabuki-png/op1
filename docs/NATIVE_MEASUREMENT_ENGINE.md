# Native C++ Measurement Engine Migration

This document defines the migration from the current Python measurement worker to a native C++ implementation shared by the Windows Standalone and VST3 hosts.

Tracking issue: #69

## Why this must be a full migration

The current Python dependency is not limited to the failed `soundfile` import:

| Area | Current dependency | Native target |
|---|---|---|
| Standalone measurement | `standalone/windows_app.cpp` launches `measurement_engine/cli.py` through `python.exe` or `py.exe` | Call the shared native measurement library from a worker thread |
| VST3 measurement | `vst3/pure_piano.cpp` launches the same CLI | Call the same native measurement library without an external process |
| Audio decoding | SoundFile/libsndfile Python binding; an explicitly limited NCW decoder | Native bounded-memory decoders with an explicit codec/subtype allowlist |
| Analysis | NumPy/SciPy analysis in `tools/generate_meta_piano_data.py`, `measurement_engine/acoustic_features.py`, `measurement_engine/cli.py`, and `measurement_engine/kontakt.py` | C++ analysis kernels and a portable FFT implementation |
| Preset/report output | Python `measurement_engine/preset.py` writes v3/v4 presets and JSON sidecars | Native writer preserving the existing file format |
| Factory data configure step | `CMakeLists.txt` requires Python and invokes `tools/generate_meta_piano_data.py` when the generated header is missing | Reproducible, versioned generated data artifact or native generator; normal app builds do not require Python |
| CI | `.github/workflows/build.yml` installs Python packages and runs Python tests/data generation | C++ unit/integration tests plus a separate optional legacy-reference job during migration |

Removing only `python.exe` launch calls is insufficient. It would leave CMake, packaging, and first-time setup dependent on Python. The native target must remove every Python dependency from normal Windows app build, package, and runtime paths.

## Proposed architecture

### Shared native library

Create a platform-neutral library under `src/measurement/` with no Win32, VST3 SDK, or host UI types in its public API.

Core API responsibilities:

- `MeasurementOptions`: input folder, optional mapping path, output preset path, preset name, worker limit, and analysis limits.
- `MeasurementProgress`: stage, current file, current MIDI key and velocity, completed/total profiles, successes/failures, elapsed time, throughput, and estimated remaining time.
- `MeasurementResult`: output preset/report paths, summary counts, source-quality warnings, and structured per-file errors.
- `CancellationToken`: cooperative cancellation checked between decode chunks, analysis windows, profiles, and file writes.
- `ProgressCallback`: invoked from the worker with immutable snapshots. Callbacks must never run from the real-time audio callback.

Suggested stages: `scanning`, `mapping`, `decoding`, `onset`, `pitch`, `partials`, `envelope`, `stereo`, `noise`, `preset_write`, `complete`, `cancelled`, and `failed`.

### Audio input

Preserve the current supported lossless formats: WAV/WAVE, RF64, Wave64, AIFF/AIFF-C, FLAC, CAF, and AU, including accepted linear PCM and IEEE float subtypes. Preserve only the documented, validated standalone NCW subset. Explicitly reject MP3/AAC/OGG, companded U-law/A-law, ADPCM, malformed headers, unsupported sample widths, and unvalidated NCW variants with the file name and format reason.

Audio must be decoded incrementally to bounded temporary storage or streamed analysis windows. Do not load an entire large multi-microphone library into process memory. Every temporary file must be removed after success, failure, or cancellation.

### Mapping

Port the existing filename inference (`INSPiano_Vel03_C3_01.wav`, `C3_vel80.wav`, `MIDI60_layer3.wav`), CSV mapping (`file,midi,velocity` or legacy `layer`), static SFZ parser (including contained `#include` files and supported inherited opcodes), and KSP-exported NKA mapping. Retain root-folder automatic single-SFZ selection and explicit choice when multiple root SFZ maps exist.

Keep path-containment checks for SFZ includes/sample paths and Kontakt samples. Reject dynamic SFZ features and unsupported opcodes rather than silently treating them as static regions.

### Analysis and format compatibility

Port the present analysis pipeline, not a simplified substitute:

- onset detection and frame-RMS envelope;
- fundamental/pitch and partial detection, bounded sub-bin frequency refinement, phase, and unison/beat analysis;
- attack, decay T20, per-partial decay and time-varying trajectories;
- inharmonicity/stiff-string estimation and partial ratios;
- channel selection, stereo correlation/width/pan, clipping, DC and source-quality diagnostics;
- residual-noise bands and body-mode excitation;
- manifest event and microphone-capture analysis;
- optional Kontakt zone transformation and playback-bank output.

The existing `.fmpreset` v3/v4 layouts and reader compatibility must remain intact. Compare the native implementation to a fixed authorized golden corpus measured by the current implementation. Numeric fields need documented tolerances; key, velocity, profile counts, metadata, and file-format invariants require exact checks. Do not switch the application default to native until parity tests pass.

## Dedicated measurement window

Provide one shared progress-state contract and host-specific native window adapters. Standalone and VST3 must show the same information and terminology.

Required visible fields:

- overall determinate progress and current stage;
- current source file, MIDI note/name, and velocity;
- completed profiles / total profiles;
- successful / failed / skipped counts;
- elapsed time, measured throughput, and estimated remaining time once enough samples exist;
- a scrollable per-file diagnostic list, with warning/error severity and an actionable explanation;
- Cancel action and a final completion summary with output paths.

Progress must come from real decoder/analyzer events. Do not use a fake timer or a percentage guessed from byte size. The dialog must stay responsive while native workers run, and the audio callback must remain isolated from all measurement work. Cancellation must stop scheduling new tasks, allow in-flight tasks to clean up safely, and leave any previously active preset untouched.

## Build, CI, and release gates

1. The Standalone and VST3 targets build in a clean Windows environment with Python removed from PATH and no Python installed.
2. Normal CMake configure/build and release packaging do not require `find_package(Python3)`, pip, or `.py` files.
3. The packaged application contains no Python interpreter, Python site-packages, or Python measurement scripts.
4. Existing C++ DSP, preset loading, VST3 validation, Standalone/VST3 package-install tests continue to pass.
5. Native measurement tests cover every supported input format/subtype, mapping mode, invalid input class, limits, cancellation, failure cleanup, preset readback, and golden-corpus tolerances.
6. The current Python implementation remains a test-only reference until all parity gates pass, then is moved out of the application/release dependency graph and retired.

## Implementation sequence

### A. Native API and progress contract

Introduce platform-neutral types, cancellation semantics, structured errors, a stable stage enum, and shared progress window behavior. Establish golden-corpus metadata and test scaffolding.

### B. Native decoding and profile discovery

Implement bounded-memory audio decoding, filename/CSV mapping, SFZ/NKA parsing, NCW validation, and resource-limit tests.

### C. Native analysis and preset writer

Port the numerical pipeline and writers. Run differential tests against the Python reference on the golden corpus and full Meta Piano collection.

### D. Host integration

Replace both Python process-launch paths with native worker calls. Wire live progress/cancel/result messages to the standalone and VST3 progress window.

### E. Python-free app build and release

Remove Python from normal CMake configure/build/package requirements and Windows release CI. Verify a clean-room no-Python build and an installed app measurement run.

## Current status

The shared native progress window is implemented for both Standalone and VST3. Both applications now prefer the packaged `pure_piano_measurement_cli.exe` for filename-inferred and CSV-mapped libraries; the old Python worker remains only as a temporary fallback for map formats not yet ported. The native progress view has a real Cancel control for native jobs. Its cancellation marker is polled by the worker during folder discovery and note analysis, and cancellation exits before writing/replacing the destination preset.

The native C++ worker now connects filename/CSV discovery, audio decoding, stable and time-varying acoustic analysis, residual-noise/body-mode aggregation, and the native FMVSTP3 writer. A conservative native SFZ parser now handles control/global/master/group/region inheritance, contained includes, key/velocity ranges, tune/transpose/volume/offset and static attack zones. It renders mapped PCM samples into bounded float64 WAV temporary files with a native polyphase pitch transform, rejects dynamic/unsupported opcodes and overlapping zones, and reports progress/cancellation. Standalone and VST3 now prefer the native worker for filename, CSV and SFZ measurement; NKA remains on the temporary Python fallback. The writer emits the existing v3 layout to a temporary file and atomically replaces the destination only after a successful write. Windows CTest covers the SFZ parser/transform and launches the CLI as a separate process for both normal and SFZ-mapped runs, checks terminal progress JSON, and reloads generated presets through the real runtime parser.

The first native input layer now exists under `src/measurement/`:

- `AudioFileReader` uses a pinned, static libsndfile 1.2.2 target through virtual file I/O, including wide-path opening on Windows and bounded frame-block reads.
- The reader accepts only linear PCM and IEEE-float subtypes in WAV/WAVEFORMATEX, RF64, Wave64, AIFF/AIFF-C, AU and CAF containers. Companded or compressed subtypes are rejected with a file-specific diagnostic.
- `discoverAudioProfiles` ports the Meta Piano filename convention, generic note/velocity filename inference, legacy velocity-layer normalization, and CSV mapping with BOM/quoted-field support. It checks duplicate MIDI/velocity assignments, input-folder path containment and cooperative scan cancellation.
- `SignalAnalysis` streams channel RMS/mean/peak, stereo correlation, clipping statistics, frame RMS envelopes, onset timing, interpolated envelope samples and T20 decay without loading a full recording into memory.
- `SpectralAnalysis` now includes a portable radix-2 FFT, the matching Hann-window/one-sided spectrum scaling, parabolic log-peak interpolation, safeguarded direct-DFT frequency refinement, reference-time phase estimation and two-peak unison detection.
- `NoteAnalysis` combines the stable spectral pass and the 22-point partial/noise time trajectories. It tracks up to 128 stable partials, estimates stiff-string inharmonicity, tuning, unison split/beat and per-partial decay.
- C++ smoke tests cover real PCM WAV decoding, seek/EOF behavior, invalid encodings, Unicode paths, filename inference, CSV mappings, duplicate assignments, path traversal, streaming acoustic metrics, FFT peak estimation, frequency refinement, phase/unison behavior, body modes, preset serialization, runtime parsing and native CLI execution.

This remains a staged migration, not full Python independence or proven acoustic parity. The native decoder currently has FLAC codec support disabled; the validated NCW subset, native NKA/Kontakt map parsing and manifest-specific Kontakt microphone/event pipeline are still missing. The normal CMake configure still requires Python when its generated Meta Piano factory-data header is absent. The packaged applications still carry the legacy Python worker for the remaining NKA fallback. The static libsndfile build also has an outstanding LGPL-2.1 distribution/relinking review gate. Finally, the new C++ measurements must be compared against the authorized golden corpus across the full keyboard and velocity range before replacing the legacy backend by default.
## Native migration implementation update (2026-12-27)

The current implementation branch now contains additional native work, pending the next complete Windows CI run:

- Added a bounded 512-frame NCW block reader for the validated PCM16/24/32 and float32 subset, including seek/read support and per-file diagnostics.
- Added a native importer for the shipped KSP Kontakt zone-map export, with sample-root containment, MIDI/velocity expansion, pitch resampling, actual progress totals, and an atomic `.kontaktbank` writer compatible with the runtime parser.
- Standalone and VST3 measurement paths now select the bundled native worker for filename, CSV, SFZ, and KSP Kontakt maps; the Python fallback was removed from those host paths.
- The Windows build workflow separates optional factory-data generation from the Windows build/package job. The latter restores a generated artifact and removes Python launchers from PATH before CMake configuration.
- Windows package steps no longer copy the Python measurement source or requirements files; release validation requires native worker binaries instead.

These changes are not considered acceptance-complete until the Windows workflow compiles and all native smoke/E2E tests pass. FLAC codec support, the complete NKA/KSP semantic parity matrix, golden-corpus comparison, JSON audit sidecars, and the LGPL-2.1 static-link distribution review remain explicit gates.



## Native migration implementation status

The Windows-native measurement worker now includes:

- A bounded 512-frame NCW block reader for the validated PCM/IEEE-float subset, with raw and delta-packed PCM smoke fixtures, block-boundary reads and random seeking.
- A native importer for the shipped `PURE_PIANO_KONTAKT_MAP|1` KSP export, including selected-folder path containment, key/velocity expansion, pitch resampling, zone sample bounds, loop metadata and round-robin group positions.
- A `.kontaktbank` writer using the existing `PPKTBK1` runtime format. The native smoke test reloads that bank through `KontaktPlaybackBank::load`.
- Native `--kontakt-map` CLI routing in Standalone and VST3. The measurement UI invokes the bundled native worker instead of launching Python.
- CMake's generated factory-data header lookup is conditional: a restored header avoids Python discovery during application configuration. The Windows workflow tests configuration with Python removed from `PATH`.

The current CTest/Python UI contracts are being updated to reflect the native routing and progress argument. These implementation items are not the full Issue #69 acceptance gate yet. Native FLAC decoding, broader NCW/Kontakt compatibility fixtures, golden numerical parity against the reference corpus, sidecar parity, final Python-free package verification and a complete green Windows run remain to be verified or completed. Unsupported NCW/Kontakt variants must continue to fail closed rather than being treated as supported.
