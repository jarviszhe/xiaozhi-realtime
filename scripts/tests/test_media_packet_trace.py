"""Packet identities survive duplicates, queue failures, wrap and trace limits."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
CC = os.environ.get('ESPNOW_TEST_CC') or shutil.which('cc')


@unittest.skipUnless(CC, 'requires native C compiler')
class MediaPacketTraceTests(unittest.TestCase):
    def test_packet_identity_stages_limits_and_duplicate_counters(self):
        code = r'''
#include "media_packet_trace.h"
#include <assert.h>
#include <stdlib.h>
#include <stdio.h>
int main(void) {
    assert(media_trace_text_hash("hello",5)==UINT32_C(0x4f9f2cab));
    assert(media_trace_text_hash("",0)==UINT32_C(2166136261));
    media_packet_trace_t t = {.began_us=1000000};
    t.records=calloc(MEDIA_TRACE_RECORDS,sizeof(*t.records));assert(t.records);
    media_trace_key_t k={123,7,0,0};
    media_trace_note(&t,&k,MEDIA_TRACE_QUEUE,1000100,0);
    assert(!media_trace_find(&t,&k,false)); // inactive: no record
    t.active=true;
    media_trace_note(&t,&k,MEDIA_TRACE_QUEUE,1000100,1);
    assert(media_trace_find(&t,&k,false)->us[0]==101 && !(media_trace_find(&t,&k,false)->seen&256));
    media_trace_note(&t,&k,MEDIA_TRACE_QUEUE,1000200,0);
    assert(media_trace_find(&t,&k,false)->us[0]==101 && (media_trace_find(&t,&k,false)->seen&256));
    media_trace_note(&t,&k,MEDIA_TRACE_SEND,1000300,0);
    media_trace_note(&t,&k,MEDIA_TRACE_DONE,1000400,4);
    media_trace_note(&t,&k,MEDIA_TRACE_SEND,1000500,0);
    media_trace_note(&t,&k,MEDIA_TRACE_DONE,1000600,0);
    assert(media_trace_find(&t,&k,false)->attempts==2 && media_trace_find(&t,&k,false)->errors==5);
    assert(media_trace_find(&t,&k,false)->us[2]==401); // first callback, retry failures retained
    k.direction=1;
    media_trace_note(&t,&k,MEDIA_TRACE_RECEIVE,1000500,0);
    media_trace_note(&t,&k,MEDIA_TRACE_RECEIVE,1000600,0);
    media_trace_note(&t,&k,MEDIA_TRACE_UPLOAD,1000700,0);
    assert(media_trace_find(&t,&k,false)->receptions==2);
    assert(media_trace_find(&t,&k,false)->us[6]==701);
    k.direction=0;assert(media_trace_find(&t,&k,false)->receptions==0); // independent directions
    k.direction=0;k.sequence=MEDIA_TRACE_SLOTS;
    media_trace_note(&t,&k,MEDIA_TRACE_CONSUME,1000800,32);
    assert(t.overwritten==0 && media_trace_find(&t,&k,false)->sequence==MEDIA_TRACE_SLOTS);
    assert(media_trace_find(&t,&k,false)->errors==32 && media_trace_find(&t,&k,false)->us[0]==0);
    media_trace_note(&t,&k,MEDIA_TRACE_SEND,999999,0);
    media_trace_note(&t,&k,MEDIA_TRACE_SEND,1000000ULL+UINT32_MAX,0);
    assert(t.expired==2 && !media_trace_find(&t,&k,false)->us[1]);
    k.sequence=UINT32_MAX;
    media_trace_note(&t,&k,MEDIA_TRACE_SEND,1000900,0);
    assert(media_trace_find(&t,&k,false)->sequence==UINT32_MAX);
    k.sequence=0;k.generation=8;
    media_trace_note(&t,&k,MEDIA_TRACE_RECEIVE,1001000,0);
    assert(media_trace_find(&t,&k,false)->receptions==1 && t.overwritten==0);
    k.generation=7;
    assert(media_trace_find(&t,&k,false)->attempts==2);
    // Simulate a full direction: evidence remains intact, overflow is explicit.
    for(unsigned i=0;i<MEDIA_TRACE_SLOTS;++i) {
        t.records[i].seen=1;t.records[i].session=999;
    }
    k.session=456;media_trace_note(&t,&k,MEDIA_TRACE_QUEUE,1001100,0);
    assert(t.overwritten==1 && !media_trace_find(&t,&k,false));
    uint8_t p[33]={'H','F','A','P',1,3,1,2};p[15]=123;p[19]=7;p[31]=1;
    assert(media_trace_key(p,sizeof(p),&k) && k.session==123 && k.direction==1);
    p[6]=4;assert(!media_trace_key(p,sizeof(p),&k));p[6]=0;
    assert(!media_trace_key(p,sizeof(p)-1,&k));p[19]=0;
    assert(!media_trace_key(p,sizeof(p),&k));
    free(t.records);puts("PASS packet identity and diagnostic loss boundaries");
}
'''
        with tempfile.TemporaryDirectory() as directory:
            source, exe = Path(directory)/'trace.c', Path(directory)/'trace.exe'
            source.write_text(code, encoding='utf8')
            build = subprocess.run([CC,'-std=c11','-O2','-UNDEBUG','-Wall','-Wextra','-Werror',
                                    '-I',str(ROOT/'main'),str(source),'-o',str(exe)],
                                   capture_output=True,text=True,timeout=90)
            self.assertEqual(build.returncode,0,build.stdout+build.stderr)
            run = subprocess.run([str(exe)],capture_output=True,text=True,timeout=10)
            self.assertEqual(run.returncode,0,run.stdout+run.stderr)


if __name__ == '__main__':
    unittest.main()
