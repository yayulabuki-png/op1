"""Guard the instrument against accidentally reintroducing sample playback."""

from pathlib import Path
import unittest


ROOT = Path(__file__).resolve().parents[1]
RUNTIME_FILES = (
    "src/engine/PianoVoice.h",
    "src/engine/DataInterface.h",
    "src/engine/Sympathetic.h",
    "standalone/windows_app.cpp",
    "vst3/pure_piano.cpp",
)
FORBIDDEN = (
    "MetaPianoAttackBank",
    "attackSamples",
    "interpolateAttackSample",
    "loadShared",
    "sf_open",
    "sf_read",
    "sndfile.h",
    "dr_wav",
    "miniaudio",
    "fopen(",
    "wavetable",
    "wave_table",
    ".wav",
    ".aiff",
    ".flac",
)


class PureSynthesisContractTests(unittest.TestCase):
    def test_runtime_contains_no_sample_or_wavetable_playback(self):
        for relative in RUNTIME_FILES:
            source = (ROOT / relative).read_text(encoding="utf-8").lower()
            for forbidden in FORBIDDEN:
                with self.subTest(file=relative, forbidden=forbidden):
                    self.assertNotIn(forbidden.lower(), source)

    def test_voice_uses_parameter_lookup_not_sample_player(self):
        voice = (ROOT / "src/engine/PianoVoice.h").read_text(encoding="utf-8")
        adapter = (ROOT / "src/engine/DataInterface.h").read_text(encoding="utf-8")
        self.assertIn("PianoModel::lookup(", voice)
        self.assertIn("static Interp lookup(", adapter)
        self.assertNotIn("PianoModel::sample(", voice)
        self.assertNotIn("static Interp sample(", adapter)
        self.assertNotIn("return sample(note", adapter)
        prepare_start = voice.index("void prepare(")
        prepare_end = voice.index("int oscillators()", prepare_start)
        prepare_body = voice[prepare_start:prepare_end]
        self.assertIn("PianoModel::preload();", prepare_body)
        render_start = voice.index("void render(")
        render_end = voice.index("\nprivate:", render_start)
        render_body = voice[render_start:render_end]
        self.assertNotIn("PianoModel::lookup(", render_body)
        self.assertIn("measured = PianoModel::lookup(", voice)

    def test_optional_kontakt_playback_isolated_from_parametric_default(self):
        voice = (ROOT / "src/engine/PianoVoice.h").read_text(encoding="utf-8")
        playback = (ROOT / "src/engine/KontaktPlayback.h").read_text(encoding="utf-8")
        preset_store = (ROOT / "src/engine/PresetFile.h").read_text(encoding="utf-8")
        vst = (ROOT / "vst3/pure_piano.cpp").read_text(encoding="utf-8")

        # Kontakt samples are a separate, opt-in companion bank. They are not
        # read by the measurement preset or the ordinary parameter synth path.
        self.assertIn("'P','P','K','T','B','K','1'", playback)
        self.assertIn('kontaktPlayback_.start(', voice)
        self.assertIn('kontaktPlaybackMode_ = static_cast<bool>(kontaktBank)', voice)
        self.assertIn('if (kontaktPlaybackMode_)', voice)
        self.assertIn('PianoModel::lookup(', voice)
        self.assertIn('bankPath.replace_extension(".kontaktbank")', preset_store)
        self.assertIn('bankPath.replace_extension(".kontaktbank")', vst)
        self.assertIn('loadKontaktPlaybackBankFromBytes(', vst)
        self.assertIn('bank->serialize(kontaktBytes', vst)
        self.assertNotIn('sf_read', playback.lower())
        self.assertNotIn('sf_open', playback.lower())
        self.assertNotIn('miniaudio', playback.lower())

    def test_generator_exports_only_measurement_parameter_data(self):
        generator = (ROOT / "tools/generate_meta_piano_data.py").read_text(
            encoding="utf-8"
        )
        self.assertNotIn("--attack-bank", generator)
        self.assertNotIn("MetaPianoAttackBank", generator)
        self.assertNotIn("def write_attack_bank", generator)
        self.assertIn("create_header(measurements", generator)


if __name__ == "__main__":
    unittest.main()
