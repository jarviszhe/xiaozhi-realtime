"""Join diagnostic HFAP packet identities without subtracting unsynchronized clocks.

Capture commands are explicit; this tool only reads saved JSONL/JSON files.
Local queue durations use each device's monotonic microsecond clock. Missing
receiver observations are application-path losses, not pure radio loss rates.
"""
import argparse
import json
from pathlib import Path
import re
import statistics


def fields(line):
    return {key: int(value) for key, value in re.findall(r'(\w+)=([0-9]+)', line)}


PACKET_KEYS = ('sid', 'gen', 'dir', 'seq', 'mask', 'q', 's', 'c',
               'r', 't', 'p', 'u', 'rx', 'attempts', 'errors')
PACKET_PATTERN = 'MEDIA_PACKET ' + ' '.join(key + r'=\d+' for key in PACKET_KEYS)


def text_hash(text):
    value = 2166136261
    for byte in text.encode('ascii'):
        value = ((value ^ byte) * 16777619) & 0xffffffff
    return value


def parse_page(rows):
    headers = [r['line'] for r in rows if r['line'].startswith('MEDIA_TRACE_PAGE ')]
    ends = [r['line'] for r in rows if r['line'].startswith('MEDIA_TRACE_PAGE_END ')]
    if len(headers) != 1 or len(ends) != 1:
        raise ValueError('missing or duplicate diagnostic page boundary')
    header, end = fields(headers[0]), fields(ends[0])
    required = ('began_us', 'overwritten', 'expired', 'offset', 'limit', 'total', 'hash')
    if any(k not in header for k in required) or any(k not in end for k in ('count', 'next', 'done')):
        raise ValueError('corrupt diagnostic page boundary')
    if header['hash'] != 1 or not 1 <= header['limit'] <= 64 or header['total'] > 8192:
        raise ValueError('invalid diagnostic page header')
    records = {}
    for row in rows:
        line = row['line']
        if not line.startswith('MEDIA_PACKET '):
            continue
        if not re.fullmatch(PACKET_PATTERN + r' hash=\d+', line):
            raise ValueError('corrupt diagnostic packet; loss denominator is invalid')
        payload, checksum = line.rsplit(' hash=', 1)
        if text_hash(payload) != int(checksum):
            raise ValueError('diagnostic packet checksum mismatch')
        value = fields(payload)
        key = tuple(value[x] for x in ('sid', 'gen', 'dir', 'seq'))
        if key in records:
            raise ValueError('duplicate diagnostic record')
        records[key] = value
    count = min(header['limit'], header['total'] - header['offset'])
    if count < 0 or end['count'] != count or len(records) != count or \
            end['next'] != header['offset'] + count or \
            end['done'] != int(end['next'] == header['total']):
        raise ValueError('incomplete diagnostic page')
    return dict(header=header, end=end, records=records)


def parse(path):
    text = Path(path).read_text(encoding='utf-8-sig')
    try:
        value = json.loads(text)
        rows = value if isinstance(value, list) else [value]
    except json.JSONDecodeError:
        rows = [json.loads(line) for line in text.splitlines() if line.strip()]
    if any(r['line'].startswith('MEDIA_TRACE_PAGE ') for r in rows):
        pages, current = [], None
        for row in rows:
            if row['line'].startswith('MEDIA_TRACE_PAGE '):
                if current:
                    pages.append(parse_page(current))
                current = []
            if current is not None:
                current.append(row)
        if current:
            pages.append(parse_page(current))
        first, records, offset = pages[0]['header'], {}, 0
        for page in pages:
            header = page['header']
            if header['offset'] != offset or any(header[k] != first[k] for k in
                    ('began_us', 'overwritten', 'expired', 'total', 'hash')):
                raise ValueError('diagnostic page gap or capture changed')
            if records.keys() & page['records'].keys():
                raise ValueError('duplicate diagnostic record')
            records.update(page['records'])
            offset = page['end']['next']
        if offset != first['total'] or not pages[-1]['end']['done']:
            raise ValueError('incomplete paginated dump')
        if first['overwritten'] or first['expired']:
            raise ValueError('diagnostic capture overflowed; no valid loss denominator')
        return dict(summary=first, records=records)
    records, summary, end = {}, None, None
    for row in rows:
        line = row['line']
        if line.startswith('MEDIA_TRACE_BEGIN '):
            if summary is not None:
                raise ValueError('multiple dumps: supply one capture per device')
            summary = fields(line)
        elif line.startswith('MEDIA_PACKET '):
            value = fields(line)
            if not re.fullmatch(PACKET_PATTERN, line):
                raise ValueError('corrupt diagnostic packet; loss denominator is invalid')
            key = tuple(value[x] for x in ('sid', 'gen', 'dir', 'seq'))
            if key in records:
                raise ValueError('duplicate diagnostic record')
            records[key] = value
        elif line.startswith('MEDIA_TRACE_END '):
            end = fields(line)
    if summary is None or end is None or end['count'] != len(records):
        raise ValueError('incomplete dump or missing diagnostic records')
    if summary['overwritten'] or summary['expired']:
        raise ValueError('diagnostic capture overflowed; no valid loss denominator')
    return dict(summary=summary, records=records)


def clock_bounds(samples, port, device_us, drift_ppm):
    bounds = []
    for sample in samples:
        if sample['port'] != port:
            continue
        # Explicit oscillator-drift assumption; no host/device clock subtraction
        # is used until this bounded calibration has been applied.
        drift = abs(device_us-sample['device_us'])*drift_ppm/1e6
        bounds.append((sample['request_host_us']-sample['device_us']-drift,
                       sample['received_host_us']-sample['device_us']+drift))
    if not bounds:
        raise ValueError('missing clock calibration for '+port)
    low, high = max(b[0] for b in bounds), min(b[1] for b in bounds)
    if low > high:
        raise ValueError('clock observations violate drift bound; no one-way estimate')
    return low, high


def calibrated_links(s3, gateway, samples, drift_ppm):
    result = {'assumed_maximum_clock_drift_ppm': drift_ppm,
              'scope': 'ESP-NOW API attempt to remote receive callback, including radio queue, '
                       'retries and timestamp calibration uncertainty; not pure RF time.', 'directions': {}}
    for direction, name, sender, receiver, sender_port, receiver_port in (
            (0,'s3_to_gateway',s3,gateway,'COM3','COM5'),
            (1,'gateway_to_s3',gateway,s3,'COM5','COM3')):
        intervals, widths, packets = [], [], []
        for key, tx in sender['records'].items():
            rx = receiver['records'].get(key)
            if key[2] != direction or not tx.get('s') or not rx or not rx.get('r'):
                continue
            sent = sender['summary']['began_us']+tx['s']-1
            received = receiver['summary']['began_us']+rx['r']-1
            slo, shi = clock_bounds(samples,sender_port,sent,drift_ppm)
            rlo, rhi = clock_bounds(samples,receiver_port,received,drift_ppm)
            low, high = received+rlo-sent-shi, received+rhi-sent-slo
            if high < 0:
                raise ValueError('negative calibrated upper bound')
            low = max(0, low)
            intervals.append(((low+high)/2)/1000)
            widths.append((high-low)/1000)
            packets.append(dict(identity=key,lower_ms=round(low/1000,3),
                                upper_ms=round(high/1000,3)))
        result['directions'][name] = dict(midpoint_ms=stats(intervals),
            uncertainty_width_ms=stats(widths),packet_bounds=packets)
    return result


def stats(values):
    if not values:
        return dict(count=0)
    values = sorted(values)
    return dict(count=len(values), mean=round(statistics.mean(values), 3),
                p50=round(statistics.median(values), 3),
                p95=round(values[min(len(values)-1, int(.95 * len(values)))], 3),
                minimum=round(values[0], 3), maximum=round(values[-1], 3))


def interval(row, begin, end):
    if not row.get(begin) or not row.get(end):
        return None
    result = (row[end]-row[begin])/1000
    if result < 0:
        raise ValueError('local timestamp order invalid')
    return result


def reply_stages(s3, gateway, serial, links=None):
    """Match actual voiced endpoints by identity, using only local durations."""
    cloud, outputs, cancelled, forwarded = {}, {}, set(), set()
    for row in serial:
        line, value = row['line'], fields(row['line'])
        if 'S3_REPLY_LATENCY ' in line or 'S3_REPLY_OUTPUT ' in line:
            target = cloud if 'S3_REPLY_LATENCY ' in line else outputs
            if value['token'] in target:
                raise ValueError('duplicate reply endpoint')
            target[value['token']] = value
            if 'S3_REPLY_OUTPUT ' in line and 'endpoint=forward_ready' in line:
                forwarded.add(value['token'])
        elif 'S3_REPLY_CANCELLED ' in line:
            if value.get('preplay') != 1 or value.get('played') != 0:
                raise ValueError('reply cancellation does not prove zero playback')
            cancelled.add(value['token'])
    if set(outputs) & cancelled - forwarded:
        raise ValueError('cancelled reply has an audible output endpoint')
    cancelled_outputs = {token: value for token, value in outputs.items() if token in cancelled}
    outputs = {token: value for token, value in outputs.items() if token not in cancelled}
    if not outputs or set(cloud) - cancelled != set(outputs):
        raise ValueError('incomplete or unmatched reply endpoints')
    bounds = {}
    if links:
        for name, direction in links['directions'].items():
            bounds[name] = {tuple(v['identity']): v for v in direction['packet_bounds']}
    result = dict(scope='Per-reply voiced HFAP packet identities. Local durations use one '
                  'device clock. Link intervals retain calibration uncertainty. Gateway PCM '
                  'consumption precedes HFP encoding and phone reception; it is not phone audio.',
                  cancelled_tokens=sorted(cancelled), cancelled_forward_endpoints=cancelled_outputs,
                  turns=[])
    for token, output in sorted(outputs.items(), key=lambda item: item[1]['ready_us']):
        event = cloud[token]
        key = (output['session'], output['generation'], 0, output['sequence'])
        tx, rx = s3['records'].get(key), gateway['records'].get(key)
        if not tx or not rx or not rx['p'] or not tx['s'] or rx['errors'] & 32:
            raise ValueError('voiced reply packet missing or concealed')
        uplink = [(k, v) for k, v in s3['records'].items() if k[2] == 1 and
                  k[:2] == key[:2] and v['mask'] & (1 << 15) and
                  s3['summary']['began_us'] + v['u'] - 1 == event['tx100_us']]
        if len(uplink) != 1:
            raise ValueError('last voiced cloud submission has no unique uplink packet')
        up_key, up_rx = uplink[0]
        up_tx = gateway['records'].get(up_key)
        if not up_tx or not up_tx['s']:
            raise ValueError('last voiced uplink missing sender observation')
        queued_us = s3['summary']['began_us'] + tx['q'] - 1
        if not event['tx100_us'] <= event['vad_us'] <= event['first_audio_us'] <= output['ready_us'] <= queued_us:
            raise ValueError('reply endpoint order invalid')
        turn = dict(token=token, last_voiced_uplink_identity=up_key,
                    first_voiced_downlink_identity=key,
                    local_ms=dict(
                        s3_input_receive_to_cloud_submit=interval(up_rx, 'r', 'u'),
                        gateway_uplink_sender_queue=interval(up_tx, 'q', 's'),
                        s3_cloud_wait=(event['first_audio_us']-event['tx100_us'])/1000,
                        s3_input_to_vad=(event['vad_us']-event['tx100_us'])/1000,
                        s3_vad_to_first_audio=(event['first_audio_us']-event['vad_us'])/1000,
                        s3_first_audio_to_voiced_output=(output['ready_us']-event['first_audio_us'])/1000,
                        s3_voiced_output_to_queue=(queued_us-output['ready_us'])/1000,
                        s3_downlink_sender_queue=interval(tx, 'q', 's'),
                        gateway_receive_to_first_pcm_consume=interval(rx, 'r', 'p')))
        if links:
            turn['link_bounds_ms'] = {
                name: bounds[name][identity] for name, identity in (
                    ('gateway_to_s3', up_key), ('s3_to_gateway', key))}
        result['turns'].append(turn)
    return result


def compare(s3, gateway):
    result = {'scope': __doc__, 'cross_device_one_way_ms': 'NOT_MEASURED_CLOCKS_UNSYNCHRONIZED',
              'directions': {}}
    for direction, name, sender, receiver in (
            (0, 's3_to_gateway', s3, gateway), (1, 'gateway_to_s3', gateway, s3)):
        tx = {k: v for k, v in sender['records'].items() if k[2] == direction}
        rx = {k: v for k, v in receiver['records'].items() if k[2] == direction}
        accepted = {k: v for k, v in tx.items() if v['mask'] & (1 << 8)}
        observed = {k: v for k, v in rx.items() if v['r']}
        missing = sorted(set(accepted) - set(observed))
        application_consumption_missing = sorted(k for k in accepted if
            k in observed and not observed[k].get('p' if direction == 0 else 'u'))
        stages = {}
        for title, values, begin, end in (
                ('sender_queue_ms', accepted.values(), 'q', 's'),
                ('sender_api_to_first_callback_ms', accepted.values(), 's', 'c'),
                ('receiver_queue_ms', observed.values(), 'r', 't'),
                ('gateway_receive_to_first_pcm_consume_ms', observed.values(), 'r', 'p'),
                ('s3_receive_to_cloud_submit_ms', observed.values(), 'r', 'u')):
            intervals = [interval(v, begin, end) for v in values]
            stages[title] = stats([v for v in intervals if v is not None])
        result['directions'][name] = dict(
            queued_unique=len(accepted), received_unique=len(observed),
            api_accepted_unique=sum(bool(v['mask'] & (1 << 9)) for v in tx.values()),
            successful_callback_unique=sum(bool(v['mask'] & (1 << 10)) for v in tx.values()),
            submitted_not_observed=len(missing),
            submitted_not_observed_percent=round(100*len(missing)/len(accepted), 5) if accepted else None,
            missing_identities=missing, received_without_local_submission=sorted(set(observed)-set(accepted)),
            observed_not_consumed_or_uploaded=len(application_consumption_missing),
            not_consumed_or_uploaded_identities=application_consumption_missing,
            duplicate_receptions=sum(max(0, v['rx']-1) for v in observed.values()),
            sender_error_records=sum(bool(v['errors']) for v in tx.values()),
            receiver_error_records=sum(bool(v['errors']) for v in rx.values()),
            scope_of_absent_upload='During half duplex playback S3 intentionally stops cloud input; '
                                  'absence of upload is not transport loss.',
            local_stages=stages)
    return result


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--s3', required=True, type=Path)
    p.add_argument('--gateway', required=True, type=Path)
    p.add_argument('--output', required=True, type=Path)
    p.add_argument('--clock-calibration', type=Path)
    p.add_argument('--max-drift-ppm', type=float, default=100)
    p.add_argument('--s3-result', type=Path,
                   help='Same-call paired benchmark result.json to join voiced packet endpoints')
    args = p.parse_args()
    s3, gateway = parse(args.s3), parse(args.gateway)
    result = compare(s3, gateway)
    if args.clock_calibration:
        result['calibrated_links'] = calibrated_links(s3,gateway,
            json.loads(args.clock_calibration.read_text(encoding='utf8')),args.max_drift_ppm)
        result['cross_device_one_way_ms'] = 'BOUNDED_ESTIMATE_WITH_EXPLICIT_DRIFT_ASSUMPTION'
    if args.s3_result:
        result['reply_stages'] = reply_stages(s3, gateway, json.loads(
            args.s3_result.read_text(encoding='utf-8-sig'))['serial'], result.get('calibrated_links'))
    with args.output.open('x', encoding='utf8') as f:
        json.dump(result, f, ensure_ascii=False, indent=2)
    print(json.dumps({k: {n:v for n,v in d.items() if 'identities' not in n}
                      for k,d in result['directions'].items()}, indent=2))
