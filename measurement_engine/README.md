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

Kontakt's NKI/NKM/NKB/NKX/NCW files are Native Instruments formats and are not
parsed by this module. Open the instrument in Kontakt and use Kontakt's
supported sample collection / batch conversion workflow to export or
decompress the underlying samples as WAV/AIFF when the library permits it.
Then select that exported folder and provide a mapping CSV if its filenames
do not encode MIDI key and velocity. Some copy-protected libraries cannot be
batch-converted. For those instruments, render isolated notes from Kontakt to
WAV/AIFF with a DAW, preserving the key and velocity mapping, then measure
those renders. Do not attempt to bypass library protection.

## Run

Install the measurement dependencies once:

```powershell
python -m pip install numpy soundfile
```

Then:

```powershell
python -m measurement_engine.cli --input-dir .\kontakt-export --mapping .\sample-map.csv --output .\Presets\Warm-Upright.fmpreset --name "Warm Upright" --body-modes .\MetaPianoBodyModes.json
```

When the source filenames follow a supported convention, omit `--mapping`.

The app's Measurement menu runs this worker outside the real-time render
callback. The generated preset is loaded independently; the factory measured
piano remains unchanged and can be restored from the same menu.

## Preset format

`.fmpreset` is a versioned little-endian parameter container. It records the
measurement dimensions, preset label, body-mode metadata, and sparse
MIDI/layer profiles. Each note profile contains measured tuning, attack,
envelope, partial amplitude/frequency/stereo trajectories, residual-noise
bands, unison phase/split data, decay estimates, and body excitation. The
Unmeasured note/layer pairs keep factory tuning, partial, envelope and noise
parameters. If a custom preset uses a different global body-mode set, body
excitation is disabled for those unmeasured pairs rather than applying factory
excitation coefficients to incompatible custom mode frequencies.
