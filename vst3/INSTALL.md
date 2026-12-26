# Install the PURE PIANO VST3


## Embedded editor, measurement and presets

The VST3 now opens the same PURE PIANO control surface as the Windows
standalone: Brightness, Warmth, String Resonance, Room, Output, continuous
Sustain Depth, Soft Pedal, and an on-screen 88-key playing surface. MIDI input
and audio-device selection remain owned by the DAW host.

The **Presets** menu loads a measured `.fmpreset` or restores the factory
piano. The **Measurement** menu analyzes authorized lossless WAV/WAVE, AIFF/AIFC, FLAC, CAF and AU recordings
outside the real-time audio callback. The measurement worker and its Python
requirements are bundled under `PURE PIANO.vst3/Contents/Resources`.

To enable measurement, install Python 3.10+ and all measurement dependencies from that
folder:

```powershell
py -3 -m pip install -r ".\\PURE PIANO.vst3\\Contents\\Resources\\requirements-measurement.txt"
```

A Kontakt .nki or .ncw container is not imported or decrypted. Standard WAV/AIFF/FLAC folder measurement works without Kontakt, KSP, an NKA map, or SciPy. For the separate optional Kontakt zone-map workflow, install the extra dependency with `python -m pip install -r "PURE PIANO.vst3/Contents/Resources/requirements-kontakt.txt"`, then use the KSP zone exporter at `kontakt/PURE_PIANO_KONTAKT_ZONE_EXPORTER.ksp` in the extracted VST3 ZIP to create the .nka metadata map. Provide the authorized lossless audio folder separately. See the Kontakt measurement guide.
