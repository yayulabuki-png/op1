# Third-party native measurement dependencies

## libsndfile 1.2.2

- Source: https://github.com/libsndfile/libsndfile
- Version tag: `1.2.2`
- Resolved source commit: `72f6af15e8f85157bd622ed45b979025828b7001`
- License: GNU Lesser General Public License, version 2.1 or (at your option) any later version.
- Local license text: [third_party/libsndfile/COPYING](libsndfile/COPYING)
- CMake target: `SndFile::sndfile`, built as a static library.

The current CMake configuration disables optional Xiph codecs and MPEG codecs. The native reader therefore uses libsndfile for supported PCM/IEEE-float WAV, RF64, Wave64, AIFF, AU and CAF containers. FLAC decoding is intentionally reported as pending until a codec-enabled configuration is added. The application's validated NCW subset still requires a separate native decoder port.

**Distribution gate:** this dependency is currently used by the native decoder test/library target; it is not yet linked into the Standalone or VST3 application. Before static linking it into a distributed application, review LGPL-2.1 Section 6 and prepare the required relinkable application object files (or select a compliant shared-library packaging strategy), alongside the corresponding source and notices. Do not treat the presence of this notice as a completed legal review.
