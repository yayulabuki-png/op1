# PURE PIANO Measurement Engine

This directory contains the legacy Python reference/developer measurement
workflow. It is retained for reference comparisons, factory-data generation,
and development scripts; it is **not** launched by the shipped Standalone or
VST3 applications. Those hosts launch the bundled native C++ worker
`pure_piano_measurement_cli.exe` instead, with no Python runtime dependency.
The Python CLI below can still be used deliberately for legacy comparisons
and developer tooling. It converts authorized lossless audio into versioned
`.fmpreset` files containing measured synthesis parameters (no PCM audio).

## Input audio

- Supports lossless WAV/WAVE, RF64, Wave64, AIFF/AIFF-C, FLAC, CAF and AU through SoundFile/libsndfile. Only linear PCM and IEEE float subtypes are accepted; companded U-law/A-law, ADPCM and lossy MP3/AAC/OGG are rejected because their coding can alter phase, transients and decay.
- Also reads a conservative experimental subset of standalone `.ncw` audio using the bounded-memory block decoder.
  The NCW decoder writes a float64 output map of 8 bytes per sample value and refuses outputs larger than 4 GiB by default. It accepts only a fixed 120-byte header followed immediately by the block-offset table; extended/unknown header layouts are rejected. The caller's output path must not already exist. It is not a general Kontakt library parser; unsupported signatures, block widths, flags or malformed tables are rejected rather than guessed. Real-world compatibility is limited to the exact validated layouts and should be checked against an authorized sample before batch use.
- NCW support applies to the basic --input-dir folder workflow only. Automatic worker selection estimates decoded NCW map size from the file header rather than compressed file size. JSON-manifest/microphone-event analysis and the Kontakt zone-map transformation still require SoundFile-readable WAV/AIFF/FLAC/CAF/AU sources.
- For SFZ sample libraries, a single root-level .sfz map is detected automatically when you select the library folder; the Standalone and VST3 UIs skip the optional-map dialog in that case. If multiple main maps are present, choose the intended one in the SFZ-first picker or pass --sfz-map. SFZ already defines sample paths and key/velocity zones, so no mapping CSV is needed. The reader expands static key/velocity regions, applies root-key pitch shift and supported tune, transpose, volume, offset, and inherited control/global/master/group opcodes, then measures the resulting note profiles. Sample paths must resolve inside the selected library folder. SFZ maps using round-robin, sequence, random, switch, overlapping velocity ranges, or unsupported audio-altering opcodes (filters, envelopes, crossfades, etc.) are rejected instead of silently mis-measured. Flatten dynamic maps and render unsupported effects/modulation into the source audio first. #include files are supported inside the selected library folder; #define macros are not yet supported.
- Prefer dry, isolated, unlooped single-note recordings with the full attack
  and decay. Stereo is recommended; mono is accepted.
- Supports 22.05–192 kHz mono/stereo input and preserves the source sample rate. Linear PCM and floating-point sources are converted to float64 for analysis; companded/adaptive codecs are rejected. 44.1 or 48 kHz dry recordings are recommended.
- The parameter bank supports any captured velocity value from 1–127 and up to 127 distinct velocity profiles per key; it is not limited to four layers. Provide as many independent strikes/velocity steps as the source library contains.
- Filenames may use the Meta Piano convention (with WAV, AIFF, AIF or NCW
  extensions), for example INSPiano_Vel01_C3_01.wav, C3_v1.wav, C3_vel80.wav,
  C3_layer3.wav, or MIDI60_vel80.wav.
- For non-SFZ audio folders whose filenames do not identify MIDI key and velocity, the basic single-capture CLI can still use a CSV with columns file,midi,velocity (or layer). For a full multi-capture library (multiple microphones and mechanical-event takes), use the JSON manifest workflow below.

## Large multi-microphone / event library

Use a manifest when the source library includes many independent velocity captures, repeated mechanical-event takes (key down/up, hammer, damper, pedal, release, and other non-tonal actions), or multiple microphone models/positions/distances.

Start from library-manifest-template.json. Each note entry identifies MIDI key, actual velocity, microphone ID, and take ID. Event entries identify the event type, optional MIDI/velocity scope, microphone ID, and take ID. The same take ID across microphones lets the analyzer measure the relative microphone transfer. Multiple takes of the same event/MIDI/velocity scope are retained as distinct parameter variants.

Event and paired-microphone WAV sources are decoded incrementally into temporary float64 memory maps rather than loaded as full in-memory arrays. Onset detection reduces the recording to a compact frame-RMS vector; event spectral windows and microphone-transfer FFTs materialize only the bounded analysis sections, while full-recording stereo statistics are accumulated chunk by chunk. Temporary mappings are closed before their directories are removed, including on Windows. Temporary disk use scales with decoded source duration (approximately 8 bytes per sample value) plus the small analysis windows. Each event or microphone source map is capped at 4 GiB of decoded float64 data by default; oversized files are rejected before a temporary map is created, and partial maps are removed if decoding fails.

Run the manifest measurement:

```powershell
python -m pip install -r requirements-measurement.txt
python -m measurement_engine.library --input-dir .\MyPianoLibrary --manifest .\MyPianoLibrary\library.json --output .\Presets\MyPiano.fmpreset --name "My Piano"
```

The writer emits format v4 for manifest-based libraries. It embeds note/velocity profiles, event envelopes, per-band decay and stereo-pan parameters, modal event parameters, and microphone metadata/transfer curves in the .fmpreset. It also writes a JSON audit sidecar with source hashes and measurement detail. Neither file contains PCM audio, sample chunks, impulse-response waveforms, or wavetable data. The runtime creates every event and microphone output from the common parametric DSP engine; captured files are measurement inputs only.

For a legacy single-note measurement without event/microphone metadata, the existing CLI remains available and continues to write v3. Runtime readers preserve v1–v3 compatibility, while older plug-in versions reject newer signatures instead of silently discarding unsupported fields.

## Optional Kontakt workflow

This section applies only when you want to preserve Kontakt zone metadata such as
root keys, velocity/key ranges, fades, tuning, groups, or loop descriptors. It is
not a prerequisite for normal WAV/AIFF/FLAC folder measurement or manifest-based
library measurement. Those paths use the audio files and their CSV/JSON mapping
directly; the CLI imports the Kontakt module only when `--kontakt-map` is
explicitly supplied.

This Python reference CLI does not parse Kontakt `.nki`, `.nkm`, `.nkb`,
or `.nkx` instrument/library containers. It can read standalone `.ncw` audio
files only through the ordinary `--input-dir` folder workflow, using the
separate bounded block decoder in `tools/ncw_stream.py`. That decoder accepts
only the documented standalone-file subset and writes a temporary float64
memory map with a 4 GiB decoded-output ceiling. NCW is not accepted by JSON
manifest/event/microphone measurement or the Kontakt `--kontakt-map` zone
transformation. An NKA zone map that references NCW still needs a unique,
authorized same-basename WAV/AIFF/FLAC/CAF/AU export for that transformation.

For a library that permits sample export, use Kontakt's **Collect Samples /
Batch Compress** feature and choose **Uncompressed WAV / AIF** as the destination
sample format. Then select the exported audio folder below. If a library is
copy-protected or its license does not permit extraction, this conversion may
not be available; do not attempt to bypass those restrictions.

An alternative is to load the instrument in Kontakt and render isolated notes
through Kontakt to WAV/AIFF in a DAW. Keep one file per key/velocity profile,
preserve the complete attack and natural decay, avoid added effects, and provide
a mapping CSV when filenames do not identify the MIDI key and layer. This
rendered-audio path also works when Kontakt's internal sample assets cannot be
exported, provided you are authorized to render the instrument.

## Run

### Host progress reporting

The Windows Standalone and VST3 hosts open a dedicated native measurement progress window. The worker can publish atomic JSON snapshots with `--progress-file PATH`. Snapshots report the current stage and file, MIDI key/velocity, completed and total profiles, success/failure counts, elapsed time, estimated remaining time, and the latest diagnostic. The native window polls this small status file; it does not perform analysis or block the audio callback.

Example:

```powershell
python -m measurement_engine.cli --input-dir .\\MyPianoSamples --output .\\Presets\\Warm-Upright.fmpreset --progress-file .\\Presets\\Warm-Upright.fmpreset.progress.json
```

The Python reference CLI can emit this same status format for legacy comparison
runs. The shipped hosts launch the native C++ worker, which writes the status
snapshots consumed by the native progress window; this Python module is not
part of the packaged Standalone/VST3 runtime.

Install the core measurement dependencies once:

```powershell
python -m pip install -r requirements-measurement.txt
```

This core file contains NumPy and SoundFile only. Ordinary WAV/AIFF/FLAC folder
measurement and JSON-manifest measurement do not need Kontakt, KSP, NKA, or
SciPy. SciPy is isolated in the optional `requirements-kontakt.txt` file and is
needed only for pitch-rate conversion when `--kontakt-map` is explicitly used.

Then:

```powershell
python -m measurement_engine.cli --input-dir .\\MyPianoSamples --mapping .\\sample-map.csv --output .\\Presets\\Warm-Upright.fmpreset --name "Warm Upright" --body-modes .\\MetaPianoBodyModes.json
```

When the source filenames follow a supported convention, omit `--mapping`.

The shipped application's Measurement menu does not run this Python CLI; it
runs the native C++ measurement worker outside the real-time render callback.
For reference-only CLI use, this command accepts `--workers N` (zero selects a RAM-aware automatic count;
one forces serial mode). CPU-heavy note analysis uses a bounded process pool
with at most two queued tasks per worker. Automatic concurrency is capped at
eight and reduced for large source files. Manifest loading retains paths and streaming SHA-256 hashes, not all source PCM payloads. Note, event and paired-microphone analysis use temporary file-backed float64 maps and chunked statistics rather than retaining complete decoded waveforms in RAM. The generated preset is loaded independently; the factory measured
piano remains unchanged and can be restored from the same menu.

## Preset format

`.fmpreset` is a little-endian parameter container. The note-only measurement
CLI writes version 3, which adds variable velocity profiles (1–127 distinct
velocity values per key) to the expanded 0.25x–65.0x partial-frequency ratio
range. Manifest-based multi-microphone/event measurement writes version 4.
Version 4 embeds the event-take count and microphone-profile count, then
stores each event's measured onset delay, envelope, per-band decay/gain/pan,
and modal resonances, followed by each microphone's identity, position,
distance, direction, relative delay, gain and transfer curve. Readers preserve
version-1 through version-4 compatibility; version 1 retains its historical
32.0x partial-ratio ceiling. Older plug-in builds reject newer signatures
instead of loading a file and silently truncating unsupported values.

The container records the measurement dimensions, preset label, body-mode
metadata, sparse note/velocity profiles, event models and microphone models.
Each note profile contains measured tuning, partials, phase,
amplitude/frequency/stereo trajectories, envelopes, residual-noise bands,
unison phase/split data, decay estimates and body excitation. Event models
contain numeric parameters only; source event recordings and microphone
captures are never embedded as audio. The unmeasured note/velocity pairs keep
factory tuning, partial, envelope and noise parameters. If a custom preset
uses a different global body-mode set, body excitation is disabled for those
unmeasured pairs rather than applying factory excitation coefficients to
incompatible custom mode frequencies.

## High-precision sample analysis

The measurement worker reads source audio as float64 and keeps the file's
native sample rate (22.05–192 kHz). It supports mono/stereo WAV/WAVE,
RF64, Wave64, AIFF/AIFF-C, FLAC, CAF and AU.
For stereo input, the analysis signal is selected from mid, side, left, and
right according to measured energy. This avoids losing a valid signal when
left/right happen to be close to opposite polarity. Left/right channels are
still analyzed separately for stereo balance, width, and residual-noise pan.

The stable fundamental and each detected stable partial are refined from the
coarse FFT peak with a bounded time-domain DFT search. Partial-frequency
correction is propagated through the measured time trajectory, while direct
complex-DFT phase estimation records the initial sine phase at note onset.
The JSON report includes source subtype, channel choice, RMS per channel,
clipping fraction, DC offset, spectral centroid/flatness, FFT-bin spacing,
frequency-refinement statistics, partial coverage, and decay-fit coverage.
Capture warnings are advisory and do not change the established 2x precision
regression requirements.

For best results, capture isolated monophonic notes at every intended key and
velocity layer, with unprocessed attack and complete natural decay. The factory reference bank remains a pitched 88-key/four-velocity
model with 128 partial slots, ten residual-noise bands, and 24 resonant body
modes. User libraries measured through the manifest workflow are not limited
to four layers: they preserve up to 127 distinct velocity profiles per key,
many independent event takes, and up to 64 microphone profiles. The synthesis
engine and analysis rules remain the same for factory and custom libraries.
The analyzer does not infer missing keys/velocities, separate arbitrary
polyphonic mixes, or reconstruct unknown room/microphone processing exactly. Multichannel surround sources
must be rendered or downmixed to a documented mono/stereo source before
measurement. A source file's high bit depth alone cannot recover information
that was not captured; the worker reports clipping, channel, and fit warnings
so questionable source material is not presented as a complete measurement.

High-inharmonicity material receives an additional stiffness-aware spectral
pass. The analyzer estimates the stiff-string coefficient from low-order
partials and uses that estimate to position higher-order partial searches;
each detected partial is still independently refined with the time-domain
DFT. The current parameter bank preserves measured partial-frequency ratios
from 0.25x to 65.0x of the corresponding harmonic slot and stiff-string
coefficients up to 0.25. The 65.0x ceiling covers the theoretical ratio of
approximately 64.006x at partial 128 for a stiff-string coefficient of 0.25.
Factory-header generation and Python preset writing share one range definition;
the C++ loader and note-profile interpolation use the same supported range.
The runtime continues to read legacy version-1 presets with the historical
32.0x ceiling; older plug-in builds reject version-2 presets rather than
silently truncating them. Frequencies above the synthesis engine's audible
partial limit are not rendered. This is designed to retain strongly stretched
string and some struck-bar resonances; arbitrary non-harmonic spectra still
need enough separable spectral peaks and may not fit this model.

The sidecar lists the measured inharmonicity, minimum/maximum partial ratio,
and count of ratios outside the former 0.90x–1.10x range. These values make
spectral stretching visible rather than silently compressing it into a nearly
harmonic model.


## Kontakt KSP zone map

Kontakt instruments can be measured using a zone map exported by `kontakt/PURE_PIANO_KONTAKT_ZONE_EXPORTER.ksp`. Load the script in Kontakt, press its export button, then choose the resulting `.nka` map and the folder containing authorized WAV/AIF/AIFF audio in PURE PIANO. The CLI accepts the same input through `--kontakt-map`.

Each zone's key range is expanded across MIDI 21–108, with the velocity span represented by its midpoint. Root-key pitch and zone tune, volume and pan are applied to a temporary analysis copy before the shared analyzer runs. Overlapping zones (including round-robin alternatives) are measured as separate takes and median-aggregated into one key/velocity profile. The sidecar preserves each take's zone, group, fade, sample marker, loop and source-hash metadata.

The KSP file exports mapping metadata only; it never extracts audio. Kontakt zone-map transformation uses a 256 MiB total decoded-source cache, rejects any individual decoded source above 128 MiB, and caps each pitch-transformed float64 analysis copy at 256 MiB before resampling. The temporary zone-analysis WAV set is also capped at 4 GiB total per map run. Oversized zones fail with an actionable message rather than creating unbounded in-memory copies. Playback-bank writing independently resolves and checks every sample path against the selected sample root, including symlinks. It refuses to overwrite an existing `.kontaktbank`; failure cleanup removes only a bank file created by the current run. Zone-map manifest, acoustic sidecar and report JSON are streamed to disk, and the sidecar checksum is calculated in bounded chunks. The ordinary folder-measurement path can read authorized WAV/AIF/AIFF and the conservative standalone NCW subset described above. The separate Kontakt zone-map transformation still requires SoundFile-readable WAV/AIFF/FLAC/CAF/AU audio; an NCW reference is resolved to a unique same-basename exported audio file when present, otherwise it is rejected with an export/render diagnostic. The tool does not parse NKI/NKM/NKB/NKX instrument/library containers or bypass protection. In addition to the parameter-only `.fmpreset`, the Kontakt workflow emits a same-stem `.kontaktbank` containing lossless mono/stereo source PCM and Zone playback data. PURE PIANO's optional Kontakt playback layer supports ordered Cycle Round Robin classes, key/velocity fade blending, sample start/end markers, CC1-controlled Sample Start modulation, loop modes 1–4, loop repeat counts/tuning, and microsecond loop crossfades. The VST3 state serializes both files' contents.

This is not yet bit-identical Kontakt emulation: the runtime uses its own equal-power fade law, supports the first active loop per zone, and does not import random-cycle or other group-start logic, keyswitch/controller conditions, arbitrary modulation routing, group envelopes/effects, or One Shot. The KSP exporter still needs validation inside a live Kontakt installation. See [Kontakt measurement](../docs/KONTAKT_SAMPLE_MEASUREMENT.md).
