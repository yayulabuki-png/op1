# Fmvst Piano

Windows-first measured piano instrument and synthesis engine.

## Current build targets

- **Windows x64 VST3 instrument** (Steinberg VST 3 SDK)
- Standalone WAV demo
- Engine and measurement-data restore smoke tests

CLAP is not part of this project.

## Windows build

Requirements: Visual Studio 2022 C++ workload, CMake 3.25+, Git, and Python 3.8+.

```powershell
cmake -S . -B build -A x64 -DFMVST_BUILD_VST3=ON
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure
```

The VST 3 SDK is fetched and pinned to a specific upstream commit. The resulting `.vst3` package is produced under the build directory. The Windows GitHub Actions workflow uploads it as `fmvst-piano-windows-vst3`.

To build only the standalone demo without fetching the VST 3 SDK:

```powershell
cmake -S . -B build-demo -A x64 -DFMVST_BUILD_VST3=OFF
cmake --build build-demo --config Release --parallel
```

## Instrument controls and MIDI

The VST3 instrument accepts MIDI note-on/note-off events. Sustain pedal (CC64) and soft pedal (CC67) are mapped through the VST3 MIDI mapping interface; the corresponding host automation parameters are also available. Direct legacy CC events for all-sound-off (CC120) and all-notes-off (CC123) are handled when a host forwards them. Automatable controls are Brightness, Warmth, String Resonance, Room, Output, Sustain Pedal, and Soft Pedal. Parameter automation is applied at the event's sample offset, and the instrument saves/restores its parameter state.

The first VST3 milestone provides host parameter controls but does not yet include a custom graphical editor. A dedicated piano interface can be added after the plugin is loading and processing reliably in Windows hosts.

## Repository layout

- `src/engine`: measured piano voices, sympathetic resonance, tone controls
- `src/dsp`: effects and SIMD helpers
- `src/data/encoded`: compact, ordered Base64 archive chunks and manifest
- `vst3`: Windows VST3 wrapper
- `tests`: engine and data-restore smoke tests
- `tools`: data restore, package, analysis, and WAV validation scripts

## Measurement data

The measurement archive is reconstructed and CRC-checked by `tools/restore_piano_data.py` during CMake configure. The extracted generated headers are build outputs and are not committed.

## Licensing note

The VST 3 SDK is provided under the MIT license by Steinberg. The original Fmvst-Piano source/data license still needs confirmation before redistribution. Keep the original attribution and license notices with the project.
