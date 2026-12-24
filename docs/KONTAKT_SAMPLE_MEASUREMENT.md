# Measuring Kontakt-exported piano samples

Fmvst's offline measurement engine accepts audio files, not Kontakt's
proprietary instrument/sample containers. It reads authorized WAV/AIFF audio
exported or rendered from Kontakt; it does not directly parse `.nki`, `.nkm`,
`.nkb`, `.nkx`, or `.ncw` files.

## Recommended preparation

1. Open the Kontakt instrument and identify its playable key range and velocity
   zones.
2. For libraries that permit export, use Kontakt's **Collect Samples / Batch
   Compress** feature and select **Uncompressed WAV / AIF** as the destination
   sample format. This is also the supported way to convert Kontakt's NCW
   lossless audio back to an uncompressed audio file.
3. If the library is protected, or its license does not permit extraction,
   render one isolated note at a time from Kontakt into WAV/AIFF using a DAW.
   Do not try to bypass protection or extract protected assets.
4. Keep the audio dry, without reverb, delay, chorus, compression, or other
   processing where possible. Preserve the complete attack and natural decay.
5. Record or maintain the MIDI key and velocity/layer for every exported file.
6. In Fmvst Piano choose **Measurement → Measure WAV/AIFF or Kontakt-exported
   folder...**, select the folder, optionally select a mapping CSV, and save
   the resulting `.fmpreset`.

## Mapping CSV

The CSV uses three columns: `file`, `midi`, and `layer`. The file value may be
a relative path inside the selected folder or a filename. MIDI must be 21–108.
Layer may be 1–4, or a velocity value mapped to one of four nominal layers.

Example:

~~~csv
file,midi,layer
Samples/C3-soft.wav,48,1
Samples/C3-medium.wav,48,2
Samples/C3-hard.wav,48,3
Samples/C3-very-hard.wav,48,4
~~~

A full 88-key / four-layer map gives the best coverage. Sparse maps are allowed;
unmeasured key/layer profiles retain factory tuning, partial, envelope and noise
parameters. If a preset defines its own body-mode frequencies, only measured
profiles excite those modes. The preset sidecar report lists coverage and
source SHA-256 hashes.

## Output and compatibility

The `.fmpreset` file stores only measured synthesis parameters: tuning, partials,
phase, amplitude/frequency/stereo trajectories, envelopes, residual-noise
bands, decay, and body-mode excitation. It does not contain source PCM audio or
a Kontakt instrument. The current version-1 preset reader requires the same
88-key, four-layer, 128-partial parameter layout as this build. Future format
revisions will use a new version identifier rather than silently reinterpreting
old files.

Some Kontakt libraries are copy-protected or restricted by their license.
Kontakt's batch conversion may be unavailable for those libraries. In that
case, only measure audio that you are authorized to render/export.
