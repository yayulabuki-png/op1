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
- For useful keyboard coverage, provide multiple keys and up to four velocity
  layers per key.
- Filenames may use the Meta Piano convention (with WAV, AIFF or AIF
  extensions), for example `INSPiano_Vel01_C3_01.wav`, or `C3_v1.wav`, `C3_vel80.wav`,
  `C3_layer3.wav`, or `MIDI60_vel80.wav`.
- For any other filename scheme, provide a CSV with columns `file,midi,layer`.
  MIDI must be 21–108; layer is 1–4 (or nominal velocity 1–127).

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

`.fmpreset` is a versioned little-endian parameter container. It records the
measurement dimensions, preset label, body-mode metadata, and sparse
MIDI/layer profiles. Each note profile contains measured tuning, partials,
phase, amplitude/frequency/stereo trajectories, envelopes, residual-noise
bands, unison phase/split data, decay estimates, and body excitation. It does
not store the source PCM or Kontakt instrument. The unmeasured note/layer pairs
keep factory tuning, partial, envelope and noise parameters. If a custom preset
uses a different global body-mode set, body excitation is disabled for those
unmeasured pairs rather than applying factory excitation coefficients to
incompatible custom mode frequencies.
