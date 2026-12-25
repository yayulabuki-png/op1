# Third-party notices

This file identifies third-party components used by the Windows packages and records the license information for the exact upstream revisions used by this repository. It does not state or grant a license for the original Fmvst-Piano source code or project-authored data; see issue #28 for that separate rights review.

## Meta Piano measurement source

The generated piano model parameters are measured offline from the Meta Piano v1.0.1 source collection. The 352 source WAV files are analysis inputs only; they are not included for playback or embedded as waveform samples in the application. The compiled application includes the generated synthesis parameter bank.

- Project: https://github.com/facebookincubator/Meta-open-sound
- Release: https://github.com/facebookincubator/Meta-open-sound/releases/tag/meta-piano-v1.0.1
- Collection license file: https://github.com/facebookincubator/Meta-open-sound/blob/meta-piano-v1.0.1/systems/instruments/meta-piano/LICENSE
- Catalog entry: https://github.com/facebookincubator/Meta-open-sound/blob/meta-piano-v1.0.1/catalog.json
- License: CC0 1.0 Universal

The upstream collection catalog identifies `meta-piano` as `CC0-1.0`, and its collection directory contains the CC0 1.0 Universal legal code. CC0 is a public-domain dedication; it does not require attribution. The source is acknowledged here for provenance.

## Steinberg VST 3 SDK

The VST3 plug-in is built against the Steinberg VST3 SDK at this pinned revision:

- Project: https://github.com/steinbergmedia/vst3sdk
- Revision: 3cdf9ca5d1f5b1b21e0a86832aa4abe55607bd96
- License file at that revision: https://github.com/steinbergmedia/vst3sdk/blob/3cdf9ca5d1f5b1b21e0a86832aa4abe55607bd96/LICENSE.txt
- License: MIT

### Steinberg VST 3 SDK MIT license

MIT License

Copyright (c) 2026, Steinberg Media Technologies GmbH

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.

## PortAudio

The Windows standalone audio backends use PortAudio v19.8.0 from the pinned upstream revision:

- Project: https://github.com/PortAudio/portaudio
- Revision: 628552cae0e9fefc3d035cc86ad93fa7574928cf
- License file at that revision: https://github.com/PortAudio/portaudio/blob/628552cae0e9fefc3d035cc86ad93fa7574928cf/LICENSE.txt
- License: MIT-style PortAudio license (reproduced below)

PortAudio is built as a static library into the standalone application. Its Windows host APIs provide WASAPI Shared, WASAPI Exclusive, and MME (the Windows Multimedia / WinMM compatibility path). The optional ASIO host API is compiled only when FMVST_ENABLE_ASIO is enabled. The Steinberg ASIO SDK is fetched for that build when needed; it is not included in this repository or in the distributed application packages. See standalone/README.md for the ASIO build and distribution restriction.

### PortAudio license

Copyright (c) 1999-2006 Ross Bencina and Phil Burk

Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated documentation files (the "Software"), to deal in the Software without restriction, including without limitation the rights to use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of the Software, and to permit persons to whom the Software is furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.

The PortAudio community also makes these non-binding requests:

- Any person wishing to distribute modifications to the Software is requested to send the modifications to the original developer so that they can be incorporated into the canonical version.
- It is also requested that these non-binding requests be included along with the license above.

## Salamander Grand Piano v3 measured preset source

Preset 2, **Salamander Grand Piano**, is derived from the measured parameters of the Salamander Grand Piano v3 library. The package distributed by the upstream SFZ Instruments project contains the SFZ definition and the FLAC note, release, string-resonance, and pedal recordings. The Fmvst measurement tool reads those recordings offline and emits parameter-only synthesis data; it does not package or play the upstream PCM recordings.

- Original piano and samples: Alexander Holm, **Salamander Grand Piano v3**
- SFZ mapping: kinwie, maintained at the SFZ Instruments repository
- Source repository: https://github.com/sfzinstruments/SalamanderGrandPiano
- Source description and attribution: https://github.com/sfzinstruments/SalamanderGrandPiano/blob/master/README.md
- License: [Creative Commons Attribution 3.0 Unported (CC BY 3.0)](https://creativecommons.org/licenses/by/3.0/)

Attribution: **Salamander Grand Piano v3 by Alexander Holm**, with SFZ mapping by **kinwie**, used under **CC BY 3.0**. The generated measurement preset is a derived parametric model; upstream sample PCM is not redistributed in that preset.
