# Fmvst Piano

Windows-first measured piano instrument and synthesis engine.

## Current build targets

- **Windows x64 standalone desktop piano app** (native window, audio, MIDI input)
- **Windows x64 VST3 instrument** (Steinberg VST 3 SDK)
- Standalone WAV demo
- Engine, data-restore, installer, and VST3 validator checks

CLAP is not part of this project.

## Standalone Windows app

The standalone app runs without a DAW. It includes an on-screen 88-key keyboard, computer-keyboard playing, Windows MIDI input selection, sustain/soft pedals, and Brightness, Warmth, String Resonance, Room, and Output controls. Audio is sent to the Windows default output device using waveOut at 48 kHz stereo.

Download the `fmvst-piano-standalone-windows` artifact from GitHub Actions, extract it, and launch `Fmvst Piano.exe`. No separate VST host is required. Choose the Windows default audio device before launching.

The standalone currently targets Windows x64. The CI runs its headless renderer self-test before packaging.

## Windows build

Requirements: Visual Studio 2022 C++ workload, CMake 3.25+, Git, and Python 3.8+ with NumPy and SoundFile (`python -m pip install numpy soundfile`). The first configure downloads the pinned Meta Piano v1.0.1 24-bit / 48 kHz WAV release and generates a compact measured parameter bank; keep network access available for that first configure.

```powershell
cmake -S . -B build -A x64 -DFMVST_BUILD_VST3=ON
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure
```

The VST 3 SDK is fetched and pinned to a specific upstream commit. The Windows CI builds the instrument, runs the Steinberg VST3 validator, and uploads `fmvst-piano-windows-vst3` with an installer and uninstaller script.

To install from the VST3 artifact, extract the ZIP and run PowerShell as Administrator in the extracted folder:

```powershell
powershell -ExecutionPolicy Bypass -File .\install_vst3.ps1
```

The installer copies `Fmvst Piano.vst3` to `%CommonProgramFiles%\VST3`. Use `-Force` to replace an existing installation; the previous bundle is kept as a timestamped backup. To uninstall:

```powershell
powershell -ExecutionPolicy Bypass -File .\uninstall_vst3.ps1
```

To build only the standalone demo without fetching the VST 3 SDK:

```powershell
cmake -S . -B build-demo -A x64 -DFMVST_BUILD_VST3=OFF
cmake --build build-demo --config Release --parallel
```

## Instrument controls and MIDI

The VST3 instrument accepts MIDI note-on/note-off for the measured 88-key range (MIDI notes 21–108); notes outside this range are ignored. Sustain pedal (CC64) and soft pedal (CC67) are mapped through VST3 MIDI mapping; corresponding host automation parameters are also available. Direct legacy CC events for all-sound-off (CC120) and all-notes-off (CC123) are handled when a host forwards them. Automatable controls are Brightness, Warmth, String Resonance, Room, Output, Sustain Pedal, and Soft Pedal. Parameter automation is applied at the event's sample offset, and the instrument saves/restores its parameter state.

The first VST3 milestone provides host parameter controls but does not yet include a custom graphical editor. A dedicated piano interface can be added after the plugin is loading and processing reliably in Windows hosts.

## Repository layout

- `src/engine`: measured piano voices, sympathetic resonance, tone controls
- `src/dsp`: effects and SIMD helpers
- `src/data/encoded`: compact, ordered Base64 archive chunks and manifest
- `vst3`: Windows VST3 wrapper
- `standalone`: native Windows desktop app
- `tests`: engine and data-restore smoke tests
- `tools`: VST3 install scripts, data restore, package, analysis, and WAV validation scripts

## Meta Piano measurement data

The previous piano measurement bank has been replaced by **Meta Piano v1.0.1**, a CC0 felt-damped upright piano. The source contains 352 stereo WAV masters covering all 88 keys (MIDI 21–108) and four velocity layers, supplied as 24-bit / 48 kHz PCM.

- `tools/generate_meta_piano_data.py` verifies the source release SHA-256 manifest and measures key/layer pitch, inharmonicity, 32 partials, two-stage partial decay, attack, noise-band energy, stereo balance, and common spectral-residual body modes.
- `src/engine/DataInterface.h` exposes the generated bank through `PianoModel`; the DSP code does not depend on the source archive layout.
- CMake generates `MetaPianoData.h` in the build directory. The original WAV archive and generated bank are not committed to the repository.
- The 10 body modes are identified from the aggregate mid-register spectral residual. Their decay constants are seeded from measured note decay, so they are model parameters rather than isolated laboratory measurements of the soundboard.
- The SFZ reference uses an 800 ms note-off fade below MIDI 90 and undamped one-shot playback from MIDI 90 upward. This project models that behaviour in the additive engine; the source does not include separate key-release, damper-noise, or pedal-transition recordings.

To prepare the bank manually (for an offline build), download the `meta-open-sound-meta-piano-wav.zip` asset from the `meta-piano-v1.0.1` release, then run:

```powershell
python -m pip install numpy soundfile
python tools/generate_meta_piano_data.py --input .\meta-open-sound-meta-piano-wav.zip --output .\build\generated-data\MetaPianoData.h --report .\build\generated-data\MetaPianoData.provenance.json
```

The Windows CI performs this generation from the pinned source release before building the standalone and VST3 targets and uploads the generated measured parameter bank separately.

## Licensing note

The VST 3 SDK is provided under the MIT license by Steinberg. The original Fmvst-Piano source/data license still needs confirmation before redistribution. Keep the original attribution and license notices with the project.
