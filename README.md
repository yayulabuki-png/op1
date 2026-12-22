# Fmvst Piano

Windows-first measured piano instrument and synthesis engine.

## Current build targets

- **Windows x64 standalone desktop piano app** (native window, audio, MIDI input)
- **Windows x64 VST3 instrument** (Steinberg VST 3 SDK)
- Standalone WAV demo
- Engine, data-restore, installer, and VST3 validator checks

CLAP is not part of this project.

## Standalone Windows app

The standalone app runs without a DAW. It includes an on-screen 88-key keyboard, computer-keyboard playing, Windows MIDI input selection, a 0–100% sustain-depth slider for half-pedal, a soft-pedal toggle, and Brightness, Warmth, String Resonance, Room, and Output controls. Audio is sent to the Windows default output device using waveOut at 48 kHz stereo.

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

- `tools/generate_meta_piano_data.py` verifies the source release and measures all 352 WAVs at native 24-bit / 48 kHz stereo resolution. Each note/layer includes 128 partial slots, measured starting phase, 22 time positions for partial amplitude/frequency/stereo movement from the attack through long decay, per-partial natural decay T20 fits (converted to bounded exponential T60 estimates for pedal response), a 27-point full-note envelope, 10 time-varying residual-noise bands with per-band stereo balance, tuning/inharmonicity, and per-note excitation and stereo balance of 24 shared spectral-residual body modes.
- `src/engine/DataInterface.h` exposes the bank through `PianoModel`. It performs energy-preserving velocity-layer crossfades and time-curve interpolation without coupling the DSP to the archive layout.
- `MetaPianoMeasurements.json` is also emitted as a full, machine-readable per-key/per-velocity dataset, including each partial's primary/secondary phase, amplitude/frequency/stereo curves, noise-band amplitude and stereo curves, note envelope, residual-noise stereo position, soundboard-mode excitation/stereo balance, each note's detectable-partial coverage, per-partial decay-fit point counts and fit/fallback flags, and an RMS calibration factor for the additive sustain. This is the detailed measurement source for future analysis and model revisions.
- `src/engine/PianoVoice.h` follows the measured partial curves and initial phase during playback. The measurement bank now retains both primary and secondary unison phases, signed peak separation and the secondary/primary amplitude ratio, so the additive sustain recreates natural beating with a power-normalized companion oscillator. CC67 widens and strengthens that companion. Measured envelope, stereo-positioned noise bands and body layers are rendered alongside the partial bank; damper release adds three frequency-dependent decay groups.
- MIDI CC64 and the VST3 `Sustain Pedal` automation parameter are treated as continuous 0–127 / 0–100% half-pedal values. Released notes interpolate each partial's own measured decay time between closed and lifted states without resetting the current decay envelope; the 88 sympathetic strings follow the same continuous lift depth with a smoothed transition.
- The hybrid attack layer preserves 400 ms after the measured note-onset of each of the 352 source WAVs as stereo PCM24 in `MetaPianoAttackBank.bin`; its version-2 header also stores each source onset-frame offset. The voice plays this measured waveform through 260 ms, crossfades to the time-varying additive engine between 260–400 ms, and uses the additive model for the long tail, sympathetic strings and room response. Per-key sustain gain is calibrated from measured partial energy near the crossfade midpoint. The additive stereo side/mid energy is also matched to each source recording's measured stereo width, while the raw PCM attack retains its original channel image. The bank is loaded once at startup, not read from disk in the audio callback. Attack clips are resampled to the host rate with four-point cubic interpolation, preserving the original 48 kHz samples exactly at native rate.
- CMake generates `MetaPianoData.h` in the build directory. The original WAV archive and generated bank are not committed to the repository.
- The 24 body poles are selected from the aggregate mid-register spectral residual. Their decay constants are seeded from note-tail measurements, while each key/velocity layer contributes its own measured mode excitation and left/right balance from the residual spectrum. These are synthesis-model estimates, not isolated laboratory measurements of soundboard impulse responses.
- The 88 sympathetic resonators cover the complete MIDI 21–108 keyboard and use measured key tuning, stiffness and note-tail estimates. Sustain-pedal opening/closure now ramps resonator damping and coupling with a 12 ms time constant; key-dependent coupling is precomputed at engine preparation so pedal events do not trigger large measurement-table interpolation on the audio thread. PianoVoice damper release uses precomputed per-partial exponential steps, so the 128 partials and PCM attack share the same sample-accurate decay without repeated per-sample exponential calls.
- The SFZ reference uses an 800 ms note-off fade below MIDI 90 and undamped one-shot playback from MIDI 90 upward. The source does not provide separate key-release, damper-noise, or pedal-transition recordings, so those actions remain modeled rather than falsely labelled as directly measured recordings.

To prepare the bank manually (for an offline build), download the `meta-open-sound-meta-piano-wav.zip` asset from the `meta-piano-v1.0.1` release, then run:

```powershell
python -m pip install numpy soundfile
python tools/generate_meta_piano_data.py --input .\meta-open-sound-meta-piano-wav.zip --output .\build\generated-data\MetaPianoData.h --report .\build\generated-data\MetaPianoData.provenance.json --measurements .\build\generated-data\MetaPianoMeasurements.json --attack-bank .\build\generated-data\MetaPianoAttackBank.bin
```

The Windows CI performs this generation from the pinned source release before building the standalone and VST3 targets and uploads the generated measured parameter bank separately.

## Licensing note

The VST 3 SDK is provided under the MIT license by Steinberg. The original Fmvst-Piano source/data license still needs confirmation before redistribution. Keep the original attribution and license notices with the project.
