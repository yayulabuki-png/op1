# Third-party native measurement dependencies

## libsndfile 1.2.2

- Source: https://github.com/libsndfile/libsndfile
- Version tag: `1.2.2`
- Resolved source commit: `72f6af15e8f85157bd622ed45b979025828b7001`
- License: GNU Lesser General Public License, version 2.1 or (at your option) any later version.
- Local license text: [third_party/libsndfile/COPYING](libsndfile/COPYING)
- CMake target: `SndFile::sndfile`, built as a static library.

The native `fmvst_measurement_audio` static library links `SndFile::sndfile`
and `FLAC::FLAC`. The `pure_piano_measurement_cli.exe` worker links
`fmvst_measurement_audio`; that worker is included in both the Standalone and
VST3 Windows packages. Therefore libsndfile is statically linked into the
shipped measurement worker, not merely into a test-only target.

The CMake configuration disables libsndfile's optional Xiph and MPEG codecs.
libsndfile is used for supported PCM/IEEE-float WAV, RF64, Wave64, AIFF, AU and
CAF containers. FLAC PCM16/24/32 decoding is provided by the separately linked
libFLAC stream decoder. The reader's standalone NCW subset is implemented by
a separate native decoder.

**Distribution / legal acceptance gate:** because libsndfile is statically
linked into the packaged worker, review the applicable LGPL-2.1 terms,
including Section 6, for the combined application. The current packages carry
the LGPL text and notices, but that alone does not establish compliance with
the relinking requirements. A compliant distribution approach (for example,
appropriate relinkable application object files or a compliant shared-library
strategy, as applicable) and corresponding source/rebuild materials must be
verified before any public binary release. This repository has not yet
established that acceptance gate; do not treat this notice as legal advice or
as confirmation that the distribution obligations are complete. The public
release workflow enforces this as a hard gate and requires an explicit,
evidence-backed approval tied to the exact reviewed code commit, recorded by a separate approval-only commit, plus verified
relinking/source materials in `release-approval.json`.
