import io
import importlib.util
import unittest
from pathlib import Path

import numpy as np
import soundfile as sf


SCRIPT = Path(__file__).resolve().parents[1] / "tools" / "generate_meta_piano_data.py"
SPEC = importlib.util.spec_from_file_location("meta_piano_measurement", SCRIPT)
MEASUREMENT = importlib.util.module_from_spec(SPEC)
assert SPEC is not None and SPEC.loader is not None
SPEC.loader.exec_module(MEASUREMENT)


class PartialCurveActivityTests(unittest.TestCase):
    def test_factory_data_ratio_range_matches_measured_preset_range(self):
        values = MEASUREMENT.partial_frequency_ratios_for_runtime(
            [0.10, 64.006, 70.0]
        )
        self.assertEqual(values[0], MEASUREMENT.MIN_PARTIAL_FREQUENCY_RATIO)
        self.assertAlmostEqual(values[1], 64.006, places=6)
        self.assertEqual(values[2], MEASUREMENT.MAX_PARTIAL_FREQUENCY_RATIO)
        self.assertEqual(
            MEASUREMENT.MAX_PARTIAL_FREQUENCY_RATIO, 65.0
        )

    def test_zero_and_subthreshold_curves_are_inactive(self):
        self.assertFalse(MEASUREMENT.partial_curve_has_energy(
            np.zeros(len(MEASUREMENT.PARTIAL_TIMES), dtype=np.float64)))
        self.assertFalse(MEASUREMENT.partial_curve_has_energy(
            np.full(len(MEASUREMENT.PARTIAL_TIMES), 2e-6, dtype=np.float64)))

    def test_curve_above_energy_threshold_is_active(self):
        self.assertTrue(MEASUREMENT.partial_curve_has_energy(
            np.full(len(MEASUREMENT.PARTIAL_TIMES), 3e-6, dtype=np.float64)))
        one_peak = np.zeros(len(MEASUREMENT.PARTIAL_TIMES), dtype=np.float64)
        one_peak[0] = 1.1e-5
        self.assertTrue(MEASUREMENT.partial_curve_has_energy(one_peak))


class AdaptiveFftWindowTests(unittest.TestCase):
    def test_bass_uses_longer_amplitude_window_than_treble(self):
        bass_amplitude, bass_frequency = MEASUREMENT.partial_analysis_windows(27.5)
        treble_amplitude, treble_frequency = MEASUREMENT.partial_analysis_windows(4186.0)
        self.assertAlmostEqual(bass_amplitude, MEASUREMENT.TRACK_WINDOW_SECONDS)
        self.assertAlmostEqual(treble_amplitude, MEASUREMENT.MIN_PARTIAL_WINDOW_SECONDS)
        self.assertGreater(bass_frequency, treble_frequency)
        self.assertLessEqual(treble_frequency, 0.55)

    def test_short_treble_window_retains_a_valid_fft_profile(self):
        sample_rate = 48000
        duration = MEASUREMENT.MIN_PARTIAL_WINDOW_SECONDS
        time = np.arange(int(sample_rate * duration)) / sample_rate
        signal = np.sin(2.0 * np.pi * 2000.0 * time)
        profile = MEASUREMENT.fft_profile(
            signal, sample_rate, 0.5 * duration, duration)
        self.assertIsNotNone(profile)
        freqs, amplitude = profile[0], profile[1]
        measured_peak = freqs[int(np.argmax(amplitude))]
        self.assertAlmostEqual(measured_peak, 2000.0, delta=25.0)


class PrecisionFrequencyRefinementTests(unittest.TestCase):
    def test_fundamental_frequency_error_is_at_least_halved(self):
        sample_rate = 48000
        duration = 2.4
        time = np.arange(int(sample_rate * duration), dtype=np.float64) / sample_rate
        old_errors = []
        refined_errors = []

        # Deterministic inharmonic piano-like tones exercise bass through treble,
        # with independent partial phases and low-level broadband noise.
        for midi_note in (36, 48, 60, 72, 84):
            fundamental = (
                440.0 * 2.0 ** ((midi_note - 69) / 12.0) *
                2.0 ** (0.173 / 1200.0)
            )
            rng = np.random.default_rng(1000 + midi_note)
            signal = np.zeros_like(time)
            for harmonic in range(1, 14):
                frequency = fundamental * harmonic * np.sqrt(
                    1.0 + 0.0007 * (harmonic * harmonic - 1)
                )
                amplitude = 0.8 / (harmonic ** 1.25)
                decay = 0.7 / (1.0 + 0.04 * harmonic)
                phase = rng.uniform(-np.pi, np.pi)
                signal += amplitude * np.sin(
                    2.0 * np.pi * frequency * time + phase
                ) * np.exp(-time / decay)
            signal += rng.normal(0.0, 1e-4, len(time))

            window = float(np.clip(48.0 / fundamental, 0.24, 1.50))
            centre = 0.9
            profile = MEASUREMENT.fft_profile(
                signal, sample_rate, centre, window
            )
            self.assertIsNotNone(profile)
            freqs, amplitudes = profile[0], profile[1]
            coarse = MEASUREMENT.peak_in_band(
                freqs, amplitudes, fundamental,
                max(4.0, fundamental * 0.075),
            )
            self.assertIsNotNone(coarse)
            old_frequency = coarse[0]
            stop_s = min(duration, centre + 0.5 * window)
            refined_frequency = MEASUREMENT.refine_frequency_peak(
                signal, sample_rate, profile[5], stop_s, old_frequency,
                search_hz=max(2.0 / (stop_s - profile[5]), 0.5),
            )

            old_errors.append(abs(old_frequency - fundamental))
            refined_errors.append(abs(refined_frequency - fundamental))

        self.assertTrue(all(error > 0.0 for error in old_errors))
        self.assertTrue(all(
            refined <= old * 0.5 + 1e-9
            for old, refined in zip(old_errors, refined_errors)
        ))
        self.assertLessEqual(
            float(np.median(refined_errors)),
            0.5 * float(np.median(old_errors)),
        )


class StrongInharmonicSampleTests(unittest.TestCase):
    def test_stiff_string_prediction_recovers_high_order_partials(self):
        sample_rate = 96000
        duration = 2.0
        time = np.arange(int(sample_rate * duration), dtype=np.float64) / sample_rate
        fundamental = 220.0
        for stiffness in (0.06, 0.25):
            signal = np.zeros_like(time)
            for harmonic in range(1, 19):
                frequency = fundamental * harmonic * np.sqrt(
                    1.0 + stiffness * (harmonic * harmonic - 1)
                )
                amplitude = 0.75 / (harmonic ** 1.15)
                decay_seconds = 1.4 / (1.0 + 0.035 * harmonic)
                signal += amplitude * np.sin(
                    2.0 * np.pi * frequency * time + 0.17 * harmonic
                ) * np.exp(-time / decay_seconds)
            stereo = np.column_stack((signal, signal * 0.83))
            stream = io.BytesIO()
            sf.write(
                stream, stereo, sample_rate,
                format="WAV", subtype="DOUBLE",
            )
            measured = MEASUREMENT.analyze_wav(
                "INSPiano_Vel03_A3_01.wav",
                stream.getvalue(),
                strict_format=False,
            )
            self.assertAlmostEqual(
                measured["inharmonicity"], stiffness, delta=0.00035
            )
            # The thirteenth partial moves far from the harmonic centre;
            # preserve its measured ratio all the way to the supported B cap.
            partial = measured["partials"][12]
            self.assertIsNotNone(partial)
            expected_ratio = np.sqrt(
                1.0 + stiffness * (13 * 13 - 1)
            )
            self.assertAlmostEqual(
                partial["stable_ratio"], expected_ratio, delta=0.0015
            )

    def test_stiffness_estimate_uses_third_partial_when_second_is_missing(self):
        sample_rate = 96000
        duration = 2.4
        time = np.arange(int(sample_rate * duration), dtype=np.float64) / sample_rate
        fundamental = 220.0
        stiffness = 0.0015
        signal = 0.9 * np.sin(2.0 * np.pi * fundamental * time + 0.2)
        # Deliberately omit the second partial. A sufficiently clear third
        # partial remains within the narrow low-B bootstrap search window.
        for harmonic in range(3, 11):
            frequency = fundamental * harmonic * np.sqrt(
                1.0 + stiffness * (harmonic * harmonic - 1)
            )
            amplitude = 0.72 / (harmonic ** 1.1)
            signal += amplitude * np.sin(
                2.0 * np.pi * frequency * time + 0.17 * harmonic
            ) * np.exp(-time / (1.8 / (1.0 + 0.03 * harmonic)))

        stream = io.BytesIO()
        sf.write(stream, signal, sample_rate, format="WAV", subtype="DOUBLE")
        measured = MEASUREMENT.analyze_wav(
            "INSPiano_Vel03_A3_01.wav", stream.getvalue(), strict_format=False
        )
        self.assertAlmostEqual(measured["inharmonicity"], stiffness, delta=0.0004)
        self.assertIsNotNone(measured["partials"][2])
        self.assertAlmostEqual(
            measured["partials"][2]["stable_ratio"],
            np.sqrt(1.0 + stiffness * (3 * 3 - 1)),
            delta=0.002,
        )

    def test_high_order_ratio_above_32_is_measured_below_nyquist(self):
        sample_rate = 192000
        duration = 2.4
        time = np.arange(int(sample_rate * duration), dtype=np.float64) / sample_rate
        fundamental = 27.5
        stiffness = 0.25
        signal = np.zeros_like(time)
        for harmonic in range(1, 81):
            frequency = fundamental * harmonic * np.sqrt(
                1.0 + stiffness * (harmonic * harmonic - 1)
            )
            amplitude = 0.75 / (harmonic ** 1.15)
            decay_seconds = 3.0 / (1.0 + 0.01 * harmonic)
            signal += amplitude * np.sin(
                2.0 * np.pi * frequency * time + 0.17 * harmonic
            ) * np.exp(-time / decay_seconds)

        stream = io.BytesIO()
        sf.write(stream, signal, sample_rate, format="WAV", subtype="DOUBLE")
        measured = MEASUREMENT.analyze_wav(
            "INSPiano_Vel03_A0_01.wav",
            stream.getvalue(),
            strict_format=False,
        )
        partial = measured["partials"][79]
        expected_ratio = np.sqrt(1.0 + stiffness * (80 * 80 - 1))
        expected_frequency = fundamental * 80 * expected_ratio
        self.assertLess(expected_frequency, sample_rate * 0.47)
        self.assertAlmostEqual(measured["inharmonicity"], stiffness, delta=0.0005)
        # For this fixture, exactly the first 81 predicted stiff-string
        # partials fall below the analyzer's 0.47*sample-rate ceiling.
        self.assertEqual(measured["partial_searchable_count"], 81)
        self.assertEqual(
            measured["partial_detection_ratio"],
            measured["partial_detected_count"] / 81,
        )
        self.assertIsNotNone(partial)
        self.assertGreater(partial["stable_ratio"], 32.0)
        self.assertAlmostEqual(
            partial["stable_ratio"], expected_ratio, delta=0.015
        )


class ExpandedSamplePrecisionTests(unittest.TestCase):
    def test_refined_partials_remain_accurate_across_native_sample_rates(self):
        for sample_rate in (44100, 96000, 192000):
            duration = 1.2
            time = np.arange(int(sample_rate * duration), dtype=np.float64) / sample_rate
            for harmonic in (1, 3, 7, 13):
                expected = 173.27183 * harmonic * np.sqrt(
                    1.0 + 0.00043 * (harmonic * harmonic - 1)
                )
                signal = (
                    np.sin(2.0 * np.pi * expected * time + 0.31) *
                    np.exp(-time * 0.35)
                )
                window_seconds = 0.6
                centre = 0.65
                start = max(0.0, centre - 0.5 * window_seconds)
                stop = min(duration, centre + 0.5 * window_seconds)
                first = int(start * sample_rate)
                last = int(stop * sample_rate)
                segment = signal[first:last].copy()
                segment -= float(np.mean(segment))
                window = np.hanning(len(segment))
                nfft = max(
                    MEASUREMENT.FFT_SIZE,
                    1 << int(np.ceil(np.log2(len(segment)))),
                )
                spectrum = np.abs(np.fft.rfft(segment * window, n=nfft))
                frequencies = np.fft.rfftfreq(nfft, 1.0 / sample_rate)
                coarse = MEASUREMENT.peak_in_band(
                    frequencies, spectrum, expected,
                    max(3.0, expected * 0.018),
                )
                self.assertIsNotNone(coarse)
                refined = MEASUREMENT.refine_frequency_peak(
                    signal, sample_rate, start, stop, coarse[0],
                    search_hz=max(2.0 / (stop - start), 0.5),
                    iterations=6,
                )
                self.assertLessEqual(
                    abs(refined - expected),
                    max(1e-5, abs(coarse[0] - expected) * 0.5),
                    msg=f"{sample_rate} Hz, partial {harmonic}: "
                        f"coarse={coarse[0]}, refined={refined}, expected={expected}",
                )

    def test_analyzer_refines_off_bin_partial_phase_at_note_onset(self):
        sample_rate = 96000
        duration = 1.2
        time = np.arange(int(sample_rate * duration), dtype=np.float64) / sample_rate
        frequency = 440.123456789
        initial_phase = 0.731
        signal = 0.73 * np.sin(
            2.0 * np.pi * frequency * time + initial_phase
        ) * np.exp(-time * 0.18)
        stream = io.BytesIO()
        sf.write(stream, signal, sample_rate, format="WAV", subtype="DOUBLE")
        measured = MEASUREMENT.analyze_wav(
            "INSPiano_Vel03_A4_01.wav",
            stream.getvalue(),
            strict_format=False,
        )
        expected = initial_phase + 2.0 * np.pi * frequency * measured["onset_seconds"]
        actual = measured["partials"][0]["phase"]
        error = abs(np.angle(np.exp(1j * (actual - expected))))
        self.assertLess(error, 0.01)

    def test_direct_dft_phase_recovers_sine_phase_at_reference_time(self):
        sample_rate = 96000
        duration = 0.8
        time = np.arange(int(sample_rate * duration), dtype=np.float64) / sample_rate
        frequency = 523.2511306
        phase_at_zero = 0.731
        signal = np.sin(2.0 * np.pi * frequency * time + phase_at_zero)
        start, stop, reference = 0.0713, 0.5213, 0.0197
        measured = MEASUREMENT.phase_at_frequency(
            signal, sample_rate, start, stop, frequency, reference
        )
        expected = phase_at_zero + 2.0 * np.pi * frequency * reference
        error = abs(np.angle(np.exp(1j * (measured - expected))))
        self.assertLess(error, 1e-3)

    def test_spectrum_bin_phase_uses_sample_aligned_window_origin(self):
        sample_rate = 48000
        frequency = 22500.0
        requested_start = 0.380013
        actual_start = int(requested_start * sample_rate) / sample_rate
        reference_time = 0.000017
        initial_phase = 0.731

        # A positive-frequency FFT coefficient for a sine is offset by -pi/2.
        fft_phase = (
            initial_phase + 2.0 * np.pi * frequency * actual_start - 0.5 * np.pi
        )
        measured = MEASUREMENT.phase_at_spectrum_bin(
            fft_phase, frequency, requested_start, sample_rate, reference_time
        )
        expected = initial_phase + 2.0 * np.pi * frequency * reference_time
        error = abs(np.angle(np.exp(1j * (measured - expected))))
        self.assertLess(error, 1e-10)

        # Using the fractional requested start instead of the actual sample
        # origin would introduce a large high-frequency phase error.
        unaligned = (
            fft_phase + 0.5 * np.pi -
            2.0 * np.pi * frequency * (requested_start - reference_time)
        )
        unaligned_error = abs(np.angle(np.exp(1j * (unaligned - expected))))
        self.assertGreater(unaligned_error, 1.0)

    def test_antiphase_stereo_does_not_cancel_the_measurement_signal(self):
        sample_rate = 48000
        duration = 1.8
        time = np.arange(int(sample_rate * duration), dtype=np.float64) / sample_rate
        frequency = 440.123456789
        mono = (
            0.62 * np.sin(2.0 * np.pi * frequency * time + 0.27) +
            0.13 * np.sin(2.0 * np.pi * 2.0007 * frequency * time - 0.4)
        ) * np.exp(-time * 0.55)
        stereo = np.column_stack((mono, -mono))
        stream = io.BytesIO()
        sf.write(stream, stereo, sample_rate, format="WAV", subtype="DOUBLE")
        measured = MEASUREMENT.analyze_wav(
            "INSPiano_Vel03_A4_01.wav", stream.getvalue(),
            strict_format=False,
        )
        self.assertIn(measured["analysis_channel"], ("left", "right", "side"))
        self.assertGreater(measured["sample_rms"], 0.05)
        self.assertGreater(measured["partial_detected_count"], 0)
        self.assertAlmostEqual(
            measured["sample_rms"],
            float(np.sqrt(np.mean(mono * mono))),
            delta=1e-12,
        )
        self.assertTrue(np.isfinite(measured["spectral_centroid_hz"]))
        self.assertTrue(np.isfinite(measured["spectral_flatness"]))
        self.assertGreater(measured["frequency_bin_spacing_hz"], 0.0)
        self.assertGreaterEqual(measured["clipping_fraction"], 0.0)


class NonFrequencyPrecisionTests(unittest.TestCase):
    def test_attack_decay_and_stereo_width_are_recovered_together(self):
        sample_rate = 48000
        duration = 4.0
        time = np.arange(int(sample_rate * duration), dtype=np.float64) / sample_rate
        attack_seconds = 0.030
        decay_seconds = 1.25
        envelope = ((1.0 - np.exp(-time / attack_seconds)) *
                    np.exp(-time / decay_seconds))
        left = 0.72 * envelope * np.sin(
            2.0 * np.pi * 440.123456789 * time + 0.47
        )
        stereo = np.column_stack((left, 0.5 * left))
        stream = io.BytesIO()
        sf.write(stream, stereo, sample_rate, format="WAV", subtype="DOUBLE")
        measured = MEASUREMENT.analyze_wav(
            "INSPiano_Vel03_A4_01.wav", stream.getvalue(),
            strict_format=False,
        )
        self.assertGreater(measured["attack"], 0.035)
        self.assertLess(measured["attack"], 0.080)
        self.assertAlmostEqual(
            measured["decay_t20"], decay_seconds * np.log(10.0), delta=0.18
        )
        self.assertGreater(measured["stereo_corr"], 0.999)
        self.assertAlmostEqual(
            measured["stereo_width_db"], 20.0 * np.log10(1.0 / 3.0), delta=0.12
        )
        self.assertTrue(np.isfinite(measured["envelope"]).all())
        self.assertTrue(np.isfinite(measured["partials"][0]["amplitude"]).all())


class PartialDecayFitTests(unittest.TestCase):
    def setUp(self):
        self.times = np.asarray(MEASUREMENT.PARTIAL_TIMES, dtype=np.float64)
        self.flat_envelope = np.ones_like(self.times)

    def test_recovers_exponential_t20(self):
        expected_t20 = 1.2
        amplitude = np.power(10.0, -self.times / expected_t20)
        measured, points, fitted = MEASUREMENT.partial_decay_fit_t20(
            self.times, amplitude, self.flat_envelope, fallback=2.5
        )
        self.assertTrue(fitted)
        self.assertGreaterEqual(points, 4)
        self.assertAlmostEqual(measured, expected_t20, delta=1e-6)

    def test_non_decaying_curve_uses_fallback(self):
        amplitude = np.linspace(0.8, 1.0, len(self.times))
        measured, points, fitted = MEASUREMENT.partial_decay_fit_t20(
            self.times, amplitude, self.flat_envelope, fallback=2.75
        )
        self.assertFalse(fitted)
        self.assertGreaterEqual(points, 4)
        self.assertEqual(measured, 2.75)

    def test_insufficient_points_uses_fallback(self):
        amplitude = np.zeros_like(self.times)
        measured, points, fitted = MEASUREMENT.partial_decay_fit_t20(
            self.times, amplitude, self.flat_envelope, fallback=3.1
        )
        self.assertFalse(fitted)
        self.assertLess(points, 4)
        self.assertEqual(measured, 3.1)

    def test_decay_fit_is_clamped(self):
        expected_t20 = 40.0
        amplitude = np.power(10.0, -self.times / expected_t20)
        measured, points, fitted = MEASUREMENT.partial_decay_fit_t20(
            self.times, amplitude, self.flat_envelope, fallback=2.5
        )
        self.assertTrue(fitted)
        self.assertGreaterEqual(points, 4)
        self.assertEqual(measured, 18.0)


    def test_soundboard_fallback_returns_24_valid_modes(self):
        modes = MEASUREMENT.select_body_modes([])
        self.assertEqual(len(modes), MEASUREMENT.BODY_MODE_COUNT)
        self.assertEqual(modes, sorted(modes))
        self.assertTrue(all(np.isfinite(mode) and mode > 0.0 for mode in modes))
        self.assertTrue(all(
            (modes[i + 1] - modes[i]) >= 22.0
            for i in range(len(modes) - 1)
        ))


if __name__ == "__main__":
    unittest.main(verbosity=2)
