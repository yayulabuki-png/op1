# Fmvst Piano — Standalone for Windows

This is the independent desktop piano app. It does not require a DAW or VST host.

## Run

Double-click `Fmvst Piano.exe`.

Keep `MetaPianoAttackBank.bin` in the same folder as the executable. It contains the measured 24-bit attack waveforms for all 88 keys and four velocity layers; the app loads it once at startup. The additive engine supplies the note tail and resonance.

## Playing

- Click the on-screen 88-key piano.
- Use the computer keyboard: `Z` through `M` for the lower row and `Q` through `P` for the upper row.
- Connect a MIDI keyboard, then select it in the MIDI INPUT list.
- Adjust Sustain depth from 0–100% for half-pedal control; Space temporarily presses the pedal fully.
- Use the Soft pedal checkbox.
- Adjust Brightness, Warmth, String Resonance, Room, and Output.

Audio output uses the Windows waveOut device at 48 kHz stereo. Select the desired output device as the Windows default before launching the app.

The standalone currently supports Windows x64. It shares the measured piano voice engine and DSP with the VST3 build.