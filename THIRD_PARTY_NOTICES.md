# Third-party notices

This file identifies third-party components used by the Windows packages and records the license information for the exact upstream revisions used by this repository. It does not state or grant a license for the original PURE-PIANO source code or project-authored data; see issue #28 for that separate rights review.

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

## VCSL Kawai Grand Piano measurement source

Preset 3 is measured offline from the **Grand Piano, Kawai** sustain recordings
in the Versilian Community Sample Library (VCSL):

- Repository: https://github.com/sgossner/VCSL
- SFZ mapping: `Chordophones/Zithers/Grand Piano, Kawai.sfz`
- Pinned source revision: `dfcf4a4918771eee884b96ad4493de82ef84daf6`
- License: CC0 1.0 (public-domain dedication)
- Source samples: 138 sustain WAV files across 38 recorded root pitches

The measurement workflow applies the SFZ key ranges, velocity zones, tuning,
region gain, and sample offset. For neighboring keys that the SFZ maps to a
recorded root sample, the workflow resamples the WAV at the SFZ playback pitch
ratio before running the shared analyzer. The resulting 88-key profiles are
therefore derived mapped-key measurements; they are not 88 independently
recorded notes. The release sample zones are not included in this note-only
preset. The generated `.fmpreset` and JSON sidecar contain acoustic model
parameters and hashes, not the original PCM recordings.

VCSL is explicitly published under CC0; this project records the source
provenance here even though CC0 does not require attribution. See
[docs/VCSL_KAWAI_GRAND_PRESET3.md](docs/VCSL_KAWAI_GRAND_PRESET3.md).

## University of Iowa Steinway & Sons Model B measurement source

Preset 2 is measured offline from recordings made available by the University
of Iowa Electronic Music Studios:

- Catalog: https://theremin.music.uiowa.edu/MISpiano.html
- Instrument: Steinway & Sons Model B
- Performer: Evan Mazunik
- Recording dates: November 5 and 27, 2001
- Recording chain as listed by the catalog: Neumann KM 84 stereo pair,
  Mackie 1402-VLZ mixer, Panasonic SV-3800 DAT
- Source format: 16-bit, 44.1 kHz, stereo AIFF

The University of Iowa catalog describes these recordings as freely available
and asks users to consider a donation to the Electronic Music Studios or to
contact the studio about creative uses. This project uses the recordings only
as offline measurement inputs. The generated `.fmpreset` and JSON report
contain acoustic model parameters and source hashes, not the original PCM
recordings. No separate license grant is asserted here; consult the University
of Iowa catalog and the institution for rights questions.

See [docs/IOWA_STEINWAY_MODEL_B_PRESET.md](docs/IOWA_STEINWAY_MODEL_B_PRESET.md)
for the measurement procedure and velocity-layer mapping.

## libsndfile 1.2.2

The native measurement worker statically links libsndfile 1.2.2, pinned to
upstream commit `72f6af15e8f85157bd622ed45b979025828b7001`:

- Project: https://github.com/libsndfile/libsndfile
- Version: 1.2.2
- License: GNU Lesser General Public License, version 2.1 or (at your option) any later version.
- Full license text: `COPYING.libsndfile.txt` in this package; source copy:
  [third_party/libsndfile/COPYING](third_party/libsndfile/COPYING).

The `pure_piano_measurement_cli.exe` worker links the static
`fmvst_measurement_audio` library, which links `SndFile::sndfile`. The worker
is included in the Standalone and VST3 packages. libsndfile provides supported
PCM/IEEE-float WAV, RF64, Wave64, AIFF, AU and CAF container decoding; FLAC is
handled by the separately linked libFLAC decoder.

**Important distribution notice:** the library is statically linked. Including
this license text and notice does not by itself demonstrate compliance with
LGPL-2.1 Section 6 or satisfy any applicable relinking obligations. The
compliant relinking/source delivery method remains a release-acceptance gate;
no public binary release should proceed until it has been reviewed and verified.


## libFLAC

The native measurement reader uses the Xiph.Org libFLAC stream decoder:

- Project: https://github.com/xiph/flac
- Version: 1.4.3
- Pinned revision: 28e4f0528c76b296c561e922ba67d43751990599
- License file at that revision: https://github.com/xiph/flac/blob/28e4f0528c76b296c561e922ba67d43751990599/COPYING.Xiph
- License: BSD-style three-clause Xiph license

The build statically links the native FLAC library with Ogg support, examples,
tests, tools, documentation and the C++ wrapper disabled. The application uses
the libFLAC stream decoder API for native FLAC files; Ogg FLAC is not enabled.

### libFLAC Xiph license

Copyright (C) 2000-2009 Josh Coalson
Copyright (C) 2011-2023 Xiph.Org Foundation

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions are met:

- Redistributions of source code must retain the above copyright notice, this
  list of conditions and the following disclaimer.
- Redistributions in binary form must reproduce the above copyright notice,
  this list of conditions and the following disclaimer in the documentation
  and/or other materials provided with the distribution.
- Neither the name of the Xiph.Org Foundation nor the names of its
  contributors may be used to endorse or promote products derived from this
  software without specific prior written permission.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
ARE DISCLAIMED. IN NO EVENT SHALL THE FOUNDATION OR CONTRIBUTORS BE LIABLE
FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
