# PURE PIANO

Windows-first measured piano instrument and synthesis engine.

## Current build targets

- **Windows x64 standalone desktop piano app** (native window, audio, MIDI input)
- **Windows x64 VST3 instrument** (Steinberg VST 3 SDK)
- Standalone WAV demo
- Engine, data-restore, installer, and VST3 validator checks

CLAP is not part of this project.

## Standalone Windows app

The standalone app runs without a DAW. It includes an on-screen 88-key keyboard, computer-keyboard playing, Windows MIDI input selection, a 0–100% sustain-depth slider for half-pedal, a soft-pedal toggle, microphone-profile selection (model/type/position/distance), a reference-to-selected microphone blend control, and Brightness, Warmth, String Resonance, Room, and Output controls. Its Audio section lets you choose the driver, output device, a device-supported sample rate, and the application callback/render-block size. The default Windows build provides WinMM (waveOut) compatibility, WASAPI Shared (the first-launch default when available), and WASAPI Exclusive; optional ASIO support is available only in builds configured with `-DFMVST_ENABLE_ASIO=ON` and a working driver, and ASIO distribution requires Steinberg's applicable licensing agreement. The live readout distinguishes the application callback block, the host buffer when reported, and PortAudio's reported output latency; none of these is a measured round-trip latency. Audio preferences are saved under the current user's AppData folder and restored at launch. The built-in parametric/factory synthesis path is strictly sample-free: no PCM sample playback, no wavetable oscillator, and no waveform bank. An optional Kontakt companion path can play authorized PCM zones from a same-stem `.kontaktbank` when that bank is loaded with its measured preset. See [`standalone/README.md`](standalone/README.md) for the audio backend details. For repeatable on-device WASAPI Shared/Exclusive and optional ASIO checks, see [`docs/WINDOWS_AUDIO_HARDWARE_VALIDATION.md`](docs/WINDOWS_AUDIO_HARDWARE_VALIDATION.md).

Download the `pure-piano-standalone-windows` artifact from GitHub Actions, extract it, and launch `PURE PIANO.exe`. No separate VST host is required.

The standalone currently targets Windows x64. The CI runs its headless renderer self-test before packaging, including a forced 16-lane worker-pool stress test, 128-voice latency sweeps at 256/512/1024 callback frames, a sustained forced-16-lane 1024-frame test, PCM clipping counts, a one-dispatch-per-callback check, and bounded audio-difference checks for the 96-sample oscillator refresh and fast pitch-glide fallback.

The standalone renderer supports **128 simultaneous voices**. On multi-core systems it creates up to sixteen persistent render lanes during engine preparation (the audio callback is one lane and up to fifteen worker threads provide the others). At 24 or more active voices and blocks of at least 128 frames, active voice slots are compacted and interleaved across sixteen pitch-spread groups to balance low- and high-register oscillator cost. The callback receives an equal fixed share while remaining jobs are dynamically claimed in eight-voice batches by worker lanes into private mix buffers; this bounds callback work and reduces atomic claim traffic. Steady-state harmonic frequency/stereo coefficients refresh every 96 samples at low polyphony and 128 samples at 64+ active voices, while pitch glides retain the original 32-sample update cadence and the 32-sample synthesis kernels, envelopes, and noise remain unchanged. Smaller blocks and lower voice counts stay on the serial path to avoid worker wake-up overhead. Worker threads request the Windows MMCSS Pro Audio profile where available. The VST3 instrument also supports 128 voices; it renders on the host's processing thread rather than creating a private pool per plug-in instance, avoiding hidden thread oversubscription when the host schedules multiple instances.

## Universal parametric acoustic libraries

The measurement engine accepts large multi-capture libraries through
measurement_engine/library-manifest-template.json. A custom bank can retain
up to 127 measured velocity values per key, repeated key/hammer/damper/pedal/
mechanical event takes, and up to 64 microphone profiles. Paired captures with
the same take ID are analyzed to derive relative microphone level, delay and
frequency response. Manifest-based measurements embed the resulting scalar
models in .fmpreset v4; source PCM, sample chunks, impulse-response waveforms
and wavetables are not included or used at runtime. Note-only measurements
continue to write v3. VST3 and standalone use the same common parametric
synthesizer and DSP; libraries supply measurements, not engine variants.

## Offline measurement and custom tone presets

The Windows standalone includes separate **Measurement** and **Presets** menus.
The Measurement menu launches the bundled native C++ `pure_piano_measurement_cli.exe`
worker in a separate process; analysis never runs inside the real-time audio
callback and does not rewrite the factory parameter bank. The installed
Standalone and VST3 use this native path without requiring Python or pip
packages. The worker accepts authorized, isolated lossless WAV/WAVE, RF64/W64,
AIFF/AIFF-C, FLAC, CAF or AU note recordings (mono or stereo, 22.05–192 kHz)
with MIDI/velocity mapping for keys 21–108 and up to four velocity layers.
Both Windows editors use the modern folder picker and remember the last
measurement location. A preflight preview shows the selected library, the
supported audio-file count and the active mapping before measurement begins.
A single root-level SFZ map is selected automatically; when several are present,
choose the intended one. Without SFZ metadata, notes are inferred from filenames
by default and no mapping dialog interrupts the normal flow. An optional
**Choose a mapping file...** action in the preview lets advanced users override
automatic detection with CSV, SFZ or Kontakt NKA. The save dialog starts in the
selected library folder and suggests a preset name based on that folder. SFZ
already supplies sample paths and key/velocity zones, so it does not need a
separate CSV. Use the included CSV mapping template
only for ordinary audio folders whose filenames do not identify a key and layer.
Dry, unlooped recordings with the complete attack and natural decay are
recommended.

No Python, NumPy, SoundFile or SciPy setup is needed for the installed native
worker. Static SFZ pitch/tune conversion and KSP-exported Kontakt NKA zone-map
import are implemented in C++; the supported mapping subset and rejected
dynamic SFZ/Kontakt features are documented below.

The **Measurement** menu creates a separate `.fmpreset` file containing
measured synthesis parameters only, not the source PCM recordings. The
**Presets** menu loads that file or restores the built-in factory piano.
Sparse presets use factory note profiles for unmeasured key/layer pairs.
Both the Standalone and embedded VST3 editors provide Presets and Measurement
menus. VST3 MIDI and audio routing remain host-controlled, and measured banks
are isolated per plug-in instance.

PURE PIANO does not parse Kontakt `.nki`, `.nkm`, `.nkb`, or `.nkx`
instrument/library containers, and it does not bypass library protection.
Standalone `.ncw` audio files can be measured directly by the native worker
through the ordinary folder workflow when they match the documented validated
subset (mono/stereo 16/24/32-bit PCM or float32, with supported block layouts).
This does not index NCW payloads embedded in NKX, and it does not make NCW
available to the KSP NKA zone-map transformation: an NKA entry that references
NCW still needs an authorized same-basename WAV/AIFF export for that workflow.
For libraries that permit sample export, use Kontakt's **Collect Samples /
Batch Compress** feature and choose **Uncompressed WAV / AIF** as the destination
format. When extraction is restricted or unavailable, render isolated notes
from Kontakt to WAV/AIFF in a DAW and provide their MIDI/layer mapping, provided
that rendering is authorized. Do not bypass library protection. The installed
Standalone/VST3 use native static SFZ and KSP-exported NKA mapping. The separate
Python reference CLI is documented in
[`measurement_engine/README.md`](measurement_engine/README.md); it is not a
runtime dependency of the shipped applications. See
[`docs/KONTAKT_SAMPLE_MEASUREMENT.md`](docs/KONTAKT_SAMPLE_MEASUREMENT.md).

## VST3 editor and custom tone presets

The VST3 instrument has a native embedded editor that mirrors the Standalone
piano controls and visual layout: Brightness, Warmth, String Resonance, Room,
Output, continuous Sustain Depth, Soft Pedal, and an interactive 88-key
keyboard. MIDI routing and audio-device settings remain host-controlled.
Its **Presets** and **Measurement** menus load measured-tone presets, restore
the factory piano, and run the separate offline lossless-audio measurement (including the validated NCW subset)
worker. The native worker is packaged inside the VST3 bundle under
`Contents/Resources/pure_piano_measurement_cli.exe`. See
[`vst3/INSTALL.md`](vst3/INSTALL.md) for native installation and the
Kontakt-export workflow.

Measured preset data is stored in each VST3 instance and embedded in the
component state saved by the DAW. Separate plugin instances can therefore use
different measured tones without changing one another or the factory piano.

## Precision improvements

The synthesis engine keeps the existing AVX2/SSE2 float kernels for real-time
throughput, but each oscillator now has an independent double-precision phase
and angular-increment tracker. The rendered float oscillator state is rebased from that reference
approximately every 5.33 ms (256 samples at 48 kHz, 512 samples at 96 kHz),
limiting long-note phase drift and unit-circle amplitude drift without
performing trigonometric corrections on every audio block. Pitch glides and
the existing measured frequency/stereo refresh schedule are retained.

The offline measurement engine reads source samples as float64 at their
native rate (22.05–192 kHz), supports mono/stereo WAV/WAVE, RF64/W64, AIFF/AIFF-C, FLAC, CAF and AU, and selects
the strongest of mid, side, left, and right for pitch/envelope analysis so
anti-phase stereo does not silently cancel the source. It records left/right
measurements independently for stereo width and residual-noise position.
The bounded time-domain DFT refinement now applies to the fundamental and
every detected stable partial; its stable-frequency correction is carried into
the partial's time-varying frequency trajectory. Initial sine-phase is
estimated with a direct complex DFT at the onset reference time. The `.fmpreset`
writer now emits format version 2 for the expanded 0.25x–65.0x partial-ratio
range. The runtime continues to read version-1 presets with their historical
32.0x ceiling, while older plug-in builds reject version 2 instead of silently
truncating its higher ratios. Runtime parameters remain stored as float32.

The JSON sidecar reports source sample format/rate, channel RMS and selected
analysis channel, clipping fraction, DC bias relative to signal level,
spectral centroid/flatness, FFT-bin spacing, refinement offsets, partial
coverage, and per-partial decay-fit coverage.
The analyzer estimates low-order stiff-string inharmonicity to locate stretched
high-order partials and preserves each measured partial-frequency ratio from
0.25x to 65.0x through the generated data and preset paths. The 65.0x
ceiling covers the stiff-string model's theoretical maximum (about 64.006x
at partial 128 and inharmonicity 0.25). The synthesis engine still omits
partials above its documented audible render limit. Version-2 presets preserve
ratios above 32.0x; older plug-in builds reject these files instead of silently
truncating them, so use the matching current build for strongly inharmonic tones.
 It warns about clipped, biased,
phase-cancelled, short, or weakly measured sources instead of presenting every
import as a complete model.

Precision regression targets are explicit and unchanged: synthetic inharmonic
piano tones from bass through treble must show at least a 2x reduction in
fundamental-frequency error relative to the previous FFT/parabolic estimate;
multirate partial-frequency estimates and onset-referenced sine phase have
separate regression coverage; the synthesis test compares the corrected
phase-drift bound with a five-second uncorrected float recurrence and still
requires at least a 2x improvement. These are controlled numerical regression
targets, not a claim that every source recording or playback environment has
universally halved perceptual error.

The synthesis model remains a pitched 88-key/four-layer instrument with 128
partial slots, ten residual-noise bands, and 24 resonant body modes. It cannot
infer missing key/velocity recordings, separate arbitrary polyphonic mixtures,
or reproduce unknown microphone/room processing exactly. Capture isolated
notes with the full attack and natural decay for every intended key/layer.
Mono/stereo source files are supported; multichannel surround audio requires a
documented downmix or isolated stereo render before measurement. High-resolution
recording cannot restore harmonics lost to clipping, noisy capture, phase
cancellation, or missing source material; those limitations remain visible in
the measurement-quality report.

## Windows build

Requirements for the native Windows application build: Visual Studio 2022 C++
workload, CMake 3.25+, and Git. When the generated Meta Piano data header is
already present (as in the Windows CI artifact restore), the app configures
and builds with Python removed from PATH. A clean developer build without that
generated data still uses the documented Python factory-data generator
fallback; the separate factory-data/reference workflow also uses Python,
NumPy and SoundFile. Those generation/reference tools are not dependencies of
the installed Standalone or VST3 measurement worker.

```powershell
cmake -S . -B build -A x64 -DFMVST_BUILD_VST3=ON
cmake --build build --config Release --parallel 2
ctest --test-dir build -C Release --output-on-failure
```

The generated `MetaPianoData.h` is a large constexpr header included by multiple targets. Keep MSVC build parallelism bounded (the examples use two concurrent compile jobs) to avoid compiler heap exhaustion on memory-constrained Windows systems.

The VST 3 SDK is fetched and pinned to a specific upstream commit. The Windows CI builds the instrument, runs the Steinberg VST3 validator, and uploads `pure-piano-windows-vst3` with an installer and uninstaller script.

To install from the VST3 artifact, extract the ZIP and run PowerShell as Administrator in the extracted folder:

```powershell
powershell -ExecutionPolicy Bypass -File .\install_vst3.ps1
```

The installer copies `PURE PIANO.vst3` to `%CommonProgramFiles%\VST3`. Use `-Force` to replace an existing installation; the previous bundle is kept as a timestamped backup. To uninstall:

```powershell
powershell -ExecutionPolicy Bypass -File .\uninstall_vst3.ps1
```

To build only the standalone demo without fetching the VST 3 SDK:

```powershell
cmake -S . -B build-demo -A x64 -DFMVST_BUILD_VST3=OFF
cmake --build build-demo --config Release --parallel 2
```

## Instrument controls and MIDI

The VST3 instrument accepts MIDI note-on/note-off for the measured 88-key range (MIDI notes 21–108); notes outside this range are ignored. Sustain pedal (CC64) and soft pedal (CC67) are mapped through VST3 MIDI mapping; corresponding host automation parameters are also available. Direct legacy CC events for all-sound-off (CC120) and all-notes-off (CC123) are handled when a host forwards them. Automatable controls are Brightness, Warmth, String Resonance, Room, Output, Sustain Pedal, and Soft Pedal. Parameter automation is applied at the event's sample offset, and the instrument saves/restores its parameter state.

The VST3 instrument includes a native embedded editor with the standalone tone controls, continuous sustain depth, soft pedal, interactive 88-key keyboard, Presets menu, and offline Measurement workflow. Audio-device selection and MIDI routing remain host-controlled.

## Repository layout

- `src/engine`: measured piano voices, sympathetic resonance, tone controls
- `src/dsp`: effects and SIMD helpers
- `src/data/encoded`: compact, ordered Base64 archive chunks and manifest
- `vst3`: Windows VST3 wrapper
- `standalone`: native Windows desktop app
- `tests`: engine and data-restore smoke tests
- `tools`: VST3 install scripts, data restore, package, analysis, and WAV validation scripts

## Meta Piano measurement data

The synthesis model is calibrated from **Meta Piano v1.0.1**, a CC0 felt-damped upright piano measurement source. Its 352 stereo WAV masters cover all 88 keys (MIDI 21–108) and four velocity layers at 24-bit / 48 kHz. These WAVs are used only offline by the analysis tool to extract physical/acoustic parameters. They are never embedded as playback material in the instrument.

- `tools/generate_meta_piano_data.py` verifies the source release and measures all 352 WAVs at native 24-bit / 48 kHz stereo resolution. Each note/layer includes 128 partial slots, measured starting phase, 22 time positions for partial amplitude/frequency/stereo movement from the attack through long decay, per-partial natural decay T20 fits (converted to bounded exponential T60 estimates for pedal response), a 27-point full-note envelope, 10 time-varying residual-noise bands with per-band stereo balance, tuning/inharmonicity, and per-note excitation and stereo balance of 24 shared spectral-residual body modes.
- `src/engine/DataInterface.h` exposes the bank through `PianoModel`. It performs energy-preserving velocity-layer crossfades and time-curve interpolation without coupling the DSP to the archive layout.
- `MetaPianoMeasurements.json` is also emitted as a full, machine-readable per-key/per-velocity dataset, including each partial's primary/secondary phase, amplitude/frequency/stereo curves, noise-band amplitude and stereo curves, note envelope, residual-noise stereo position, soundboard-mode excitation/stereo balance, each note's detectable-partial coverage, per-partial decay-fit point counts and fit/fallback flags, and an RMS calibration factor for the additive sustain. This is the detailed measurement source for future analysis and model revisions.
- `src/engine/PianoVoice.h` follows the measured partial curves and initial phase during playback. The measurement bank now retains both primary and secondary unison phases, signed peak separation and the secondary/primary amplitude ratio, so the additive sustain recreates natural beating with a power-normalized companion oscillator. CC67 widens and strengthens that companion. Measured envelope, stereo-positioned noise bands and body layers are rendered alongside the partial bank; damper release adds three frequency-dependent decay groups.
- MIDI CC64 and the VST3 `Sustain Pedal` automation parameter are treated as continuous 0–127 / 0–100% half-pedal values. Released notes interpolate each partial's own measured decay time between closed and lifted states without resetting the current decay envelope; the 88 sympathetic strings follow the same continuous lift depth with a smoothed transition.
- **Pure parametric synthesis path:** each factory/parametric note is generated from time zero to the end by additive partial oscillators, measured time-varying frequency/phase/amplitude parameters, noise-band excitation, 24-mode resonant-body filters, and 88 sympathetic-string resonators. This path has no sample playback, PCM waveform bank, multisample oscillator or wavetable. Its first transient is synthesized from measured attack-envelope and noise/partial-excitation curves, not copied from a source waveform. Per-note sustain gain and stereo balance are measurement-derived model parameters, not audio data. The separately optional Kontakt companion path can play authorized PCM zones from a `.kontaktbank`; it does not replace or alter the factory parametric engine.
- **SIMD acceleration:** partial oscillators, per-note partial-envelope interpolation and damper ramps, the 24 resonant-body modes, the 88 sympathetic-string resonators, and the 10 residual-noise band filters/stereo mixers use 8-lane AVX2/FMA3 kernels when CPUID, OSXSAVE, and XCR0 confirm that the CPU and operating system can safely execute AVX state. AVX2 code is isolated in its own translation unit (`/arch:AVX2` on MSVC, `-mavx2 -mfma` on GCC/Clang); the rest of the plugin stays baseline-safe. CPUs without AVX2/FMA3 retain the 4-lane SSE2/NEON path. The SIMD kernels are checked against scalar reference calculations in `piano_simd_smoke`; CI also reports isolated scalar-versus-dispatched kernel microbenchmarks in `piano_dsp_benchmark`.
- CMake generates `MetaPianoData.h` in the build directory. The original WAV archive is an offline measurement input only; the generated output contains acoustic parameters, not waveform samples.
- The generated parameter header is compiled into the instrument binary. Engine preparation touches all 352 key/velocity profiles up front so the numeric model data is resident before playback. At note-on, the key/velocity profile is interpolated and copied into that voice; audio rendering then uses only its in-memory scalar curves and synthesizer states. There is no runtime audio-file I/O, streaming, sample lookup or waveform-table playback.
- The 24 body poles are selected from the aggregate mid-register spectral residual. Their decay constants are seeded from note-tail measurements, while each key/velocity layer contributes its own measured mode excitation and left/right balance from the residual spectrum. These are synthesis-model estimates, not isolated laboratory measurements of soundboard impulse responses.
- The 88 sympathetic resonators cover the complete MIDI 21–108 keyboard and use measured key tuning, stiffness and note-tail estimates. Sustain-pedal opening/closure now ramps resonator damping and coupling with a 12 ms time constant; key-dependent coupling is precomputed at engine preparation so pedal events do not trigger large measurement-table interpolation on the audio thread. PianoVoice damper release uses precomputed per-partial exponential steps, so the 128 partials and PCM attack share the same sample-accurate decay without repeated per-sample exponential calls.
- The SFZ reference uses an 800 ms note-off fade below MIDI 90 and undamped one-shot playback from MIDI 90 upward. The source does not provide separate key-release, damper-noise, or pedal-transition recordings, so those actions remain modeled rather than falsely labelled as directly measured recordings.

To prepare the bank manually (for an offline build), download the `meta-open-sound-meta-piano-wav.zip` asset from the `meta-piano-v1.0.1` release, then run:

```powershell
python -m pip install numpy soundfile
python tools/generate_meta_piano_data.py --input .\meta-open-sound-meta-piano-wav.zip --output .\build\generated-data\MetaPianoData.h --report .\build\generated-data\MetaPianoData.provenance.json --measurements .\build\generated-data\MetaPianoMeasurements.json
```

The Windows CI performs this generation from the pinned source release before building the standalone and VST3 targets and uploads the generated measured parameter bank separately.

## Licensing note

The VST 3 SDK is provided under the MIT license by Steinberg. The original PURE-PIANO source/data license still needs confirmation before redistribution. Keep the original attribution and license notices with the project.


## Optional Kontakt zone measurement

The KSP zone-map route is a separate, optional import mode. Ordinary WAV/AIFF/FLAC
folder or manifest measurement does not require Kontakt, KSP, or an NKA file.
When importing an authorized Kontakt library with its zone structure, PURE PIANO
can additionally import zone metadata through the KSP script at `kontakt/PURE_PIANO_KONTAKT_ZONE_EXPORTER.ksp`. The script exports sample paths, root keys, key/velocity ranges, fades, groups, tuning, volume/pan, sample markers and active loop descriptors to an NKA file. Select the authorized WAV/AIFF sample folder and this `.nka` map in the Measurement menu. The importer expands zones across MIDI 21–108, measures each zone sample using its root-key pitch ratio, and median-aggregates overlapping takes per key/velocity. Zone metadata and source hashes are retained in the JSON audit sidecar.

The KSP script exports metadata only; it does not extract audio. The read-only `tools/inspect_kontakt_library.py` tool inspects recognized NICNT/NKI metadata and bounded NCW headers/block-offset tables without reading sample payloads; it does not parse every NKI variant or NKX container. For measurement, use authorized Kontakt WAV/AIFF/FLAC exports or isolated DAW renders. The ordinary folder-measurement path also accepts only a conservative, validated subset of standalone NCW audio; unsupported signatures and block layouts are rejected. The Kontakt measurement workflow emits a parameter-only `.fmpreset` plus a same-stem `.kontaktbank` containing authorized source PCM and the zone playback map. The optional runtime layer supports Cycle Round Robin groups, key/velocity fades, Sample Start via MIDI CC1, loop modes 1–4, repeat counts, loop tuning and microsecond loop crossfades. It uses PURE PIANO's own equal-power fades and currently imports only the first active loop per zone; other Kontakt start conditions, arbitrary modulation routing, group effects/envelopes and One Shot are not reproduced. The KSP exporter still needs validation inside the target Kontakt installation. See [Kontakt measurement](docs/KONTAKT_SAMPLE_MEASUREMENT.md) and [direct library inspection](docs/KONTAKT_DIRECT_IMPORT.md).
