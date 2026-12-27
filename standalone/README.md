# PURE PIANO — Standalone for Windows

This is the independent desktop piano app. It does not require a DAW or VST host.

## Run

Double-click `PURE PIANO.exe`.

## Integrated interface

The standalone uses one dark, high-contrast interface for device setup, performance, and sound shaping:

- The top setup panel groups MIDI input, audio output device, sample rate, buffer block size, refresh, and the live audio latency/CPU readout.
- Device and format selectors use the same custom dark styling as the rest of the app. The sample-rate list only shows formats accepted by the selected Windows output device.
- The performance guide sits beside the tone-shaping panel, while the full 88-key keyboard remains available across the bottom of the window.
- Brightness, Warmth, String Resonance, Room, Output, Sustain depth, and Soft pedal stay part of the same instrument view.

The built-in parametric instrument is a pure synthesis engine: its factory tone is generated from oscillators, shaped noise excitation and resonant filters using the precomputed acoustic parameter bank; it does not require or stream PCM samples or wavetables. Kontakt zone playback is an optional companion path: when a measured `.fmpreset` has a same-stem `.kontaktbank` beside it, the runtime can play the authorized PCM zones. Without that companion bank, the parametric synth remains the playback engine.

## Playing

- Click the on-screen 88-key piano.
- Use the computer keyboard: `Z` through `M` for the lower row and `Q` through `P` for the upper row.
- Connect a MIDI keyboard, then select it in the MIDI INPUT list.
- Adjust Sustain depth from 0–100% for half-pedal control; Space temporarily presses the pedal fully.
- Use the Soft pedal checkbox.
- Adjust Brightness, Warmth, String Resonance, Room, and Output.

## Measurement engine and measured tone presets

The **Measurement** menu contains **Measure sample library...**. It opens the modern Windows folder picker with Quick Access, an address bar, and the last-used library location remembered for the next import. A measurement preview shows the selected folder, the number of supported audio files found, and the mapping that will be used before the analysis starts. A single root-level `.sfz` is selected automatically; if several are present, choose the intended one. Folders without SFZ metadata use MIDI-note inference from filenames by default, so no extra map dialog interrupts the normal workflow. Choose **Choose a mapping file...** in the preview only when you need to override detection with a CSV, SFZ, or Kontakt NKA map. The preset save dialog opens in the library folder and suggests a filename based on the folder name. The **Presets** menu lets you load a saved `.fmpreset` or restore the built-in factory piano. Measurement runs in the bundled native C++ `pure_piano_measurement_cli.exe` worker, outside the real-time audio callback. The worker provides bounded-memory decoding, live progress and cooperative cancellation for filename/CSV mapping, static SFZ, the documented KSP-exported Kontakt zone map, and JSON-manifest event/microphone analysis. The installed Standalone does not need Python, pip, NumPy, SoundFile, or SciPy.

For each source file, provide one isolated note recording with its full attack and decay. Lossless WAV/WAVE, RF64/W64, AIFF/AIFF-C, FLAC, CAF and AU audio is accepted at 22.05–192 kHz, mono or stereo. Dry, unlooped recordings are preferred. The engine maps MIDI 21–108 and up to four velocity layers per key. It recognizes names such as `INSPiano_Vel01_C3_01.wav`, `C3_vel80.wav`, `C3_layer3.wav` and `MIDI60_vel80.wav`. For SFZ libraries, one root-level .sfz map is selected automatically from the folder and no CSV or mapping dialog is needed. When several root-level maps are present, choose the intended SFZ in the SFZ-first picker. The map supplies sample paths, root keys, key ranges and velocity ranges. Static SFZ zones are expanded using their playback pitch/tune/volume/offset settings. Dynamic round-robin, sequence, random and switch mappings must be flattened first. For ordinary audio folders without SFZ metadata or inferable filenames, a CSV with columns file,midi,velocity (or layer) remains optional; a template is included in measurement_engine/sample-map-template.csv. A complete 88-key map and four layers provide the best coverage, but sparse collections can be measured too. Unmeasured key/layer profiles retain factory tuning, partial, envelope and noise parameters. When the preset has its own body-mode frequencies, body excitation is enabled only for profiles measured into that preset so factory coefficients are not applied to incompatible modal frequencies.

No Python installation or package setup is required for the installed Standalone. The native worker validates supported source encodings and writes the measured synthesis parameters (partials, tuning, envelopes, residual-noise bands, stereo curves, decay and body-mode data), not the source PCM recordings. A JSON sidecar contains source names, SHA-256 hashes, key/velocity coverage and measurement summary. Note-only measurements retain FMVSTP3; manifest-based event/microphone data uses FMVSTP4. Presets are independent files; creating or loading one never overwrites the factory data.

The generated `.fmpreset` stores the measured synthesis parameters (partials, tuning, envelopes, residual-noise bands, stereo curves, decay and body-mode data), not the source PCM recordings. A JSON sidecar contains source names, SHA-256 hashes, key/velocity coverage and measurement summary. Presets are independent files; creating or loading one never overwrites the factory data.

### Optional SFZ and Kontakt pitch mapping

Static SFZ maps can be selected directly from the Measurement menu; their sample paths, root keys, key ranges and velocity ranges replace a separate CSV mapping. The native worker applies the supported static SFZ pitch/tune transforms and imports Kontakt zone metadata from a KSP-exported NKA map without SciPy or another Python dependency. Dynamic SFZ round-robin, sequence, random and switch behavior must be flattened before measurement.

Kontakt instrument files such as .nki are not parsed. Load the included KSP script `kontakt/PURE_PIANO_KONTAKT_ZONE_EXPORTER.ksp` in Kontakt and export an optional `.nka` zone map. The map imports zone metadata only; it does not extract audio. Provide authorized lossless WAV/AIFF/FLAC/CAF/AU sources for the mapped zones. A map that references NCW must have a unique same-basename authorized audio export; standalone NCW decoding is a separate no-map folder workflow and supports only the validated subset. The `.fmpreset` stores the measured parametric synthesis model, while the same-stem `.kontaktbank` preserves authorized PCM zones and mappings for optional companion playback. The runtime playback layer supports ordered Cycle Round Robin classes, root-key/tuning playback, key/velocity fades, sample start/end markers, normalized MIDI CC1 Sample Start, loop modes 1–4, repeat counts/tuning and microsecond loop crossfades. It uses PURE PIANO's equal-power fades and linear PCM interpolation, not Kontakt's proprietary implementation, and renders only the first active loop per zone. Random Cycle and other group-start conditions, keyswitch/controller logic, arbitrary modulation routing, group envelopes/effects, and One Shot are not imported. The KSP exporter still needs validation inside the target Kontakt installation; library protection is never bypassed. See the Kontakt measurement guide.


See [`measurement_engine/README.md`](../measurement_engine/README.md) for the separate Python reference/developer CLI; it is not used by the shipped Standalone.

## Audio output

The standalone provides a single driver selector and a device selector. The available driver choices depend on the Windows audio host APIs built into the app and the drivers installed on the computer:

- **WinMM** is the compatibility path. It enumerates Windows Multimedia (waveOut) outputs, queries accepted stereo 16-bit PCM rates, and queues two app render blocks to reduce the compatibility-path output queue.
- **WASAPI Shared** uses the Windows audio engine and allows shared-mode format conversion. It is the recommended general-purpose Windows option and the first-launch default when the host API is available.
- **WASAPI Exclusive** opens the selected endpoint in exclusive mode with an explicit PCM format. The Windows endpoint must accept the selected sample rate and format; other applications may be unable to use the endpoint while the stream is open.
- **ASIO** appears only in builds configured with -DFMVST_ENABLE_ASIO=ON and when a working ASIO driver is installed. The rate selector tests the selected driver/device, and the buffer selector queries and validates the driver's legal minimum, maximum, preferred size, and granularity. If the driver cannot report legal choices, the app uses the driver's default buffer instead of guessing sizes. ASIO is intentionally disabled in the default build.

Use **REFRESH** after connecting or disconnecting an output device or changing the installed driver set. Format lists are rebuilt for the selected driver/device pair; unsupported rates are not offered.

The **BUFFER** value is the application callback/render block, not necessarily the hardware buffer. For ASIO, the application offers legal sizes reported by the driver. For WASAPI, the app uses the selected callback block and also displays the host buffer size when the host API reports it. The live readout includes the application/host buffer sizes, PortAudio-reported output latency, host callback CPU load, and accumulated output underflows when available. PortAudio output latency is not a measured round-trip latency and does not replace a loopback measurement.

Changing the driver, output, rate, or block safely stops and reopens the stream. The app detects a PortAudio stream that stops after an endpoint/driver failure and asks the user to refresh or select another output. Output underflow events are counted and shown in the status line for diagnosis. The WinMM render worker requests the Windows MMCSS **Pro Audio** task profile and high multimedia-thread priority; if that profile cannot be registered, it falls back to `THREAD_PRIORITY_ABOVE_NORMAL` instead of forcing the process or UI thread to high priority. WASAPI Shared and Exclusive streams also request MMCSS **Pro Audio** scheduling. Shared mode first tries the Windows 10+ `IAudioClient3` path to request an engine period exactly matching the application callback block (128 frames for the 96 kHz profile), but only when the selected endpoint supports that format and period. If the interface, format, or exact period is unavailable, the PortAudio backend falls back to its existing Shared-mode initialization and Windows PCM auto-conversion. Exclusive mode requests the device-minimum event period. On a first launch, the app tries **96 kHz / 128 samples** for WASAPI, **48 kHz / 128 samples** for ASIO, and **48 kHz / 256 samples with two queued blocks** for WinMM. Each path falls back to formats accepted by the selected endpoint when its preferred combination is unavailable. The live readout deliberately separates the 128-sample application callback from the WASAPI host-buffer size: Shared mode may use a larger host period imposed by the Windows audio engine or endpoint driver, and 96 kHz app processing may be converted to the current Windows mix format. The Windows backend self-test also tries a real WASAPI Shared stream at 96 kHz / 128 frames when an endpoint advertises support, rendering an eight-note chord while monitoring fixed callback sizes and output underflows. It writes a short report that records whether the endpoint probe passed, failed, or was skipped, along with the negotiated client rate, callback frame range, host output buffer size, callback count, and underflow count. Select WASAPI Exclusive when a device supports a native 96 kHz / 128-frame hardware period and exclusive access is acceptable. The bounded MIDI/UI command queue never blocks the audio callback; if the queue overflows, the renderer releases all active voices and drops the ambiguous backlog to prevent stuck notes. The selected driver, device name, sample rate, and application block size are saved to %APPDATA%\\PURE PIANO\\settings.ini and restored on the next launch. If a saved driver or device is unavailable, the app falls back to an available compatible driver/device.

## Polyphony and multi-core rendering

The standalone supports up to **128 simultaneous notes**. During engine preparation it creates a fixed render pool sized to the available logical processors, capped at sixteen total render lanes (the PortAudio/WinMM render thread participates as lane one). With 24 or more active voices and render blocks of at least 128 frames, active voice slots are compacted into a preallocated list and active voices are interleaved across sixteen pitch-spread groups so each batch includes a wide keyboard range; the callback renders an equal fixed share while worker lanes dynamically claim remaining jobs eight at a time from a lock-free atomic work index. Each lane writes to its own preallocated mix buffer; the main render thread combines those buffers before sympathetic resonance, reverb, and PCM conversion. Below the threshold, rendering stays serial to avoid scheduling overhead. Steady-state oscillator frequency/stereo coefficients are refreshed every 96 samples at low polyphony and every 128 samples at 64+ active voices. Active pitch glides always return to 32-sample refreshes. Envelope, noise, and SIMD audio kernels keep their original sample and 32-frame cadence. Render buffers up to 2048 frames are dispatched to the worker pool once per PortAudio callback, avoiding repeated worker wake/wait barriers inside 128-, 256-, 512-, or 1024-frame callbacks. No worker threads are created or destroyed in the audio callback. Worker threads request MMCSS Pro Audio scheduling, with a thread-priority fallback when the profile is unavailable. The VST3 target supports the same 128-voice polyphony limit but relies on the host's process-thread scheduling rather than spawning a private pool per plug-in instance.

The Windows audio backend self-test compares the 128-voice parallel renderer with the serial reference at 96 kHz / 128 frames, checks serial fallback at 64 frames, verifies sparse 32-voice scheduling and a forced 16-lane pool, and requires output differences to stay within four PCM quantization units. The engine test bounds 96-sample and high-polyphony refresh candidates of 128/160/192 samples against the original 32-sample cadence across bass, middle, and upper registers, and verifies that pitch glide preserves the fast update path. The renderer test also measures 128-voice jitter and PCM clipping at 128, 256, 512, and 1024 callback frames, and repeats 1024 frames with a forced 16-lane pool. It requires one worker dispatch per callback for these block sizes.

### Building with ASIO

WASAPI Shared, WASAPI Exclusive, and WinMM are enabled in the default Windows standalone build. To compile the optional ASIO host API, configure with:

```powershell
cmake -B build -DFMVST_BUILD_STANDALONE=ON -DFMVST_BUILD_VST3=ON -DFMVST_ENABLE_ASIO=ON
cmake --build build --config Release --parallel 2
```

CMake downloads the Steinberg ASIO SDK for the build when it is not already installed in a CMake search path. The ASIO SDK is not included in the repository or packaged app. Before distributing an ASIO-enabled application, the developer must complete Steinberg's applicable ASIO licensing agreement. Keep FMVST_ENABLE_ASIO=OFF for builds intended for distribution until that approval is in place.


The VST3 audio device and buffer are controlled by the host application; these selectors apply only to the standalone app.

The standalone currently supports Windows x64. It shares the measured piano voice engine and DSP with the VST3 build.
## Interface layout

The standalone opens in a fixed **800 × 600 client area**. The compact interface keeps MIDI selection and output status in the header, all audio routing and buffer options in one panel, six performance/tone controls in a two-column grid, and the complete 88-key playing surface along the bottom edge. Audio device, rate, and buffer selections remain independently configurable and are saved between launches.

