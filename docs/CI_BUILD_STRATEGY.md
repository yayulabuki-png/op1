# Windows CI selective-build policy

This repository uses CMake/Ninja with MSVC, not JUCE. The Windows build consumes pinned FetchContent dependencies: PortAudio (Standalone audio I/O), the Steinberg VST3 SDK, libsndfile, and FLAC. The workflow caches those dependency source trees separately from compiler outputs.

## Change detection

The first CI job compares the pull-request diff or pushed commit with its base and selects build targets:

| Changed paths | Build work |
|---|---|
| Markdown/docs only | No Windows build, factory-data job, or package job |
| `standalone/**` | Standalone and its self-tests/package only |
| `vst3/**` | VST3 and its validator/installer checks only |
| `src/ui/**` | Both host applications; no full engine test suite |
| `src/engine/**`, `src/dsp/**`, `src/data/**`, `demo.cpp` | Both hosts, engine/DSP tests, benchmark, and reference diagnostic |
| `src/measurement/**`, measurement Python/reference sources, Kontakt mapping | Both host packages, measurement tests, and reference diagnostic |
| `tests/**` | C++ engine and measurement test targets; host app targets are not built unless another app path changed |
| `CMakeLists.txt`, `cmake/**`, `third_party/**` | Both hosts and the full relevant CTest suites |

Shared GUI changes select both host targets because both applications use the shared UI headers. A Standalone-only or VST3-only change does not configure/build the other host.

## Incremental compilation and dependency cache

- MSVC compile results are reused through `sccache` and the GitHub Actions cache backend.
- Pinned FetchContent source trees are cached separately. The key includes the CMake dependency declarations and local CMake patches, so changing a pinned dependency or patch produces a new source-cache key.
- A single `cmake --build ... --target ...` invocation receives the selected Standalone/VST3 targets and selected tests. If both hosts are affected, they are built together once.
- The compiler cache stores reusable compiler outputs; the build graph still decides which translation units are dirty. GUI-only changes do not build the engine regression-test executables or the unrelated host.

No JUCE package is fetched or cached because there is no JUCE dependency in the current CMake project. If JUCE is introduced later, its pinned source and configuration must be added to the dependency cache key and source verification list.

## Separate verification and release

Standalone and VST3 checks run independently after the common build: Standalone renderer/audio-backend self-tests, and Steinberg VST3 validation plus installer checks. Only the affected host's tests and package are produced for a host-only change.

The Windows package artifacts used by CI are integration-test outputs, not release candidates. Release-candidate assembly and public release publication require **Actions → build → Run workflow** with `publish_release=true`. The separate full 352-profile Meta Piano diagnostic is also explicit via `run_full_corpus_diagnostic=true`; it is not part of ordinary GUI/docs changes.
