#!/usr/bin/env python3
"""Compile actual admission JSON: numeric bounds, event order, overflow and freshness."""
from pathlib import Path
import json,subprocess,tempfile
ROOT=Path(__file__).resolve().parents[4]
SKETCH=ROOT/'firmware/standalone-v2/examples/CoffeeRoastStandalone'
with tempfile.TemporaryDirectory(prefix='gate-json-') as tmp:
 p=Path(tmp)
 (p/'main.cpp').write_text(r'''
#include "TcpAdmissionJson.h"
#include <cassert>
#include <cstdio>
int main(){
 TcpAdmissionSnapshot s{}; char body[1024];
 int n=formatTcpAdmissionJson(s,0,body,sizeof(body));assert(n>0&&n<1024);puts(body);
 s.instrumented=true;s.sampleSeq=0xffffffff;s.sampleMs=0xfffffff0;
 auto& c=s.counters;c.synReceived=c.backlogRejected=c.allocationFailed=c.admitted=0xffffffff;c.eventSeq=20;c.eventCount=8;
 for(unsigned i=12;i<20;i++)c.events[i%8]={i+1,0xffffffff,0xffffffff,65535,255,255,2};
 n=formatTcpAdmissionJson(s,16,body,sizeof(body));assert(n>0&&n<1024);puts(body);
 c.eventSeq=0;
 for(unsigned i=0;i<8;i++)c.events[i]={0xfffffff9U+i,1,2,3,4,4,1};
 n=formatTcpAdmissionJson(s,16,body,sizeof(body));assert(n>0&&n<1024);puts(body);
 char small[8];assert(formatTcpAdmissionJson(s,0,small,sizeof(small))==-1);
 assert(formatTcpAdmissionJson(s,0,nullptr,0)==-1);
}
''')
 subprocess.run(['c++','-std=c++17','-Wall','-Wextra','-Werror','-fsanitize=address,undefined','-I',str(SKETCH),str(p/'main.cpp'),'-o',str(p/'test')],check=True)
 rows=[json.loads(x) for x in subprocess.check_output([str(p/'test')],text=True).splitlines()]
 assert len(rows)==3 and rows[0]['events']==[] and not rows[0]['sampleValid']
 assert [e[0] for e in rows[2]['events']]==[0xfffffff9,0xfffffffa,0xfffffffb,0xfffffffc,0xfffffffd,0xfffffffe,0xffffffff,0]
 assert rows[1]['sampleValid'] and rows[1]['sampleAgeMs']==32
 assert [e[0] for e in rows[1]['events']]==list(range(13,21))
 for key in ['synReceived','backlogRejected','allocationFailed','admitted']:assert rows[1][key]==0xffffffff
api=(SKETCH/'LocalNetworkApi.cpp').read_text();ino=(SKETCH/'CoffeeRoastStandalone.ino').read_text()
assert 'server_.on("/api/v1/diagnostics/tcp-admission", HTTP_GET' in api
assert 'std::strcmp(line, "get tcp-gates")' in ino
print('PASS bounded actual admission JSON, last-eight chronological events, wrap freshness, overflow, read-only routes; ASAN/UBSAN')
