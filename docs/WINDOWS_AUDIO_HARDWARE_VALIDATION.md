# Windows audio hardware validation

This checklist is for measurements on the actual Windows PC and audio interface intended for use. GitHub-hosted CI can validate builds and run offline renderer stress tests, but it cannot establish how a particular endpoint, driver, or DAW behaves.

## Record the test environment

Capture these details for every test session:

- Windows edition/build and update level.
- CPU model, logical processor count, and power mode.
- Audio interface/device name, hardware revision if known, and driver version.
- Driver mode: WASAPI Shared, WASAPI Exclusive, or ASIO.
- Selected device, client sample rate, application callback block, and host buffer when reported.
- Other software using the endpoint, especially for Exclusive mode.

Do not describe PortAudio's reported output latency as round-trip latency. A real round-trip result requires a physical or electrical loopback measurement with a known capture path.

## Run the built-in endpoint probe

From PowerShell in the folder containing `PURE PIANO.exe`, run:

```powershell
& '.\PURE PIANO.exe' --audio-backend-self-test
Get-Content .\wasapi-96k-128-probe.txt
```

The probe checks whether a WASAPI stereo endpoint accepts a 96 kHz Shared-mode stream with a 128-frame application callback. When an eligible endpoint is present, it renders an eight-note chord for approximately 500 ms and records:

- negotiated client sample rate;
- observed application callback frame range;
- host output buffer size when the query is supported;
- callback count and output-underflow count;
- whether the stream remained active and passed the probe.

A `SKIPPED` result means the endpoint or requested format was not available to that process. It is not a successful hardware stability test. A `FAIL` result needs investigation before relying on that configuration.

This probe is deliberately narrow: it exercises WASAPI Shared, not Exclusive or ASIO, and it does not test 128 simultaneous voices.

## Manual WASAPI Shared test

1. Launch the standalone app and select **WASAPI Shared**.
2. Select the intended stereo output endpoint.
3. Select 96 kHz and a 128-frame application block when offered. If the endpoint does not support that combination, record the nearest supported format rather than claiming a 96 kHz / 128-frame result.
4. Start audio and play a sustained chord, then play a representative passage with repeated notes, velocity changes, sustain and half-pedal transitions.
5. The app resets its callback underflow counter when the stream starts. Observe the status line for **output underruns**; it updates with the count when an underflow is reported. Record the final displayed count. If no underrun message appears, record `no underrun reported` rather than assuming the UI displayed a numeric zero.
6. The live readout now reports PortAudio CPU load and underflow count. Record those values alongside the actual output latency. If the 128-frame profile produces any underruns or audible glitches on this machine, repeat at 256, 512, and 1024 frames; larger blocks trade latency for more scheduling margin.
7. Repeat for at least 10 minutes at the settings intended for normal use. Note clicks, dropouts, stuck notes, stream restarts, and endpoint changes.

In Shared mode Windows may convert the stream to the system mix format and may impose a host period larger than the application callback. Record both values when shown; do not treat the 128-frame application block as proof that the hardware itself is running at 256 frames.

## Manual WASAPI Exclusive test

1. Close applications that may already own the endpoint.
2. Select **WASAPI Exclusive** and choose a format explicitly supported by the selected endpoint.
3. Start with a conservative block size, then reduce it only after stable playback.
4. Repeat the chord, repeated-note, pedal, and 10-minute stability tests.
5. Confirm that other applications losing access to the endpoint while the stream is active is expected Exclusive-mode behavior.
6. Record the exact rate and application/host buffer values; note any format-open or stream-start errors.

Exclusive mode asks the device for an explicit format and does not provide Shared-mode automatic conversion. A rate not natively supported by the endpoint should not be represented as a successful test.

## Optional ASIO test

ASIO appears only in builds configured with `-DFMVST_ENABLE_ASIO=ON` and only when a working ASIO driver is installed. Distribution of an ASIO-enabled build requires the applicable Steinberg licensing agreement.

1. Select the intended ASIO driver and endpoint.
2. Choose only buffer sizes reported as legal by the driver. Do not infer or force an arbitrary buffer size.
3. Repeat the same sustained-chord, repeated-note, pedal, and 10-minute tests.
4. Record driver-reported sample rate and buffer size, underflow/dropout reports, and any device-control-panel changes.

## Separate offline renderer test from device test

Run the standalone's `--self-test` on the target PC to exercise the synthetic renderer, including its 128-voice serial/parallel comparison and timing diagnostics. This is an offline render test: it does not open the selected device and does not measure device underflows.

The offline renderer stress sweep now includes 128, 256, 512, and 1024-frame callbacks at 96 kHz and records mean/p95/maximum render time and callback-budget misses for 128 simultaneous voices. These are hosted/offline timings, not physical output measurements. The 128-voice stress fixture creates 128 active voice slots, including notes distributed across MIDI channels. A normal eight-note hardware chord or an ordinary keyboard passage is not equivalent to that load. A full 128-voice device test requires a MIDI event source capable of injecting 128 overlapping note events; record the event generator and routing used. Do not infer 128-voice device stability from the offline test alone.

### Generate a repeatable 128-note MIDI fixture for the VST3 hardware path

Generate a Standard MIDI File without installing extra Python packages:

```powershell
python tools/generate_128_voice_midi.py --output .\128-voice-stress.mid --duration-bars 300 --velocity 92
```

The file sends 128 note-ons at the same tick: eight pitches (MIDI 36–43) on each of the sixteen MIDI channels. All 128 matching note-offs are sent after the requested duration. At the file's 120 BPM / 4/4 tempo, 300 bars holds the full 128-note workload for ten minutes.

Import the MIDI file onto a track hosting PURE PIANO VST3. Configure the DAW to preserve all sixteen MIDI channels and route them to the instrument; do not force every event onto a single channel. Play the full file through the physical output device and record the driver, buffers, underflows, audible artifacts, and loopback result. The fixture exercises the VST3 host's actual audio path, but still does not test the standalone app's separate MIDI-input path.

## Measurement record

Copy and fill one record for each driver/buffer configuration.

| Field | Result |
|---|---|
| Date/time | |
| Windows build | |
| CPU / logical processors | |
| Audio device / interface | |
| Driver name and version | |
| Driver mode | |
| Client sample rate | |
| Application callback frames | |
| Host output buffer frames (if reported) | |
| PortAudio reported output latency (if available) | |\n| Live PortAudio CPU load | |
| Physical loopback round-trip latency (if measured) | |
| Start underflow count | |
| End underflow count | |
| Test duration | |
| MIDI workload / voice count | |
| Audible clicks/dropouts/stuck notes | |
| Stream restart or device disconnect | |
| Probe report / log location | |

## Acceptance notes

- A clean 8-note WASAPI Shared probe confirms only that the selected endpoint opened and sustained that short probe without reported underflows.
- For a configuration intended for low-latency use, require zero reported output underruns during the representative sustained session and no audible glitches. Repeat after reboot and after endpoint hotplug.
- Record the exact configuration that passed. Do not generalize a pass from one device, driver version, or Windows build to all systems.
- Hosted-runner timing percentiles are telemetry, not a substitute for this test and not a hard real-time guarantee.
- Before treating a clipping count as a defect, capture the intended loudness, note/velocity combination, sample peak and listening result. The 128-note synthetic stress fixture is deliberately extreme and should not be used alone to tune the production master gain or add a limiter.

Related engineering tracking: [Issue #44](https://github.com/yayulabuki-png/op1/issues/44).
