# Install the PURE PIANO VST3


## Embedded editor, measurement and presets

The VST3 now opens the same PURE PIANO control surface as the Windows
standalone: Brightness, Warmth, String Resonance, Room, Output, continuous
Sustain Depth, Soft Pedal, and an on-screen 88-key playing surface. MIDI input
and audio-device selection remain owned by the DAW host.

The **Presets** menu loads a measured `.fmpreset` or restores the factory
piano. The **Measurement** menu analyzes authorized lossless WAV/WAVE, AIFF/AIFC, FLAC, CAF and AU recordings, a conservative experimental subset of standalone NCW audio, and static SFZ sample maps, outside the real-time audio callback. It uses the modern Windows folder picker and remembers the most recent library location. Before launching the worker, a measurement preview lists the folder, a count of supported audio files, and the selected mapping. One root-level SFZ map is selected automatically; when several are present, choose the intended map. Otherwise note names are inferred from filenames without opening a mapping dialog. Use **Choose a mapping file...** in the preview only when you want to override automatic detection with CSV, SFZ, or Kontakt NKA. The preset save dialog opens in the selected library folder with a suggested name based on that folder. SFZ maps already contain sample and key/velocity mapping data, so no CSV mapping file is required. The measurement worker and its Python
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

Static SFZ maps supply their own sample paths, key ranges and velocity ranges, so a separate CSV is not needed. SFZ round-robin, sequence, random-selection and switch maps are not emulated; flatten them to static regions before measurement. NKI/NKM/NKB/NKX instrument and library containers are not imported or decrypted. Standalone NCW audio is supported only when it matches the reader's limited validated signatures and block layouts; unsupported variants are rejected. NCW decoding uses a 4 GiB default output limit and rejects extended header layouts that have not been validated. A Kontakt `.nka` zone map is optional and imports metadata only; it does not extract audio. Load `kontakt/PURE_PIANO_KONTAKT_ZONE_EXPORTER.ksp` inside Kontakt to export the zone map, then provide authorized lossless WAV/AIFF/FLAC/CAF/AU sources for the mapped zones. An `.nka` reference to NCW must resolve to a unique same-basename audio export; direct NCW support applies only to the separate no-map folder workflow.

The measurement worker writes a parameter-only `.fmpreset` and a same-stem `.kontaktbank` containing the authorized source PCM and zone mappings. When both files are present, loading the `.fmpreset` automatically loads its companion bank. The optional runtime playback layer supports ordered Cycle Round Robin classes, root-key/tuning playback, key/velocity fades, sample start/end markers, normalized MIDI CC1 Sample Start offset, loop modes 1–4, repeat counts/tuning, and microsecond loop crossfades. It uses PURE PIANO's equal-power fades and linear PCM interpolation rather than Kontakt's proprietary implementation, and renders only the first active loop per zone. Random Cycle and other group-start conditions, keyswitch/controller logic, arbitrary modulation routing, group envelopes/effects, and One Shot are not imported. The KSP exporter still needs validation inside the target Kontakt installation. The VST3 component state embeds both preset and companion-bank contents so DAW projects retain the selected tone and mapped samples without relying on the original files.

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
