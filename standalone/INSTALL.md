# Install the Windows standalone app

1. Download the `fmvst-piano-standalone-windows` artifact from the repository's GitHub Actions run, or obtain the standalone ZIP from a release candidate.
2. Extract the ZIP to a folder where your Windows account can read and write files. The standalone app does not use an installer and does not require administrator rights.
3. Start `Fmvst Piano.exe`.
4. In the Audio section, select an output device and a format supported by that device. WASAPI Shared is the general-purpose starting point. WASAPI Exclusive requests exclusive access to the endpoint; other applications may not be able to use it while the stream is active.
5. Start with a 512- or 1024-frame application block if you hear dropouts, then try smaller blocks after confirming stable playback. The app's block size and reported output latency are not a measured round-trip latency.
6. Use REFRESH after connecting or disconnecting a device. Audio preferences are saved under `%APPDATA%\\Fmvst Piano\\settings.ini`.

The default Windows build includes WinMM, WASAPI Shared, and WASAPI Exclusive. ASIO is not included in the default build; ASIO-enabled builds require a working driver and the applicable Steinberg licensing agreement.

To uninstall, close the app and delete the extracted folder. User audio settings can be removed separately by deleting `%APPDATA%\\Fmvst Piano\\settings.ini`.
