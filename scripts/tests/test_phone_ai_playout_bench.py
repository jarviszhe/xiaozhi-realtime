"""Do not count empty route transitions as completed AI replies."""
import importlib.util
from pathlib import Path
import sys
import unittest


class PhonePlayoutBenchTests(unittest.TestCase):
    def load_module(self):
        directory = Path(__file__).resolve().parents[2] / 'tools'
        sys.path.insert(0, str(directory))
        try:
            spec = importlib.util.spec_from_file_location('playout_bench', directory / 'phone_ai_playout_bench.py')
            module = importlib.util.module_from_spec(spec)
            spec.loader.exec_module(module)
        finally:
            sys.path.pop(0)
        return module

    def test_cancelled_call_empty_idle_is_not_a_reply(self):
        module = self.load_module()
        rows = [{'line': 'AI_PLAYOUT state=0 received=0 played=0 underruns=0 refill_ms=0'},
                {'line': 'AI_PLAYOUT state=2 received=960 played=480'},
                {'line': 'AI_PLAYOUT state=0 received=960 played=960 underruns=0 refill_ms=0'}]
        self.assertEqual(module.drained_replies(rows),
                         [dict(state='0', received='960', played='960', underruns='0', refill_ms='0')])

    def test_transient_status_delay_preserves_media_and_records_recovery(self):
        module = self.load_module()
        episodes = []
        control = module.ControlContinuity(episodes)
        self.assertFalse(control.observe(dict(ai='5', ready='1', fresh='0'), 100))
        self.assertFalse(control.observe(dict(ai='5', ready='1', fresh='0'), 101))
        self.assertTrue(control.observe(dict(ai='5', ready='1', fresh='1'), 102))
        self.assertEqual(episodes, [dict(started_at=100, recovered_at=102, duration_ms=2000)])

    def test_stale_timeout_and_disconnect_are_not_masked(self):
        module = self.load_module()
        control = module.ControlContinuity([])
        self.assertFalse(control.observe(dict(ai='5', ready='1', fresh='0'), 100))
        with self.assertRaisesRegex(RuntimeError, 'stale'):
            control.observe(dict(ai='5', ready='1', fresh='0'), 105)
        with self.assertRaisesRegex(RuntimeError, 'failed'):
            module.ControlContinuity([]).observe(dict(ai='5', ready='0', fresh='1'), 100)

    def test_listening_before_final_response_does_not_allow_hangup(self):
        module = self.load_module()
        done = {'line': 'AI_PLAYOUT state=0 received=960 played=960 underruns=0 refill_ms=0'}
        self.assertFalse(module.final_reply_drained([done], 2, dict(ai='3')))
        self.assertFalse(module.final_reply_drained([done, done], 2, dict(ai='5')))
        self.assertTrue(module.final_reply_drained([done, done], 2, dict(ai='3')))

    def test_recording_uses_this_runs_begin_event_and_rejects_split_calls(self):
        module = self.load_module()
        rows = [{'line': 'call_records: begin id=0000004c-f03ac712 call_id=2 state=recording'},
                {'line': 'call_records: begin id=0000004d-12345678 call_id=3 state=recording'}]
        self.assertEqual(module.recording_for_call(rows, 2), '0000004c-f03ac712')
        with self.assertRaisesRegex(RuntimeError, 'observed 0'):
            module.recording_for_call([], 2)
        rows.append({'line': 'call_records: begin id=0000004e-12345678 call_id=2 state=recording'})
        with self.assertRaisesRegex(RuntimeError, 'observed 2'):
            module.recording_for_call(rows, 2)


if __name__ == '__main__':
    unittest.main()
