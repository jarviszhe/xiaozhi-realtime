import importlib.util
import json
from pathlib import Path
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location('phone_packet_trace', ROOT/'tools/phone_packet_trace.py')
trace = importlib.util.module_from_spec(spec)
spec.loader.exec_module(trace)


def packet(**changes):
    row = dict(sid=7,gen=2,dir=0,seq=1,mask=0,q=0,s=0,c=0,r=0,t=0,p=0,u=0,
               rx=0,attempts=0,errors=0)
    row.update(changes)
    return row


def capture(records, began):
    return dict(records={(r['sid'],r['gen'],r['dir'],r['seq']):r for r in records},
                summary=dict(began_us=began,overwritten=0,expired=0))


class PhonePacketTraceTests(unittest.TestCase):
    def test_paginated_export_integrity_contiguity_and_corruption(self):
        def page(offset, total, sequence):
            payload = 'MEDIA_PACKET ' + ' '.join(f'{k}={v}' for k, v in
                                                packet(seq=sequence).items())
            return [dict(line=f'MEDIA_TRACE_PAGE began_us=100 overwritten=0 expired=0 '
                              f'offset={offset} limit=1 total={total} hash=1'),
                    dict(line=payload + f' hash={trace.text_hash(payload)}'),
                    dict(line=f'MEDIA_TRACE_PAGE_END count=1 next={offset+1} '
                              f'done={int(offset+1==total)}')]
        rows = page(0, 2, 1) + page(1, 2, 2)
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp)/'pages.jsonl'
            def write(value):
                path.write_text('\n'.join(json.dumps(r) for r in value), encoding='utf8')
            write([dict(line='unrelated log')] + rows)
            self.assertEqual(len(trace.parse(path)['records']), 2)
            damaged = [dict(r) for r in rows]
            damaged[1]['line'] = damaged[1]['line'].replace('seq=1 ', 'seq=9 ')
            write(damaged)
            with self.assertRaisesRegex(ValueError, 'checksum mismatch'):
                trace.parse(path)
            write(rows[3:])
            with self.assertRaisesRegex(ValueError, 'page gap'):
                trace.parse(path)
            write(rows[:3])
            with self.assertRaisesRegex(ValueError, 'incomplete paginated'):
                trace.parse(path)
            write(page(0, 2, 1) + page(1, 2, 1))
            with self.assertRaisesRegex(ValueError, 'duplicate diagnostic'):
                trace.parse(path)

    def test_parse_saved_utf8_and_bom_dump(self):
        rows = [dict(line='MEDIA_TRACE_BEGIN began_us=100 overwritten=0 expired=0'),
                dict(line='MEDIA_PACKET ' + ' '.join(f'{k}={v}' for k, v in
                                                   packet(q=1, mask=256).items())),
                dict(line='MEDIA_TRACE_END count=1')]
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp)/'packets.jsonl'
            for encoding in ('utf8', 'utf-8-sig'):
                path.write_text('\n'.join(json.dumps(r) for r in rows), encoding=encoding)
                result = trace.parse(path)
                self.assertEqual(result['summary']['began_us'], 100)
                self.assertEqual(result['records'][(7, 2, 0, 1)]['q'], 1)

    def test_corrupt_serial_packet_cannot_be_used_as_loss_evidence(self):
        rows = [dict(line='MEDIA_TRACE_BEGIN began_us=100 overwritten=0 expired=0'),
                dict(line='MEDIA_PACKET sid=7 gen=2 dir=0 eq=1 mask=256'),
                dict(line='MEDIA_TRACE_END count=1')]
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp)/'corrupt.jsonl'
            path.write_text('\n'.join(json.dumps(r) for r in rows), encoding='utf8')
            with self.assertRaisesRegex(ValueError, 'loss denominator is invalid'):
                trace.parse(path)

    def test_queue_failure_duplicates_generation_and_consumption_are_separate(self):
        s3 = capture([packet(mask=256,q=1,s=1001,c=2001),
                      packet(seq=2,mask=256,q=2,s=1002),
                      packet(seq=3,mask=1,q=3,errors=1)],1000000)
        gateway = capture([packet(r=5001,t=6001,p=405001,rx=2),
                           packet(gen=3,seq=2,r=5002,t=6002,rx=1)],10000000)
        result = trace.compare(s3,gateway)['directions']['s3_to_gateway']
        self.assertEqual(result['queued_unique'],2)
        self.assertEqual(result['submitted_not_observed'],1)
        self.assertEqual(result['missing_identities'],[(7,2,0,2)])
        self.assertEqual(result['duplicate_receptions'],1)
        self.assertEqual(result['sender_error_records'],1)
        self.assertEqual(result['local_stages']['gateway_receive_to_first_pcm_consume_ms']['mean'],400)

    def test_clock_estimate_retains_uncertainty_and_rejects_inconsistent_calibration(self):
        s3 = capture([packet(mask=256,q=1001,s=2001,c=3001)],1000000)
        gateway = capture([packet(r=10001,t=11001,p=410001,rx=1)],10000000)
        samples = [dict(port='COM3',device_us=1000000,request_host_us=100999000,
                        received_host_us=101001000),
                   dict(port='COM5',device_us=10000000,request_host_us=100999000,
                        received_host_us=101001000)]
        result = trace.calibrated_links(s3,gateway,samples,0)['directions']['s3_to_gateway']
        self.assertEqual(result['packet_bounds'][0]['lower_ms'],6)
        self.assertEqual(result['packet_bounds'][0]['upper_ms'],10)
        samples.append(dict(port='COM3',device_us=1000001,request_host_us=102000000,
                            received_host_us=102000001))
        with self.assertRaisesRegex(ValueError,'drift bound'):
            trace.calibrated_links(s3,gateway,samples,0)
        with self.assertRaisesRegex(ValueError,'timestamp order'):
            trace.interval(dict(q=2000,s=1000),'q','s')

    def test_reply_endpoints_join_exact_voiced_packet_and_reject_missing_input(self):
        s3 = capture([packet(q=1001,s=1101,mask=256),
                      packet(dir=1,seq=4,r=101,u=501,mask=32768)],1000000)
        gateway = capture([packet(r=2001,t=2101,p=402001),
                           packet(dir=1,seq=4,q=1,s=101,mask=256)],9000000)
        serial = [dict(line='S3_REPLY_LATENCY token=8 tx100_us=1000500 '
                       'vad_us=1000600 first_audio_us=1000800'),
                  dict(line='S3_REPLY_OUTPUT token=8 session=7 generation=2 '
                       'sequence=1 ready_us=1000900')]
        turn = trace.reply_stages(s3,gateway,serial)['turns'][0]
        self.assertEqual(turn['last_voiced_uplink_identity'],(7,2,1,4))
        self.assertEqual(turn['first_voiced_downlink_identity'],(7,2,0,1))
        self.assertEqual(turn['local_ms']['s3_input_receive_to_cloud_submit'],.4)
        self.assertEqual(turn['local_ms']['gateway_receive_to_first_pcm_consume'],400)
        # A resumed question can cancel before any cloud audio arrived; retain
        # the cancellation without demanding a nonexistent first-audio event.
        cancelled = dict(line='S3_REPLY_CANCELLED token=9 preplay=1 played=0 received=0')
        self.assertEqual(trace.reply_stages(s3,gateway,serial+[cancelled])['cancelled_tokens'],[9])
        staged = dict(line='S3_REPLY_OUTPUT token=9 session=7 generation=2 '
                      'sequence=2 ready_us=1000950 endpoint=forward_ready')
        self.assertIn(9,trace.reply_stages(s3,gateway,serial+[staged,cancelled])['cancelled_forward_endpoints'])
        with self.assertRaisesRegex(ValueError,'audible output'):
            trace.reply_stages(s3,gateway,serial+[dict(line=staged['line'].replace(' endpoint=forward_ready','')),cancelled])
        s3['records'][(7,2,1,4)]['u'] += 1
        with self.assertRaisesRegex(ValueError,'unique uplink'):
            trace.reply_stages(s3,gateway,serial)
