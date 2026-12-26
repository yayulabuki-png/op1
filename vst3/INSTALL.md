# Install the PURE PIANO VST3


## Embedded editor, measurement and presets

The VST3 now opens the same PURE PIANO control surface as the Windows
standalone: Brightness, Warmth, String Resonance, Room, Output, continuous
Sustain Depth, Soft Pedal, and an on-screen 88-key playing surface. MIDI input
and audio-device selection remain owned by the DAW host.

The **Presets** menu loads a measured `.fmpreset` or restores the factory
piano. The **Measurement** menu analyzes authorized lossless WAV/WAVE, AIFF/AIFC, FLAC, CAF and AU recordings, a conservative experimental subset of standalone NCW audio, and static SFZ sample maps selected directly (no CSV mapping file required), outside the real-time audio callback. The measurement worker and its Python
requirements are bundled under `PURE PIANO.vst3/Contents/Resources`.

To enable standard lossless-audio and supported standalone NCW measurement, install Python 3.10+ and the core NumPy/SoundFile dependencies from that folder:

```powershell
py -3 -m pip install -r ".\\PURE PIANO.vst3\\Contents\\Resources\\requirements-measurement.txt"
```

Static SFZ pitch/tune transforms and optional Kontakt zone-map root-key conversion use SciPy. Install the optional dependency from the VST3 resources folder before using either workflow:

```powershell
py -3 -m pip install -r ".\\PURE PIANO.vst3\\Contents\\Resources\\requirements-kontakt.txt"
```

Ordinary lossless-audio and supported standalone NCW folder measurement do not require SciPy, Kontakt, KSP or an NKA map.

Static SFZ maps supply their own sample paths, key ranges and velocity ranges, so a separate CSV is not needed. SFZ round-robin, sequence, random-selection and switch maps are not emulated; flatten them to static regions before measurement. NKI/NKM/NKB/NKX instrument and library containers are not imported or decrypted. Standalone NCW audio is supported only when it matches the reader's limited validated signatures and block layouts; unsupported variants are rejected. NCW decoding uses a 4 GiB default output limit and rejects extended header layouts that have not been validated. With an .nka zone map, provide a SoundFile-readable WAV/AIFF/FLAC/CAF/AU export for every NCW-referenced zone; standalone NCW support applies to the ordinary folder-measurement path without a zone map. Use the
KSP zone exporter at `kontakt/PURE_PIANO_KONTAKT_ZONE_EXPORTER.ksp` in the
extracted VST3 ZIP to save an .nka map, then provide authorized lossless WAV/AIFF/FLAC audio or supported standalone NCW files in no-map folder measurement. The importer measures root-key-transposed zone
takes and retains fades, groups and loops as metadata; round-robin takes are
median-aggregated and are not played as rotating sample variations.
Measured preset data is embedded in the VST3 component state so DAW projects
retain the selected tone independently of the original preset file.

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
