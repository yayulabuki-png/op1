# Install the Fmvst Piano VST3


## Embedded editor, measurement and presets

The VST3 now opens the same Fmvst Piano control surface as the Windows
standalone: Brightness, Warmth, String Resonance, Room, Output, continuous
Sustain Depth, Soft Pedal, and an on-screen 88-key playing surface. MIDI input
and audio-device selection remain owned by the DAW host.

The **Presets** menu loads a measured `.fmpreset` or restores the factory
piano. The **Measurement** menu analyzes authorized WAV/AIFF/AIF recordings
outside the real-time audio callback. The measurement worker and its Python
requirements are bundled under `Fmvst Piano.vst3/Contents/Resources`.

To enable measurement, install Python 3.8+ and the two dependencies from that
folder:

```powershell
py -3 -m pip install -r ".\\Fmvst Piano.vst3\\Contents\\Resources\\requirements-measurement.txt"
```

A Kontakt `.nki` or `.ncw` container is not imported directly. Export
uncompressed WAV/AIF through Kontakt when permitted, or render isolated notes
from Kontakt to WAV/AIFF through a DAW and provide the sample mapping CSV.
Measured preset data is embedded in the VST3 component state so DAW projects
retain the selected tone independently of the original preset file.

## Install

1. Extract the VST3 ZIP.
2. Open PowerShell **as Administrator** in the extracted folder.
3. Run:

   ```powershell
   .\\install_vst3.ps1
   ```

The installer copies `Fmvst Piano.vst3` to `%CommonProgramFiles%\\VST3`. If that bundle already exists, installation stops rather than overwriting it. To replace an existing copy, run:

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

The script removes only `Fmvst Piano.vst3` from the VST3 destination. PowerShell's `-WhatIf` option previews the removal without changing files.

The package targets Windows x64. The included installer and uninstaller scripts can be inspected before execution.

The package also includes `THIRD_PARTY_NOTICES.md`, which records the licenses and pinned upstream revisions for bundled third-party components and the Meta Piano measurement source.
