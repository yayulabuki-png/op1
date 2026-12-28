# Native C++ Measurement Engine Migration

This document tracks the native C++ measurement path shared by the Windows Standalone and VST3 hosts, including the remaining work needed to retire the legacy Python reference and reach acoustic compatibility.

Tracking issue: #69

## Current implementation and remaining Python dependency map

The Standalone and VST3 application paths now launch the bundled `pure_piano_measurement_cli.exe` for filename-based, CSV-mapped, static SFZ, and the shipped KSP Kontakt zone-map workflows. Those supported host paths no longer launch Python. The migration is not yet acceptance-complete:

| Area | Implemented now | Remaining gate |
|---|---|---|
| Standalone measurement | Native worker process with progress/cancellation for supported mapping modes | Validate installed package behavior on a real Windows system and complete edge-case coverage |
| VST3 measurement | Same bundled native worker and shared progress window | Validate host lifecycle, cancellation, and state preservation across supported DAWs |
| Audio decoding | Bounded-memory WAV/WAVE, RF64, Wave64, AIFF/AIFF-C, AU, CAF, native FLAC PCM16/24/32, and a validated NCW subset | Broader FLAC/NCW coverage must be explicitly tested before being advertised |
| Analysis | Native onset/envelope, pitch/phase, up to 128 partials, 22-point trajectories, inharmonicity, stereo, residual-noise/body-mode measurements; schema-v1 manifest parsing; transient event and paired-microphone analysis; native note-take aggregation | Golden-corpus numeric parity and wider source-library validation |
| Preset/report output | Native FMVSTP3 v3 writer, plus an optional FMVSTP4 event/microphone serializer when structured acoustic records are supplied; JSON audit sidecar | Manifest parser, native event/microphone analysis, CLI integration, golden-corpus parity, and exact legacy compatibility |
| Factory data configure step | Windows app CI restores a versioned generated-data artifact and configures with Python launchers removed from PATH | A clean developer cache miss still uses the Python generator fallback; decide whether to replace it with a checked-in/versioned artifact or native generator |
| CI | Native C++ build/tests, no-Python-path Windows app build/package job, and a separate Python reference/data-generation job | Demonstrate repeatable no-Python clean-room build and complete all native parity/release gates |

Python remains in the separate factory-data generation and legacy-reference workflow, and as a developer fallback when the generated Meta Piano header is missing. The current package job removes Python measurement scripts and requirements from the Standalone/VST3 artifacts. Do not describe the entire repository or every developer build as Python-free until those remaining paths are retired.

## Proposed architecture

### Shared native library

The implementation is currently under `src/measurement/`, with Win32 process launching confined to the CLI/host adapters and UI code kept outside the analysis APIs. Keep the measurement core independent of VST3 SDK and audio-host callback types.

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

The shared native progress window is implemented for both Standalone and VST3. Both applications invoke the bundled `pure_piano_measurement_cli.exe` for filename, CSV, static SFZ, and the shipped KSP Kontakt zone-map workflow; these host paths no longer launch a Python process. The native progress view has a Cancel control for native jobs. Cancellation is polled during discovery, mapping, and note analysis, and the CLI exits before replacing the destination preset. The startup race where a cancellation marker could be deleted before the watcher began polling is covered by an E2E test that also verifies an existing preset remains unchanged.

The native C++ worker connects filename/CSV discovery, schema-v1 library-manifest validation, bounded WAV/RF64/Wave64/AIFF/CAF/AU decoding, a validated standalone NCW subset, native FLAC PCM16/24/32 decoding via pinned libFLAC, stable and time-varying note analysis, residual-noise/body-mode aggregation, transient event analysis, paired-microphone transfer measurement, and the native preset writer. The manifest reader canonicalizes all source paths beneath the library root, validates note/event assignments, and hashes source files incrementally. The manifest CLI analyzes reference-microphone note profiles, event takes, and matched note/event microphone captures, then writes the measured event and microphone metadata in FMVSTP4. Multiple reference-microphone note takes with the same MIDI/velocity are collapsed using scalar/array medians and circular phase averaging before the preset is written. The writer preserves FMVSTP3 v3 when no acoustic records are supplied and writes FMVSTP4 when event or microphone records are present. The static SFZ parser handles inherited static zones and contained includes, rendering mapped PCM to bounded float64 WAV temporary files with the native polyphase pitch transform. The KSP importer reads the shipped `PURE_PIANO_KONTAKT_MAP|1` export, resolves only samples contained by the selected folder, expands key/velocity zones, preserves sample bounds/loops/round-robin metadata, and writes the runtime-compatible `.kontaktbank`. Unsupported NCW variants, dynamic SFZ opcodes, and out-of-root sample paths are rejected.

The first native input layer now exists under `src/measurement/`:

- `AudioFileReader` uses a pinned, static libsndfile 1.2.2 target through virtual file I/O, including wide-path opening on Windows and bounded frame-block reads.
- The reader accepts only linear PCM and IEEE-float subtypes in WAV/WAVEFORMATEX, RF64, Wave64, AIFF/AIFF-C, AU and CAF containers. Companded or compressed subtypes are rejected with a file-specific diagnostic.
- `discoverAudioProfiles` ports the Meta Piano filename convention, generic note/velocity filename inference, legacy velocity-layer normalization, and CSV mapping with BOM/quoted-field support. It checks duplicate MIDI/velocity assignments, input-folder path containment and cooperative scan cancellation.
- `SignalAnalysis` streams channel RMS/mean/peak, stereo correlation, clipping statistics, frame RMS envelopes, onset timing, interpolated envelope samples and T20 decay without loading a full recording into memory.
- `SpectralAnalysis` now includes a portable radix-2 FFT, the matching Hann-window/one-sided spectrum scaling, parabolic log-peak interpolation, safeguarded direct-DFT frequency refinement, reference-time phase estimation and two-peak unison detection.
- `NoteAnalysis` combines the stable spectral pass and the 22-point partial/noise time trajectories. It tracks up to 128 stable partials, estimates stiff-string inharmonicity, tuning, unison split/beat and per-partial decay.
- C++ smoke tests cover WAV unsigned PCM8 and AU signed PCM8 decoding across all 256 encoded byte patterns per subtype, including normalization, uneven chunked reads, seeking, EOF and out-of-range seeks; real PCM WAV decoding; FLAC PCM16/24/32 normalization and seeking; valid/corrupt FLAC STREAMINFO MD5; raw/delta NCW blocks; invalid encodings; Unicode paths; filename inference; CSV mappings; duplicate assignments; path traversal; streaming acoustic metrics; FFT peak estimation; frequency refinement; phase/unison behavior; SHA-256 audit reports; body modes; preset serialization; runtime parsing; and native CLI execution.

This remains a staged migration, not acceptance-complete or proven acoustic parity. The native FLAC reader supports only mono/stereo signed PCM16/PCM24/PCM32 native FLAC; Ogg FLAC and other bit depths are rejected. Before a profile can be saved, the native analyzer performs a separate bounded whole-file pass to verify that the decoded FLAC frames match the STREAMINFO MD5 checksum, even after random-access spectral analysis. The standalone NCW reader supports only the validated PCM/float subset and fails closed on unknown variants. A CMake cache miss for the generated Meta Piano factory-data header still uses a developer-side Python fallback; the Windows app build job restores that artifact and verifies configuration with Python and `py.exe` removed from PATH. Python remains in the separate optional factory-data generation/reference-test job, not in the application build or shipped packages. The packaged worker statically links libsndfile 1.2.2; both app packages now carry its complete LGPL-2.1 text and a pinned-version notice. This does not resolve the LGPL-2.1 Section 6 relinking/source-delivery review gate. The public release workflow also requires an explicit reviewer, HTTPS evidence URL, approval tied to the exact reviewed code commit, recorded by a separate approval-only commit, and verified relinking-materials approval in the root `release-approval.json` file. Native acoustic parity still needs authorized golden-corpus comparison across all keys and velocities before replacing the legacy reference.
## Full Meta Piano corpus diagnostic

The normal pull-request workflow keeps the representative 126-file diagnostic as a fast structural/source-integrity check. After this workflow change is present on the repository's default branch, a separate, opt-in full-corpus diagnostic can be started from **Actions → build → Run workflow** by enabling `run_full_corpus_diagnostic`. This path:

1. restores or downloads the pinned Meta Piano v1.0.1 source archive and verifies its SHA-256 against the measurement manifest;
2. extracts and individually SHA-256 verifies all 352 source WAV profiles;
3. runs the packaged native measurement worker over the complete reference corpus;
4. invokes `tools/compare_native_measurements.py --full-corpus --expected-profiles 352` to require every reference MIDI/layer identity and source hash, compare per-profile body-mode arrays, and compare shared body-mode decay tau against the full-corpus reference provenance.

The full-corpus job runs only when explicitly requested by workflow dispatch; the regular PR workflow continues to use the smaller representative cohort. Its report remains diagnostic-only: no numeric tolerance file is approved by this option, so a complete structural/hash pass is not evidence of acoustic parity and does not authorize a release.

## Full Meta Piano v1.0.1 corpus diagnostic results

The one-time full-corpus run [#1055](https://github.com/yayulabuki-png/op1/actions/runs/52097130101) completed successfully on December 27, 2026. It restored the pinned source archive, extracted all 352 WAV profiles, and verified every extracted file against its reference SHA-256 before running the packaged native worker.

| Check | Result |
|---|---:|
| Reference profiles measured and compared | 352 / 352 |
| Native profiles received | 352 / 352 |
| Source SHA-256 matches | 352 / 352 |
| MIDI keys covered | 88 |
| Numeric metric entries reported | 189,750 |
| Structural errors / exact mismatches / source-hash mismatches | 0 / 0 / 0 |
| Structural and source integrity | pass |
| Body-mode frequency axes | 24 modes; median, p95, and maximum error all 0 Hz |
| Per-profile body excitation/stereo arrays compared | true |
| Body-mode decay tau compared with the full reference | true; maximum error 4.93e-11 s |

The report classification remains `diagnostic_only`. In particular, `acoustic_parity` is still `not_evaluated_without_approved_tolerances`: these full-corpus differences are useful evidence for review, but they do not establish acoustic acceptance or replace independently approved field-level tolerances.

## Latest implementation and validation notes

The native migration branch now also includes:

- A bounded 512-frame NCW block reader for mono/stereo PCM16/24/32 and raw float32, plus signed integer delta blocks packed LSB-first at widths 2–32. Validated Mid/Side reconstruction is limited to PCM16/PCM24; float delta, float Mid/Side, and unvalidated header/channel/block variants are rejected. Seek/read support and per-file diagnostics are included.
- A native importer for the shipped KSP Kontakt zone-map export, with sample-root containment, MIDI/velocity expansion, pitch resampling, actual progress totals, and an atomic `.kontaktbank` writer compatible with the runtime parser.
- Python-free application package contents: the Standalone and VST3 packages carry the native worker and no longer copy Python measurement sources or requirements files.
- A Windows CI job that restores the versioned Meta Piano factory-data artifact, removes Python launchers from PATH before CMake configuration, then builds, tests, validates, and packages the applications.
- Startup cancellation-race coverage, existing-preset preservation checks, explicit worker/test stack reservations, a full-range Kontakt fixture, and Windows-safe Standalone process argument quoting.

The native writer preserves the existing measured-preset v3 byte layout when no event/microphone records are supplied and writes FMVSTP4 when the manifest path supplies structured acoustic data. The manifest CLI now supports multiple microphone declarations, reference-microphone note profiles, event takes, and capture-matched microphone transfer measurements. Every event/microphone source passes the audio reader's integrity check before analysis. Each non-reference capture must match a reference-microphone capture by kind/event/key/velocity and take ID; unpaired captures and microphones without any matched reference capture fail closed. Event analysis is bounded to a 2.8-second post-onset window with a five-minute input ceiling; paired microphone captures must share a sample rate and provide at least 30 ms of overlap. The Windows audio smoke tests cover v3/v4 write/read round-trips, and the new acoustic smoke test exercises event envelope/band/mode analysis plus relative gain/delay. The CLI E2E test now creates a two-microphone pedal-event manifest with two same-key/velocity note takes, verifies they collapse to one note profile, and reloads the V4 event and transfer models through `RuntimePresetStore`. A separate negative E2E check ensures unmatched target-microphone captures fail without creating a preset. Note-take aggregation groups reference recordings by MIDI/velocity, takes scalar and trajectory medians, and averages phase on the unit circle; the writer then recomputes the shared body-mode bank from the aggregated corpus. The implementation is not acceptance-complete until the updated Windows build/CTest/VST3/package workflow passes, native note/event/microphone outputs reach authorized golden-corpus parity, and the LGPL-2.1 static-link distribution/relinking obligations have been reviewed.

