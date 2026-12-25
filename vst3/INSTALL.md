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

A Kontakt `.nki` or `.ncw` container is not imported or decrypted. Use the
KSP zone exporter at `kontakt/PURE_PIANO_KONTAKT_ZONE_EXPORTER.ksp` in the
extracted VST3 ZIP to save an `.nka` map, then provide authorized lossless
WAV/AIFF/FLAC audio alongside it. The importer creates a parameter-only
`.fmpreset` and a same-stem `.kontaktbank` containing the authorized source
PCM and zone mappings. When both files are present, loading the `.fmpreset`
automatically loads its companion bank. The playback layer supports ordered
Cycle Round Robin classes, root-key/tuning playback, key/velocity fades,
sample start/end markers, normalized MIDI CC1 Sample Start offset, loop modes
1–4, repeat counts/tuning, and microsecond loop crossfades. It uses PURE
PIANO's equal-power fades and linear PCM interpolation rather than Kontakt's
proprietary implementation, and renders only the first active loop per zone.
Random Cycle and other group-start conditions, keyswitch/controller logic,
arbitrary modulation routing, group envelopes/effects, and One Shot are not
imported. The VST3 component state embeds both preset and companion-bank
contents so DAW projects retain the selected tone and mapped samples without
relying on the original files. The KSP exporter still needs validation inside
the target Kontakt installation.

## Install

1. Extract the VST3 ZIP.
2. Open PowerShell **as Administrator** in the extracted folder.
3. Run:

   ```powershell
   .\\install_vst3.ps1
   ```

The installer copies `PURE PIANO.vst3` to `%CommonProgramFiles%\\VST3`. If that bundle already exists, installation stops rather than overwriting it. To replace an existing copy, run:

```powershell
.\\install_vst3.ps1 -Force
```

The previous bundle is kept in a timestamped backup folder.

## Make the plug-in available in your DAW

Restart the DAW or rescan its VST3 plug-in folders. The host controls audio devices, sample rate, and buffer size for the VST3 instrument; the standalone app's audio selectors do not apply to the plug-in.

## Uninstall

Open PowerShell as Administrator in the extracted package folder and run:

```powershell
.\\uninstall_vst3.ps1
```

The script removes only `PURE PIANO.vst3` from the VST3 destination. PowerShell's `-WhatIf` option previews the removal without changing files.

The package targets Windows x64. The included installer and uninstaller scripts can be inspected before execution.

The package also includes `THIRD_PARTY_NOTICES.md`, which records the licenses and pinned upstream revisions for bundled third-party components and the Meta Piano measurement source.
