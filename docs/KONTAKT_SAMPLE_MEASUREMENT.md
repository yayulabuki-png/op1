# Kontakt zone-based measurement in PURE PIANO

PURE PIANO can import Kontakt zone metadata through an official KSP script and measure separately available authorized audio. In addition to WAV/AIFF/FLAC and other supported PCM files, the measurement reader includes a conservative experimental decoder for a limited subset of standalone `.ncw` audio files. It does not parse NKI/NKM/NKB/NKX instrument or library containers, and it does not decrypt or bypass library protection.

## Workflow

1. Open the Kontakt instrument whose sample content you are authorized to use.
2. Open Kontakt's Script Editor and paste kontakt/PURE_PIANO_KONTAKT_ZONE_EXPORTER.ksp into an Instrument Script slot. Apply the script and press "Export PURE PIANO zone map (.nka)". Save the resulting NKA file.
3. Make the underlying sample audio available as WAV/WAVE, RF64/W64, AIFF/AIFC, FLAC, CAF or AU inside a readable folder. A standalone `.ncw` file may also be measured when it matches the decoder's limited validated signatures and block layouts; this is not a promise of support for every Kontakt version or NCW variant. For libraries that permit extraction, use Kontakt's supported Collect Samples / Batch Compress conversion to uncompressed WAV/AIF. If extraction is not permitted or the library is protected, render isolated notes from Kontakt to WAV/AIFF in a DAW instead. Do not bypass protection.
4. In PURE PIANO choose Measurement → Measure WAV/AIFF or Kontakt-exported folder..., select the folder containing the audio, then select the exported .nka map. Save the generated .fmpreset.

The KSP exporter writes metadata only; it does not extract, copy, convert, or render audio. The sample paths are resolved against the selected folder. If the map references NCW but a unique authorized WAV/AIFF/FLAC/CAF/AU file with the same basename exists in the selected folder, that exported audio is used. The Kontakt zone-map transformation requires a SoundFile-readable export for pitch-rate conversion and playback-bank generation; it does not pass NCW directly to that transformation. Standalone NCW measurement is available only in the ordinary folder workflow without a Kontakt zone map.

## Data captured

The exporter records the zone index and ID, sample path and extension, group, root key, low/high key, low/high velocity, key/velocity fade widths, zone tuning, volume, pan, sample start/end, sample-start modulation range, source sample rate, and active loop descriptors.

Each zone is expanded across the part of its key range within MIDI 21–108. Its velocity range is represented by the integer midpoint. Source audio is pitch-rate converted from its zone root key using the zone tuning. Static zone gain and pan are applied to a temporary analysis WAV, then the shared PURE PIANO analyzer measures pitch, inharmonicity, partials, envelope, decay, stereo behavior and residual noise.

## Overlapping zones and renderer scope

When several zones overlap at the same key/velocity (for example, round-robin alternatives), every zone is analyzed as a separate take. The current preset writer median-aggregates those takes into one parameter profile for that key/velocity. The individual takes, their metadata and source hashes remain in the JSON acoustic sidecar.

The importer now writes two separate deliverables: a parameter-only `.fmpreset` and a same-stem `.kontaktbank` playback asset containing the authorized source WAV/AIFF PCM plus runtime zone mappings. The sample playback layer supports ordered Kontakt Cycle Round Robin classes (derived from exported group Cycle Class metadata and group order), zone key/velocity fades, root-key/tuning playback, sample start/end markers, normalized MIDI CC1 sample-start offset, loop modes 1–4, loop repeat count/tuning, and microsecond loop crossfades. The VST3 component state embeds the companion bank so DAW projects can be moved without losing these samples.

Important scope limits: the current runtime uses equal-power sine weighting for zone and loop fades, not Kontakt's proprietary fade/interpolation implementation; only the first active loop per zone is rendered. Random-cycle and other group-start conditions, keyswitch/controller logic, arbitrary modulator routing, group envelopes/effects, and One Shot are not imported. Velocity zones still contribute one midpoint measurement profile to the parametric preset even though their source sample mappings are retained for native zone playback. Validate the KSP exporter in the target Kontakt installation and compare real instruments before claiming exact Kontakt parity.

## Audio formats, performance and protection

Lossless WAV/WAVE, RF64, Wave64, AIFF/AIFF-C, FLAC, CAF and AU audio is measured. Linear PCM and floating-point data are analyzed at float64 precision and the source sample rate is preserved; companded U-law/A-law and ADPCM sources are rejected. Companded U-law/A-law, ADPCM and lossy MP3/AAC/OGG subtypes are rejected because their coding can alter phase, transients and decay measurements; the analyzer requires linear PCM or IEEE float. The experimental NCW reader is limited to two known file signatures, mono/stereo 16/24/32-bit PCM and 32-bit float block streams, and verified raw/delta block layouts; it rejects unverified widths, unknown flags, inconsistent channel modes, malformed offset tables and unsupported mid/side variants. This subset has synthetic regression coverage and must not be treated as universal NCW support. NKI, NKM, NKB and NKX instrument/library containers are never decoded. For unprotected libraries that permit audio export, use Kontakt's supported conversion; for restricted libraries, use only audio you are authorized to render. The script never bypasses copy protection. CLI measurements use a RAM-aware worker pool; large source files reduce concurrency, and --workers 1 forces serial processing.

## Command line

Install the complete measurement requirements (including SciPy for sample pitch-rate conversion):

~~~powershell
py -3 -m pip install -r .\requirements-measurement.txt
py -3 .\measurement_engine\cli.py --input-dir .\KontaktSamples --kontakt-map .\MyInstrument.nka --output .\build\PURE-PIANO-Kontakt.fmpreset --name "Kontakt Measured Piano"
~~~

The preset contains model parameters, not source PCM or a Kontakt instrument. The JSON report and .acoustics.json sidecar record zone mappings, take aggregation, source-file hashes and known runtime limitations.

## KSP references

The exporter uses Native Instruments' documented get_num_zones(), get_zone_id(), get_sample(), get_zone_par(), get_loop_par() and save_array() APIs:
- https://docs.native-instruments.com/ni-tech-manuals/ksp-manual/en/zone-commands
- https://docs.native-instruments.com/ni-tech-manuals/ksp-manual/en/zone-parameters
- https://docs.native-instruments.com/ni-tech-manuals/ksp-manual/en/load-save-commands

The KSP exporter is provided as an editable starting script. It has not been runtime-validated inside a Kontakt installation in this development environment; verify it in the Kontakt version used before exporting a large library.
