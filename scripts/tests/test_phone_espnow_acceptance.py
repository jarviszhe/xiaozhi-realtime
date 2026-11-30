import copy
import json
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
from phone_espnow_acceptance import assess
from phone_packet_trace import text_hash


def evidence():
    rows = []
    for t in (0, 1, 6, 11, 16, 21, 22):
        state = dict(audio=0 if t in (0, 22) else 3, rate=16000, generation=4, raw_frames=t * 40,
                     raw_bad=t // 5, raw_drop=0, layout_rejected=0, codec_errors=0,
                     tx_errors=0, uptime_ms=1000 + t * 1000, wifi_ready=t in (0, 22),
                     wifi_association_paused=t not in (0, 22), network_mode=True)
        rows.append(dict(time=t, line='STATUS ' + json.dumps(state)))
    rows.append(dict(time=10, line='ESPNOW_CONTROL heartbeat seq=50'))
    return rows


class PhoneEspnowAcceptanceTests(unittest.TestCase):
    def test_checked_snapshot_is_authority_and_any_damaged_checked_line_fails(self):
        checked = []
        keys = ('audio', 'rate', 'generation', 'raw_frames', 'raw_bad', 'raw_drop',
                'layout_rejected', 'codec_errors', 'tx_errors', 'uptime_ms',
                'wifi_ready', 'wifi_association_paused', 'network_mode')
        for row in evidence():
            if not row['line'].startswith('STATUS '):
                checked.append(row)
                continue
            state = json.loads(row['line'][7:])
            line = 'SCO_GATE ' + ' '.join(f'{k}={int(state[k])}' for k in keys)
            checked.append(dict(time=row['time'], line=line+f' hash={text_hash(line)}'))
        # Long human-readable JSON is supplemental when checked snapshots exist.
        rows = checked+[dict(time=12, line='STATUS {"raw_frames":12')]
        report = assess(rows, evidence(), 20)
        self.assertEqual(report['result'], 'ESP_NOW_SCO_GATE_PASS', report)
        self.assertEqual(report['status_source'], 'checked_sco_snapshot')
        self.assertEqual(report['supplemental_legacy_invalid_lines'], 1)
        rows[1] = dict(time=1, line=rows[1]['line'].replace('raw_frames=40 ', 'raw_frames=4 '))
        self.assertIn('corrupt_status_evidence', assess(rows, evidence(), 20)['errors'])

    def test_corrupt_status_is_retained_as_a_gate_failure(self):
        rows = evidence() + [dict(time=12, line='STATUS {"raw_frames":12')]
        report = assess(rows, evidence(), 20)
        self.assertEqual(report['result'], 'FAIL')
        self.assertEqual(report['invalid_status_lines'], 1)
        self.assertIn('corrupt_status_evidence', report['errors'])

    def test_good_call_only_passes_the_named_gate(self):
        report = assess(evidence(), evidence(), 20)
        self.assertEqual(report['result'], 'ESP_NOW_SCO_GATE_PASS', report)
        self.assertIn('checked_status_missing',
                      assess(evidence(), evidence(), 20, require_checked=True)['errors'])

    def test_exactly_one_percent_fails(self):
        rows = evidence()
        final = json.loads(rows[-2]['line'][7:])
        final.update(raw_frames=1000, raw_bad=10)
        rows[-2]['line'] = 'STATUS ' + json.dumps(final)
        self.assertIn('sco_bad_frames_not_strictly_below_one_percent',
                      assess(rows, evidence(), 20)['errors'])

    def test_association_and_stale_control_cannot_pass(self):
        rows = evidence()
        state = json.loads(rows[2]['line'][7:]); state['wifi_ready'] = True
        rows[2]['line'] = 'STATUS ' + json.dumps(state)
        self.assertIn('gateway_associated_during_call', assess(rows, evidence(), 20)['errors'])
        rows = evidence() + [dict(time=15, line='ESPNOW_CONTROL stale; media disabled')]
        self.assertIn('gateway_control_or_runtime_failure', assess(rows, evidence(), 20)['errors'])

    def test_different_sco_generations_cannot_be_combined(self):
        rows = evidence()
        state = json.loads(rows[3]['line'][7:])
        state['generation'] = 5
        rows[3]['line'] = 'STATUS ' + json.dumps(state)
        self.assertIn('missing_or_changed_sco_generation',
                      assess(rows, evidence(), 20)['errors'])
        state['generation'] = 4
        state['audio'] = 0
        rows[3]['line'] = 'STATUS ' + json.dumps(state)
        self.assertIn('multiple_calls_or_sco_gap_in_interval',
                      assess(rows, evidence(), 20)['errors'])

    def test_missing_duration_endpoints_and_counter_reset_fail(self):
        self.assertEqual(assess([], [], 20)['result'], 'FAIL')
        self.assertIn('insufficient_active_duration', assess(evidence(), evidence(), 300)['errors'])
        rows = evidence()[1:]
        self.assertIn('missing_same_call_idle_counter_endpoints', assess(rows, evidence(), 20)['errors'])
        rows = copy.deepcopy(evidence())
        final = json.loads(rows[-2]['line'][7:]); final['uptime_ms'] = 10
        rows[-2]['line'] = 'STATUS ' + json.dumps(final)
        self.assertIn('counter_reset_or_reboot', assess(rows, evidence(), 20)['errors'])


if __name__ == '__main__':
    unittest.main()
