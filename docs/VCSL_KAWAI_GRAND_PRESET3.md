# Preset 3 — VCSL Grand Piano, Kawai

This preset is a second instrument source alongside Preset 2 (the University of
Iowa Steinway & Sons Model B). The University of Iowa Electronic Music Studios
catalog lists one piano instrument—the Steinway Model B—so this preset uses a
separate open piano collection rather than duplicating Iowa recordings.

## Source and license

- Collection: [Versilian Community Sample Library (VCSL)](https://github.com/sgossner/VCSL)
- Instrument: Grand Piano, Kawai
- SFZ mapping: `Chordophones/Zithers/Grand Piano, Kawai.sfz`
- Source revision: `dfcf4a4918771eee884b96ad4493de82ef84daf6`
- License: CC0 1.0
- The VCSL library describes its goal as a consistent, lightweight source set
  suitable for use in software and media, and its repository publishes the
  sample collection under CC0.

## Source coverage and measurement method

The pinned SFZ mapping contains sustain zones for 88 MIDI keys. The note
recordings comprise 138 sustain WAV files across 38 recorded root pitches.
The SFZ maps those samples across the playable keyboard and defines the source
velocity ranges.

The workflow expands the map into **323 measured key/velocity profiles**:
each target key uses the sustain sample selected by the original SFZ zone,
with the SFZ velocity band represented by its midpoint as the actual velocity
anchor. For keys where the SFZ maps a neighboring recorded root note, the
workflow applies the same playback-rate pitch conversion to the source WAV
before measuring it. Per-region SFZ fine tuning, volume gain, and sample
offset are also applied.

This distinction matters: the 88-key result follows the source library's SFZ
mapping, but most notes are not independent recordings of every chromatic
pitch. They are derived measurements of the same mapped sample playback that
an SFZ sampler would use. The number of velocity layers varies by key according
to the SFZ map (one to four layers); no extra recorded layers are invented.

The source SFZ also contains release regions. This note-only v3 preset measures
the sustain regions; it does not claim dedicated release, pedal-noise, or
mechanical-event models.

## Measurement engine and output

The workflow reuses `tools.generate_meta_piano_data.analyze_wav`,
`measurement_engine.cli.measure_folder`, and the normal v3 `.fmpreset`
writer. No independent DSP or sample-playback engine is added.

It downloads the pinned source WAV files at measurement time, validates their
audio readability, expands the SFZ regions, measures the mapped profiles, and
uploads the result as the GitHub Actions artifact
`preset-3-vcsl-kawai-grand`:

- `Preset 3 - VCSL Kawai Grand.fmpreset`
- `Preset 3 - VCSL Kawai Grand.fmpreset.json`

The binary preset and JSON sidecar store measured synthesis parameters and
source hashes, not the VCSL PCM recordings. Load the preset in Standalone or
VST3 via **Presets → Load measured tone preset...**.

## Important limitations

- The 38 source root pitches are mapped across the 88-key keyboard using the
  published SFZ zones and playback-rate transposition.
- The velocity anchor for each measured profile is the midpoint of its SFZ
  low/high range, not a recorded MIDI velocity event.
- Release samples and non-note events are not measured in this preset.
- The source samples remain under the upstream VCSL CC0 license; the preset
  itself contains only parametric measurements.
