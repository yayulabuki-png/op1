# Fmvst Piano Measurement Engine

The measurement engine is a separate offline module. It does not run in the
audio callback and does not modify the factory parameter bank. It converts
user-owned WAV/AIFF note recordings into versioned `.fmpreset` files that
contain measured synthesis parameters only (no PCM audio).

## Input audio

- Supports WAV, AIFF and AIF audio readable by SoundFile/libsndfile.
- Prefer dry, isolated, unlooped single-note recordings with the full attack
  and decay. Stereo is recommended; mono is accepted.
- Supports 22.05–192 kHz mono/stereo input; 44.1 or 48 kHz dry recordings are recommended. Analysis uses the source sample rate.
- The parameter bank supports any captured velocity value from 1–127 and up to 127 distinct velocity profiles per key; it is not limited to four layers. Provide as many independent strikes/velocity steps as the source library contains.
- Filenames may use the Meta Piano convention (with WAV, AIFF or AIF
  extensions), for example INSPiano_Vel01_C3_01.wav, C3_v1.wav, C3_vel80.wav,
  C3_layer3.wav, or MIDI60_vel80.wav.
- For other filename schemes, the basic single-capture CLI can use a CSV with columns file,midi,layer. For a full multi-capture library (multiple microphones and mechanical-event takes), use the JSON manifest workflow below.

## Large multi-microphone / event library

Use a manifest when the source library includes many independent velocity captures, repeated mechanical-event takes (key down/up, hammer, damper, pedal, release, and other non-tonal actions), or multiple microphone models/positions/distances.

Start from library-manifest-template.json. Each note entry identifies MIDI key, actual velocity, microphone ID, and take ID. Event entries identify the event type, optional MIDI/velocity scope, microphone ID, and take ID. The same take ID across microphones lets the analyzer measure the relative microphone transfer. Multiple takes of the same event/MIDI/velocity scope are retained as distinct parameter variants.

Run the manifest measurement:

```powershell
python -m pip install numpy soundfile
python -m measurement_engine.library --input-dir .\MyPianoLibrary --manifest .\MyPianoLibrary\library.json --output .\Presets\MyPiano.fmpreset --name "My Piano"
```

The writer emits format v4 for manifest-based libraries. It embeds note/velocity profiles, event envelopes, per-band decay and stereo-pan parameters, modal event parameters, and microphone metadata/transfer curves in the .fmpreset. It also writes a JSON audit sidecar with source hashes and measurement detail. Neither file contains PCM audio, sample chunks, impulse-response waveforms, or wavetable data. The runtime creates every event and microphone output from the common parametric DSP engine; captured files are measurement inputs only.

For a legacy single-note measurement without event/microphone metadata, the existing CLI remains available and continues to write v3. Runtime readers preserve v1–v3 compatibility, while older plug-in versions reject newer signatures instead of silently discarding unsupported fields.

## Kontakt workflow

Kontakt's `.nki`, `.nkm`, `.nkb`, `.nkx`, and `.ncw` formats are not read
directly by this module. In particular, `.ncw` is Kontakt's own lossless audio
container, not a WAV file with a different extension.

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

Install the measurement dependencies once:

```powershell
python -m pip install numpy soundfile
```

Then:

```powershell
python -m measurement_engine.cli --input-dir .\\kontakt-export --mapping .\\sample-map.csv --output .\\Presets\\Warm-Upright.fmpreset --name "Warm Upright" --body-modes .\\MetaPianoBodyModes.json
```

When the source filenames follow a supported convention, omit `--mapping`.

The app's Measurement menu runs this worker outside the real-time render
callback. The generated preset is loaded independently; the factory measured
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
native sample rate (22.05–192 kHz). It supports mono and stereo WAV/AIFF.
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


## Salamander Grand Piano v3 — Preset 2

The dedicated measurement_engine/salamander.py importer recognizes the original Salamander Grand Piano v3 SFZ layout from [sfzinstruments/SalamanderGrandPiano](https://github.com/sfzinstruments/SalamanderGrandPiano). The upstream instrument is a Yamaha C5 recording by Alexander Holm, with 16 velocity zones, 30 minor-third source-note regions, chromatic release-noise samples, string-resonance releases and sustain-pedal noises. The source recordings are 48 kHz / 24-bit FLAC.

Extract the upstream repository or archive so that its root contains the SFZ file, Data/, and Samples/, then run:

```powershell
py -3 -m pip install -r .\\requirements-measurement.txt
py -3 measurement_engine\\salamander.py --input-dir .\\SalamanderGrandPiano --output .\\Presets\\02-Salamander-Grand.fmpreset --name "Salamander Grand - Preset 2"
```

The importer verifies all 88 key mappings and 16 velocity groups, measures each of the source note recordings once, expands the measured parameter profiles over the SFZ's declared key ranges, and measures release, string-resonance and pedal event recordings. The output is a v4 parameter-only preset with a JSON quality/provenance report. No FLAC/PCM data, wavetables, or sample playback is included in the output.

Source attribution: Salamander Grand Piano v3 by Alexander Holm; SFZ mapping by kinwie; CC BY 3.0. See THIRD_PARTY_NOTICES.md.
