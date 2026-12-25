# Preset 2 — University of Iowa Steinway & Sons Model B

This workflow creates a measured-parameter preset for the University of Iowa
Electronic Music Studios' Steinway & Sons Model B recordings.

## Source selection

The preset is measured from the original stereo AIFF downloads linked by the
[University of Iowa piano catalog](https://theremin.music.uiowa.edu/MISpiano.html).
The catalog identifies the piano as a Steinway & Sons Model B, performed by
Evan Mazunik and recorded on November 5 and 27, 2001. The recording chain lists
a Neumann KM 84 stereo pair, Mackie 1402-VLZ mixer, Panasonic SV-3800 DAT, and
16-bit / 44.1 kHz stereo. The workflow deliberately uses these original stereo
files rather than a third-party 48 kHz mono conversion: the latter is
resampled/downmixed and does not add source information.

The catalog describes the recordings as stereo and non-anechoic. Their captured room contribution can therefore influence measured decay/tail parameters; this is not a dry anechoic studio capture. The source provides note recordings rather than dedicated pedal, key-action, release, or independently calibrated microphone-profile takes, so this preset measures the available note/dynamic profiles and does not claim those additional models.

The published sample set contains three recorded dynamics: pianissimo (pp),
mezzo-forte (mf), and fortissimo (ff). The piano catalog provides note captures
over nearly the complete 88-key range; some low notes do not have all three
dynamics. The workflow fails rather than silently creating a preset from a
small/incomplete download.

## Velocity mapping

The Iowa recordings label their dynamics but do not publish MIDI velocity
numbers. To store the three measured profiles in the variable-velocity preset
format, this project assigns nominal bands pp=1–42, mf=43–84, ff=85–127, with
representative profile velocities 22, 64, and 106. These are mapping anchors,
not velocity values claimed to have been present in the original recordings.
The analyzer keeps the three measured profiles separate per key; it does not
synthesize additional recorded layers.

## Measurement and use

The workflow downloads the original AIFF files at measurement time, validates
that they are PCM_16, 44.1 kHz, stereo, then uses the shared
`tools.generate_meta_piano_data.analyze_wav` analyzer and standard
`.fmpreset` writer. No separate DSP or playback algorithm is introduced.

The resulting `Preset 2 - Iowa Steinway Model B.fmpreset` and JSON audit report
are uploaded as the GitHub Actions artifact
`preset-2-iowa-steinway-model-b`. Download the artifact from the
[Iowa Steinway Model B Preset 2 workflow](https://github.com/yayulabuki-png/op1/actions/workflows/iowa-steinway-model-b-preset2.yml),
then load the `.fmpreset` through **Presets → Load measured tone preset...**
in Standalone or VST3. The JSON sidecar records source file hashes, key/dynamic
coverage, measurement quality, and the velocity mapping. The preset contains
measured synthesis parameters only; it does not include the Iowa PCM recordings.
