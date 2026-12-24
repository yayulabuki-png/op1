# Install the Fmvst Piano VST3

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
