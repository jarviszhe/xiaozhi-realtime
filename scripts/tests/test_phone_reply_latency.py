import importlib.util
import json
from pathlib import Path
import tempfile
import unittest
import wave

SPEC = importlib.util.spec_from_file_location(
    'phone_reply_latency', Path(__file__).resolve().parents[2]/'tools/phone_reply_latency.py')
latency = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(latency)


class PhoneReplyLatencyTest(unittest.TestCase):
    def test_session_identity_rejects_old_recording_and_media_start_errors(self):
        self.assertFalse(latency.validate_session([], 'paired-new'))
        with self.assertRaisesRegex(ValueError, 'different session'):
            latency.validate_session([], 'paired-new', require_complete=True)
        events = [dict(event='session_request',session='paired-new',frame_timing=True)]
        self.assertFalse(latency.validate_session(events, 'paired-new'))
        events.append(dict(event='media_started'))
        self.assertTrue(latency.validate_session(events, 'paired-new'))
        with self.assertRaisesRegex(ValueError, 'different session'):
            latency.validate_session(events, 'paired-old')
        with self.assertRaisesRegex(ValueError, 'different session'):
            latency.validate_session(events+events[:1], 'paired-new')
        with self.assertRaisesRegex(ValueError, 'failed'):
            latency.validate_session(events+[dict(event='error',message='Session busy')], 'paired-new')
        with self.assertRaisesRegex(ValueError, 'did not finish'):
            latency.validate_session(events, 'paired-new', require_complete=True)
        ended = dict(event='session_end',threads_joined=True)
        self.assertTrue(latency.validate_session(events+[ended], 'paired-new', require_complete=True))
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            self.fixture(folder)
            with self.assertRaisesRegex(ValueError, 'different session'):
                latency.analyze(folder, expected_session='paired-new')

    def test_only_explicit_zero_playback_cancellations_can_be_unpaired(self):
        phone = {'turns':[{'index':1,'measurements':[{'threshold':100,'wait_ms':3000}]}]}
        rows = [{'line':'S3_REPLY_LATENCY token=4294967297 tx100_us=100000000 '
                 'vad_us=100200000 created_us=100210000 first_audio_us=100600000 '
                 'decoded_us=100610000'},
                {'line':'S3_REPLY_CANCELLED token=4294967297 preplay=1 played=0 received=15360'},
                {'line':'S3_REPLY_LATENCY token=4294967299 tx100_us=101000000 '
                 'vad_us=101200000 created_us=101210000 first_audio_us=101600000 '
                 'decoded_us=101610000'},
                {'line':'S3_REPLY_OUTPUT token=4294967299 ready_us=102000000'}]
        report = latency.compare_s3(phone, rows)
        self.assertEqual(report['turns'][0]['s3_cloud_wait_ms'],600)
        self.assertEqual(len(report['cancelled_before_playback']),1)
        self.assertEqual(len(report['cancelled_cloud_timing']),1)
        with self.assertRaisesRegex(ValueError,'Cancelled reply has output'):
            latency.compare_s3(phone,rows+[{'line':'S3_REPLY_OUTPUT token=4294967297 ready_us=100700000'}])
        with self.assertRaisesRegex(ValueError,'zero source playback'):
            latency.compare_s3(phone,[{'line':r['line'].replace('played=0','played=1')} for r in rows])

    def test_paired_durations_do_not_require_aligned_device_clocks(self):
        phone = {'turns':[{'index':1,'measurements':[{'threshold':100,'wait_ms':3000}]}]}
        rows = [{'line':'S3_REPLY_LATENCY token=4294967297 tx100_us=100000000 '
                 'vad_us=100800000 created_us=100900000 first_audio_us=101600000 '
                 'decoded_us=101610000'},
                {'line':'S3_REPLY_OUTPUT token=4294967297 ready_us=102000000'}]
        turn = latency.compare_s3(phone,rows)['turns'][0]
        self.assertEqual(turn['s3_cloud_wait_ms'],1600)
        self.assertEqual(turn['s3_receive_to_voiced_output_ready_ms'],400)
        self.assertEqual(turn['remaining_bridge_and_phone_ms'],1000)
        # Forwarded data is staged at the peer. A cancelled held reply can
        # have a forward endpoint while still having zero audible playback.
        staged = [{'line':'S3_REPLY_OUTPUT token=4294967298 ready_us=102100000 endpoint=forward_ready'},
                  {'line':'S3_REPLY_CANCELLED token=4294967298 preplay=1 played=0 received=480 forwarded=480'}]
        report = latency.compare_s3(phone,rows+staged)
        self.assertIn(4294967298,report['cancelled_forward_endpoints'])
        with self.assertRaisesRegex(ValueError,'Cancelled reply has output'):
            latency.compare_s3(phone,rows+[{'line':r['line'].replace(' endpoint=forward_ready','')} for r in staged])
        with self.assertRaisesRegex(ValueError,'count mismatch'):
            latency.compare_s3(phone,[])
        with self.assertRaisesRegex(ValueError,'Missing first valid'):
            latency.compare_s3(phone,rows[:1])

    def fixture(self, root):
        events = [dict(event='session_request',frame_timing=True,rate=16000),
                  dict(event='speech_started',elapsed_ms=1000)]
        (root/'events.jsonl').write_text('\n'.join(json.dumps(row) for row in events))
        # Last voiced write ends at 1040 ms. Subsequent silence must not move it.
        tx = [(1000,0), (1020,1000), (1040,0), (1060,0), (1080,0)]
        # Isolated spike at 1200 ms, real consecutive reply starts at 1300 ms.
        rx = [(1180,0), (1200,1000), (1220,0), (1240,0), (1260,0),
              (1280,0), (1300,1000), (1320,1000), (1340,1000)]
        for name, frames in [('playback',tx),('capture',rx)]:
            raw = b''.join(latency.RECORD.pack(i*320, ms*1_000_000,
                (ms+20)*1_000_000, amplitude**2*320,320,amplitude)
                for i,(ms,amplitude) in enumerate(frames))
            (root/(name+'-timing.bin')).write_bytes(raw)
        (root/'downlink.pcm').write_bytes(bytes(len(tx)*320*2))
        with wave.open(str(root/'uplink.wav'),'wb') as audio:
            audio.setnchannels(1)
            audio.setsampwidth(2)
            audio.setframerate(16000)
            audio.writeframes(bytes(len(rx)*320*2))

    def test_gateway_watermark_is_an_observation_with_same_clock(self):
        phone = {'turns':[{'index':1,'measurements':[{'threshold':100,'wait_ms':3000}]}]}
        rows = [{'line':'S3_REPLY_LATENCY token=4294967297 tx100_us=100000000 '
                 'vad_us=100800000 created_us=100900000 first_audio_us=101600000 '
                 'decoded_us=101610000'},
                {'line':'S3_REPLY_OUTPUT token=4294967297 ready_us=102000004'},
                {'line':'S3_REPLY_GATEWAY token=4294967297 first_ready_us=102000000 '
                 'observed_us=102500000 end_sequence=42 consumed_samples=6720'}]
        report = latency.compare_s3(phone,rows)
        self.assertIn('Concealment',report['gateway_observation_scope'])
        turn = report['turns'][0]
        self.assertEqual(turn['s3_output_to_gateway_observed_ms'],500)
        self.assertAlmostEqual(turn['gateway_observation_residual_ms'],499.996)
        # A one-sided/misaligned observation must not silently produce stages.
        with self.assertRaisesRegex(ValueError,'unmatched gateway'):
            latency.compare_s3(phone, rows[:2]+[{'line':rows[2]['line'].replace(
                'token=4294967297','token=4294967298')}])
        with self.assertRaisesRegex(ValueError,'Duplicate gateway'):
            latency.compare_s3(phone,rows+[rows[-1]])
        with self.assertRaisesRegex(ValueError,'does not match'):
            latency.compare_s3(phone,rows[:2]+[{'line':rows[2]['line'].replace(
                'observed_us=102500000','observed_us=101500000')}])

    def test_silence_does_not_move_start_and_spike_is_separate(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            self.fixture(root)
            measurement = latency.analyze(root)['turns'][0]['measurements'][1]
            self.assertEqual(measurement['last_voiced_write_ns'],1040_000_000)
            self.assertEqual(measurement['wait_ms'],180)
            self.assertEqual(measurement['sustained_onset_wait_ms'],280)

    def test_truncated_or_missing_frame_evidence_rejected(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            self.fixture(root)
            path = root/'capture-timing.bin'
            original = path.read_bytes()
            path.write_bytes(original[:-1])
            with self.assertRaisesRegex(ValueError,'Truncated'):
                latency.analyze(root)
            path.write_bytes(original[:-latency.RECORD.size])
            with self.assertRaisesRegex(ValueError,'does not cover'):
                latency.analyze(root)


if __name__ == '__main__':
    unittest.main()
