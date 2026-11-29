"""Autonomous UI acceptance on the real S3 and Android local Telecom account.

Uses the existing serial monitor and actual LVGL pointer hit testing. Never
erases binding, Wi-Fi or call records. Local calls do not use the SIM account.
Screenshots are real RGB565 display snapshots; review against design/最终版.
"""
import argparse
import json
from pathlib import Path
import re
import subprocess
import time

from touch_input_bench import Bench


class DesignBench(Bench):
    def __init__(self, args):
        super().__init__(args.monitor, args.output)
        self.args = args
        self.result = {"scope": "real S3 UI + injected LVGL input + Android local Telecom",
                       "physical_finger": "NOT_RUN", "checks": []}

    def check(self, name, condition, **evidence):
        self.result["checks"].append(dict(name=name, passed=bool(condition), **evidence))
        print(f"UI_CHECK {name} {'PASS' if condition else 'FAIL'}", flush=True)
        if not condition:
            raise AssertionError(name + ': ' + str(evidence))

    def android(self, command, *extra):
        result = subprocess.run([self.args.adb, '-s', self.args.phone, 'shell', 'am', 'start',
            '-n', 'dev.gateway.calltest/.MainActivity', '--es', 'command', command, *extra],
            capture_output=True, text=True, encoding='utf8', timeout=15)
        self.timeline.write(json.dumps(dict(android=command, time=time.time(),
            code=result.returncode, output=result.stdout + result.stderr)) + '\n')
        if result.returncode:
            raise RuntimeError(result.stdout + result.stderr)

    def data(self, command, prefix):
        start = self.send(command)
        return json.loads(self.wait(start, '^' + re.escape(prefix))['line'][len(prefix):])

    def phone(self, phase=None, timeout=12):
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            value = self.data('phone status', 'PHONE ')
            if value['fresh'] and (phase is None or value['phase'] == phase):
                return value
            time.sleep(.2)
        raise TimeoutError(f'actual authenticated phone phase={phase}')

    def tap_action(self, action, index=0):
        for item in self.command('ui controls'):
            fields = dict(re.findall(r'(\w+)=(-?\d+)', item['line']))
            if (item['line'].startswith('UI_CONTROL ') and fields.get('action') == str(action)
                    and fields.get('index') == str(index) and fields.get('enabled') == '1'):
                x, y = int(fields['x']), int(fields['y'])
                w, h = int(fields['width']), int(fields['height'])
                self.check(f'control_{action}_{index}_bounds', 0 <= x < x+w <= 480 and 0 <= y < y+h <= 320,
                           x=x, y=y, width=w, height=h)
                return self.tap(x+w//2, y+h//2,
                                expect=rf'phone_ui: pointer_click action={action} index={index} ')
        raise RuntimeError(f'enabled control missing: {action}/{index}')

    def shot(self, name):
        # Authenticated phone state may arrive before the 250ms UI timer. Force
        # the actual view refresh before taking a transition screenshot, then
        # check its displayed title rather than inferring UI from phone phase.
        self.status('ui status','UI_STATUS')
        before = self.layout()
        if name.startswith('03-'):
            self.check(name+'_active_title',any(v['text']=='AI 通话中' for v in before),labels=before)
        if name.startswith('02-'):
            self.check(name+'_incoming_title',any(v['text']=='来电待接听' for v in before),labels=before)
        self.screenshot(name+'.png')
        lines = self.command('ui layout')
        labels = [json.loads(v['line'][9:]) for v in lines if v['line'].startswith('UI_LABEL ')]
        (self.output/(name+'-layout.json')).write_text(json.dumps(labels, ensure_ascii=False, indent=2),encoding='utf8')
        self.check(name+'_snapshot', bool(labels), labels=len(labels))
        return labels

    def layout(self):
        return [json.loads(v['line'][9:]) for v in self.command('ui layout')
                if v['line'].startswith('UI_LABEL ')]

    def page(self, value):
        status = self.status('ui status', 'UI_STATUS')
        self.check('page_'+str(value), status['page'] == str(value), status=status)
        return status

    def drag(self, x1, y1, x2, y2, duration=800):
        start = self.send(f'ui touch drag {x1} {y1} {x2} {y2} {duration}')
        self.wait(start, '^TOUCH_QUEUED')
        self.wait(start, 'board_touch: injection_done')
        time.sleep(.3)

    def record_state(self, settled=False):
        end=time.monotonic()+15
        previous=None
        stable=0
        while time.monotonic()<end:
            value=self.data('ui records','UI_RECORDS ')
            if not value['loading']:
                position=(value['base'],value['count'],value['scroll_y'])
                stable=stable+1 if previous==position else 0
                if not settled or stable>=2:
                    return value
                previous=position
            time.sleep(.2)
        raise TimeoutError('record cache load')

    def record_swipes(self):
        first=self.record_state()
        self.check('scroll_list_has_records',first['count']>3,records=first)
        clicks=int(self.page(7)['pointer_clicks'])
        seen={}
        def remember(state):
            ids=[row['id'] for row in state['rows']]
            self.check('record_cache_unique',len(ids)==len(set(ids)) and state['count']<=9,records=state)
            for row in state['rows']:
                absolute=state['base']+row['index']
                self.check('record_cache_order',absolute not in seen or seen[absolute]==row['id'],
                           absolute=absolute,id=row['id'])
                seen[absolute]=row['id']
        remember(first)
        # Short, fast, slow and diagonal strokes all go through the real input reader.
        for coords in [(260,180,260,155,200),(260,225,260,75,200),
                       (260,225,300,75,1600),(260,80,230,225,800)]:
            self.drag(*coords)
            current=self.record_state()
            self.check('swipe_does_not_open_record',int(self.page(7)['pointer_clicks'])==clicks,gesture=coords)
            remember(current)
        self.check('record_list_native_scroll',current['base']>0 or current['scroll_y']>0,records=current)
        for _ in range(40):
            current=self.record_state(); remember(current)
            if current['base']+current['count']>=current['total']:
                break
            self.drag(260,225,260,75,600)
            self.check('load_more_stays_in_list',int(self.page(7)['pointer_clicks'])==clicks)
        self.check('scroll_reaches_all_records',len(seen)==first['total'],seen=seen,total=first['total'])
        self.shot('04-records-scrolled')
        for _ in range(40):
            current=self.record_state(); remember(current)
            if current['base']==0 and current['scroll_y']<=1:
                break
            self.drag(260,75,260,230,600)
            self.check('reverse_swipe_stays_in_list',int(self.page(7)['pointer_clicks'])==clicks)
        self.check('reverse_scroll_returns_top',current['base']==0 and current['scroll_y']<=1,records=current)
        self.shot('04-records')
        controls=self.command('ui controls')
        nav=[dict(re.findall(r'(\w+)=(-?\d+)',v['line'])) for v in controls if v['line'].startswith('UI_CONTROL ')]
        self.check('record_navigation_fixed',all(int(v['y'])==280 for v in nav if v.get('action') in ('0','1','2','3')),
                   controls=nav)
        return current

    def record_tests(self):
        self.tap_action(2); self.page(7)
        records=self.record_swipes()
        self.drag(260,225,260,75)
        anchor=self.record_state(settled=True)
        visible=[]
        for item in self.command('ui controls'):
            fields=dict(re.findall(r'(\w+)=(-?\d+)',item['line']))
            if fields.get('action')=='16' and int(fields.get('height','0'))>=50:
                visible.append(int(fields['index']))
        self.check('scrolled_record_has_tappable_row',bool(visible),records=anchor)
        index=visible[0]
        selected_id=anchor['rows'][index]['id']
        self.tap_action(16,index); self.page(8); time.sleep(.5)
        detail=self.data('records status','RECORDS ')
        self.check('scrolled_tap_correct_id',detail['detail']['id']==selected_id,selected=selected_id)
        self.tap_action(20); self.page(7)
        returned=self.record_state()
        self.check('detail_back_keeps_list_position',returned['base']==anchor['base'] and
                   abs(returned['scroll_y']-anchor['scroll_y'])<=1,before=anchor,after=returned)
        for _ in range(20):
            records=self.record_state()
            if records['base']==0 and records['scroll_y']<=1:
                break
            self.drag(260,75,260,230,600)
        self.check('list_top_before_paging',records['base']==0 and records['scroll_y']<=1)
        if records['total']>3:
            self.tap_action(19)
            self.check('record_next',self.record_state()['base']==3)
            self.tap_action(18)
            self.check('record_previous',self.record_state()['base']==0)
        records=self.record_state()
        candidate=next((r['index'] for r in records['rows'] if r['audio_available'] and r['summary']),None)
        if candidate is None:
            candidate=next((r['index'] for r in records['rows'] if r['audio_available']),None)
        self.check('existing_playable_record',candidate is not None)
        selected=records['rows'][candidate]['id']
        self.tap_action(16,candidate); self.page(8); time.sleep(1)
        actual=self.data('records status','RECORDS ')
        self.check('tap_opens_correct_record',actual['detail']['id']==selected,selected=selected,actual=actual['detail']['id'])
        detail_labels=self.shot('05-detail')
        first_header=next((v for v in detail_labels if v['x']>=174 and re.match(r'\d\d:\d\d ',v['text'])),None)
        self.check('detail_entry_at_top',first_header is not None and first_header['y']>=44,header=first_header)
        self.tap_action(23); time.sleep(2)
        playing=self.data('records status','RECORDS ')
        self.check('playback_advances',playing['playback']==1 and playing['position_ms']>0,records=playing)
        self.drag(20,247,100,247); time.sleep(.5)
        moved=self.data('records status','RECORDS ')
        self.check('slider_pointer_seek',moved['position_ms']>playing['position_ms']+1000,records=moved)
        self.tap_action(23); time.sleep(.5)
        paused=self.data('records status','RECORDS ')
        self.check('playback_pauses',paused['playback']==2,records=paused)
        self.drag(100,247,24,247)
        reversed_seek=self.data('records status','RECORDS ')
        self.check('slider_reverse_seek',reversed_seek['position_ms']<paused['position_ms']-1000,records=reversed_seek)
        self.drag(24,247,145,247)
        at_end=self.data('records status','RECORDS ')
        self.check('slider_end_boundary',at_end['position_ms']>=at_end['playback_duration_ms']-1200,records=at_end)
        self.drag(145,247,18,247)
        at_start=self.data('records status','RECORDS ')
        self.check('slider_start_boundary',at_start['position_ms']<=1200,records=at_start)
        self.shot('05-detail-paused')
        before_scroll=self.layout()
        self.drag(350,230,350,80)
        after_scroll=self.layout()
        moved_labels=[dict(text=a['text'],before=a['y'],after=b['y'])
            for a in before_scroll for b in after_scroll
            if a['text']==b['text'] and a['x']>=174 and a['y']>40 and b['y']<a['y']-20]
        self.check('transcript_native_scroll',bool(moved_labels),labels=moved_labels)
        self.shot('05-detail-scrolled')
        self.tap_action(20); self.page(7); time.sleep(.5)
        stopped=self.data('records status','RECORDS ')
        self.check('leave_detail_stops_playback',stopped['playback']==0,records=stopped)
        self.tap_action(16,candidate); self.page(8); time.sleep(.5)
        reopened=self.shot('05-detail-reopened')
        header=next((v for v in reopened if v['text']==first_header['text']),None)
        self.check('detail_reentry_resets_scroll',header is not None and header['y']>=44,header=header)
        self.tap_action(20); self.page(7)
        self.tap_action(1); self.page(0)

    def run(self):
        before = self.phone()
        self.check('no_existing_call', before['phase'] in (0,4), phone=before)
        auto_enabled = bool(before['flags'] & 1)
        try:
            self.command('ui touch grid off')
            self.command('ui home')
            self.page(0)
            if self.args.records_only:
                self.record_tests()
                self.result['result']='PASS'
                return
            self.shot('01-idle')
            self.tap_action(0); self.page(1); self.shot('06-settings')
            self.tap_action(3); self.page(6); self.shot('09-rules-unavailable')
            self.tap_action(7); self.page(1)
            self.tap_action(4); self.page(2)
            time.sleep(12)
            self.shot('07-search')
            blocked=self.command('ui click home')
            self.check('modal_blocks_background',any('UI_CLICK rejected_hidden_or_disabled' in v['line'] for v in blocked))
            self.page(2)
            self.tap_action(7); self.page(1)
            self.command('ui preview hardware'); self.shot('08-hardware-layout-preview')
            self.tap_action(7); self.page(1)
            self.command('ui preview replace'); self.shot('07-replace-layout-preview')
            self.tap_action(7); self.page(1)
            self.tap_action(4); time.sleep(10)
            self.tap_action(10); self.page(4)
            self.shot('08-provision-live')
            self.tap_action(7); self.page(1)
            time.sleep(.7)
            self.check('provision_cancel_retains_binding',self.page(1)['bound']=='1')
            self.tap_action(4); time.sleep(10)
            self.tap_action(10); time.sleep(12)
            state=self.status('ui status','UI_STATUS')
            self.check('provision_terminal_result',state['page']=='5',status=state)
            self.shot('08-provision-result')
            self.tap_action(7)
            self.send('gateway cancel'); time.sleep(.7)
            self.record_tests()
            self.send('phone auto off'); time.sleep(1)
            self.android('incoming')
            self.phone(1)
            self.shot('02-incoming')
            self.tap_action(13)
            self.phone(4)
            self.check('ui_reject_ends_call',True)
            self.android('incoming','--ez','unknown','true')
            self.phone(1)
            self.shot('02-unknown-caller')
            self.tap_action(12)
            self.phone(3)
            self.shot('03-active')
            self.tap_action(15)
            status=self.status('ui status','UI_STATUS')
            self.check('pause_follow',status['following']=='0')
            self.tap_action(14)
            status=self.status('ui status','UI_STATUS')
            self.check('latest_restores_follow',status['following']=='1')
            self.tap_action(13)
            self.phone(4)
            self.check('ui_hangup_ends_call',True)
            self.send('phone auto on'); time.sleep(1)
            self.android('incoming')
            ringing=self.phone(1)
            self.check('three_second_auto_countdown', bool(ringing['flags'] & 2) and ringing['remaining_ms']<=3000,phone=ringing)
            self.phone(3)
            self.check('automatic_answer_active',True)
            self.shot('03-auto-answered')
            self.android('end'); self.phone(4); self.page(0)
            self.android('reference')
            self.phone(3)
            end=time.monotonic()+45
            while time.monotonic()<end:
                status=self.status('ui status','UI_STATUS')
                if int(status['transcripts'])>=2:
                    break
                time.sleep(.5)
            self.check('real_hfp_cloud_transcripts',int(status['transcripts'])>=2,status=status)
            self.shot('03-live-transcripts')
            self.tap_action(15)
            self.check('pause_with_real_text',self.status('ui status','UI_STATUS')['following']=='0')
            self.drag(350,225,350,80)
            self.shot('03-live-review')
            self.tap_action(14)
            self.check('latest_with_real_text',self.status('ui status','UI_STATUS')['following']=='1')
            self.tap_action(13); self.phone(4); self.page(0)
            self.shot('01-returned-idle')
            self.result['result']='PASS'
        except Exception as exc:
            self.result.update(result='FAIL',error=str(exc))
            raise
        finally:
            self.android('end')
            self.send('phone auto on' if auto_enabled else 'phone auto off')
            self.command('ui home')
            self.result['touch']=self.status('ui touch status','TOUCH_STATUS')
            self.result['final_ui']=self.status('ui status','UI_STATUS')
            (self.output/'result.json').write_text(json.dumps(self.result,ensure_ascii=False,indent=2),encoding='utf8')
            self.timeline.close()


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--monitor',default='http://127.0.0.1:7330')
    parser.add_argument('--adb',required=True)
    parser.add_argument('--phone',required=True)
    parser.add_argument('--output',type=Path,required=True)
    parser.add_argument('--records-only',action='store_true')
    DesignBench(parser.parse_args()).run()


if __name__=='__main__':
    main()
