"""Ensure phone waveform checks expose silence and timing faults."""
import importlib.util
from pathlib import Path
import tempfile
import unittest
import wave

try:
    import numpy as np
except ImportError:
    np = None


@unittest.skipIf(np is None, 'numpy required for waveform analysis')
class PhoneWaveformTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        path = Path(__file__).resolve().parents[2] / 'tools/phone_ai_playout_analyze.py'
        spec = importlib.util.spec_from_file_location('phone_waveform', path)
        cls.module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(cls.module)

    def check_audio(self, gap):
        rng = np.random.default_rng(349)
        source = rng.integers(-5000, 5000, 4000).astype(float)
        received = np.r_[np.zeros(600), source, np.zeros(600)]
        if gap:
            received[2200:2400] = 0
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'phone.wav'
            with wave.open(str(path), 'wb') as out:
                out.setnchannels(1)
                out.setsampwidth(2)
                out.setframerate(2000)
                out.writeframes(received.astype('<i2').tobytes())
            return self.module.compare(source, path)

    def test_continuous_reference_preserves_alignment(self):
        result = self.check_audio(False)
        self.assertAlmostEqual(result['global_correlation'], 1)
        self.assertEqual(result['global_offset_ms'], 300)
        self.assertEqual(result['offset_spread_ms'], 0)
        self.assertEqual(result['extra_near_zero_ms_at_global_alignment'], 0)

    def test_missing_speech_is_not_hidden_by_alignment(self):
        result = self.check_audio(True)
        self.assertGreaterEqual(result['extra_near_zero_ms_at_global_alignment'], 100)
        self.assertLess(result['global_correlation'], 0.99)

    def test_repeated_prompt_cannot_select_clean_copy_outside_time_window(self):
        rng = np.random.default_rng(81)
        source = rng.integers(-5000, 5000, 2000).astype(float)
        damaged = source.copy()
        damaged[800:1000] = 0
        received = np.r_[np.zeros(600), damaged, np.zeros(4000), source]
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'repeated.wav'
            with wave.open(str(path), 'wb') as out:
                out.setnchannels(1); out.setsampwidth(2); out.setframerate(2000)
                out.writeframes(received.astype('<i2').tobytes())
            result = self.module.compare(source, path, (100, 500))
        self.assertEqual(result['global_offset_ms'], 300)
        self.assertGreaterEqual(result['extra_near_zero_ms_at_global_alignment'], 100)

    def test_extended_natural_pause_exposes_sustained_timing_step(self):
        rng = np.random.default_rng(51)
        first = rng.integers(-5000, 5000, 1600).astype(float)
        second = rng.integers(-5000, 5000, 6400).astype(float)
        source = np.r_[first, np.zeros(800), second]
        # Rebuffering adds 160 ms inside a real pause, with no missing words.
        received = np.r_[np.zeros(600), first, np.zeros(1120), second, np.zeros(600)]
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'extended-pause.wav'
            with wave.open(str(path), 'wb') as out:
                out.setnchannels(1); out.setsampwidth(2); out.setframerate(2000)
                out.writeframes(received.astype('<i2').tobytes())
            result = self.module.compare(source, path)
        steps = result['sustained_timing_steps']
        self.assertTrue(any(abs(v['offset_change_ms']-160) < 1 for v in steps), result)

    def test_weak_or_isolated_match_is_not_a_sustained_timing_step(self):
        rows = [{'source_ms': i*200, 'offset_ms': offset, 'score': score, 'source_rms': rms}
                for i, (offset, score, rms) in enumerate([
                    (300, .9, 1000), (300, .9, 1000), (490, .5, 1000),
                    (490, .9, 120), (490, .9, 1000), (300, .9, 1000),
                    (300, .9, 1000)])]
        self.assertEqual(self.module.timing_continuity(rows)['sustained_timing_steps'], [])


if __name__ == '__main__':
    unittest.main()
