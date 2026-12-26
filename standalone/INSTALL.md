# Install the Windows standalone app

1. Download the `pure-piano-standalone-windows` artifact from the repository's GitHub Actions run, or obtain the standalone ZIP from a release candidate.
2. Extract the ZIP to a folder where your Windows account can read and write files. The standalone app does not use an installer and does not require administrator rights.
3. Start `PURE PIANO.exe`.
4. In the Audio section, select an output device and a format supported by that device. WASAPI Shared is the general-purpose starting point. WASAPI Exclusive requests exclusive access to the endpoint; other applications may not be able to use it while the stream is active.
5. Start with a 512- or 1024-frame application block if you hear dropouts, then try smaller blocks after confirming stable playback. The app's block size and reported output latency are not a measured round-trip latency.
6. Use REFRESH after connecting or disconnecting a device. Audio preferences are saved under `%APPDATA%\\PURE PIANO\\settings.ini`.

The default Windows build includes WinMM, WASAPI Shared, and WASAPI Exclusive. ASIO is not included in the default build; ASIO-enabled builds require a working driver and the applicable Steinberg licensing agreement.


## Optional measurement and preset support

The standalone package includes the offline measurement module. To enable ordinary WAV/AIFF/FLAC measurement, install Python 3.10+ and the core NumPy/SoundFile requirements from the extracted folder:

```powershell
py -3 -m pip install -r .\requirements-measurement.txt
```

The Measurement menu accepts lossless WAV/WAVE, AIFF/AIFC, FLAC, CAF and AU notes with a MIDI/velocity mapping. This standard audio-folder path does not require Kontakt, KSP, an NKA file, or SciPy.

Kontakt zone mapping is optional. To use it, install the additional dependency with `py -3 -m pip install -r requirements-kontakt.txt`, load `kontakt/PURE_PIANO_KONTAKT_ZONE_EXPORTER.ksp` inside Kontakt, export an .nka map, and provide the authorized lossless audio folder. NKI/NCW containers are not decoded and library protection is not bypassed. See docs/KONTAKT_SAMPLE_MEASUREMENT.md.

To uninstall, close the app and delete the extracted folder. User audio settings can be removed separately by deleting `%APPDATA%\\PURE PIANO\\settings.ini`.
