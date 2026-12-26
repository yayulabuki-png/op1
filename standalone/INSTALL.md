# Install the Windows standalone app

1. Download the `pure-piano-standalone-windows` artifact from the repository's GitHub Actions run, or obtain the standalone ZIP from a release candidate.
2. Extract the ZIP to a folder where your Windows account can read and write files. The standalone app does not use an installer and does not require administrator rights.
3. Start `PURE PIANO.exe`.
4. In the Audio section, select an output device and a format supported by that device. WASAPI Shared is the general-purpose starting point. WASAPI Exclusive requests exclusive access to the endpoint; other applications may not be able to use it while the stream is active.
5. Start with a 512- or 1024-frame application block if you hear dropouts, then try smaller blocks after confirming stable playback. The app's block size and reported output latency are not a measured round-trip latency.
6. Use REFRESH after connecting or disconnecting a device. Audio preferences are saved under `%APPDATA%\\PURE PIANO\\settings.ini`.

The default Windows build includes WinMM, WASAPI Shared, and WASAPI Exclusive. ASIO is not included in the default build; ASIO-enabled builds require a working driver and the applicable Steinberg licensing agreement.


## Optional measurement and preset support

The standalone package includes the offline measurement module. To enable standard lossless-audio measurement, install Python 3.10+ and the core NumPy/SoundFile requirements from the extracted folder:

```powershell
py -3 -m pip install -r .\requirements-measurement.txt
```

Static SFZ pitch mapping and optional Kontakt zone-map conversion use SciPy. Install that optional dependency only when using either workflow:

```powershell
py -3 -m pip install -r .\requirements-kontakt.txt
```

The standard audio-folder and manifest workflows do not require Kontakt, KSP, an NKA file, or SciPy.

The Measurement menu accepts lossless WAV/WAVE, AIFF/AIFC, FLAC, CAF and AU notes, plus a conservative experimental subset of standalone NCW audio. It can also measure static SFZ libraries by selecting the .sfz map directly; the SFZ already carries the key/velocity mapping and does not need a separate CSV. Unsupported NCW signatures or block layouts are rejected. Decoded temporary audio is limited to 4 GiB by default; the decoder also rejects unknown header/table layouts. A Kontakt KSP-exported .nka zone map is optional; it supplies zone mapping metadata but does not extract audio. When using that map, its NCW references must have a unique same-basename WAV/AIF/FLAC/CAF/AU export in the selected folder; direct NCW measurement is a separate no-map workflow. SFZ round-robin, sequence, random-selection and switch layers are not emulated by this measurement path and must be flattened to static regions first. NKI/NKM/NKB/NKX instrument and library containers are not parsed, and library protection is not bypassed. See docs/KONTAKT_SAMPLE_MEASUREMENT.md.

To uninstall, close the app and delete the extracted folder. User audio settings can be removed separately by deleting `%APPDATA%\\PURE PIANO\\settings.ini`.
