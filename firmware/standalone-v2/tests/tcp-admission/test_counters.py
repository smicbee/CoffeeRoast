#!/usr/bin/env python3
"""Actual C counter implementation, exact-source provenance, and ring retention."""
from pathlib import Path
import hashlib,json,subprocess,tempfile
ROOT=Path(__file__).resolve().parents[4]
SKETCH=ROOT/'firmware/standalone-v2/examples/CoffeeRoastStandalone'
provenance=json.loads((Path(__file__).parent/'source-provenance.json').read_text())
modified=(SKETCH/'TcpAdmissionInput.c').read_text()
assert hashlib.sha256(modified.encode()).hexdigest()==provenance['instrumentedSha256']
for old,new in reversed(provenance['replacements']):
    assert modified.count(new)==1
    modified=modified.replace(new,old)
assert hashlib.sha256(modified.encode()).hexdigest()==provenance['upstreamSha256']
with tempfile.TemporaryDirectory(prefix='tcp-gates-') as tmp:
    p=Path(tmp)
    (p/'esp_timer.h').write_text('#include <stdint.h>\nint64_t esp_timer_get_time(void);\n')
    (p/'test.c').write_text(r'''
#include <assert.h>
#include "TcpAdmissionCounters.c"
int64_t esp_timer_get_time(void) { return 123456789; }
int main(void) {
 CoffeeRoastTcpAdmission s;
 coffeeroast_tcp_admission_copy(&s); assert(s.synReceived==0&&s.eventSeq==0);
 coffeeroast_tcp_syn_seen(81); coffeeroast_tcp_syn_admitted(81);
 coffeeroast_tcp_syn_rejected(81,3,4,4,4,1);
 coffeeroast_tcp_admission_copy(&s); assert(s.synReceived==0&&s.eventSeq==0);
 for(unsigned i=0;i<20;i++) {
  coffeeroast_tcp_syn_seen(80);
  coffeeroast_tcp_syn_rejected(80,100+i,200+i,4,4,i%2+1);
 }
 coffeeroast_tcp_syn_seen(80); coffeeroast_tcp_syn_admitted(80);
 coffeeroast_tcp_syn_rejected(80,0,0,0,4,3);
 coffeeroast_tcp_admission_copy(&s);
 assert(s.synReceived==21&&s.admitted==1&&s.backlogRejected==10&&s.allocationFailed==10&&s.eventSeq==20);
 for(unsigned i=12;i<20;i++) {
  CoffeeRoastTcpReject e=s.events[i%8];
  assert(e.eventSeq==i+1&&e.sourcePort==100+i&&e.synSeq==200+i);
  assert(e.timeMs==123456&&e.pending==4&&e.backlog==4&&e.reason==i%2+1);
 }
 assert(s.eventCount==8);
 counters.eventSeq=UINT32_MAX;
 coffeeroast_tcp_syn_rejected(80,77,88,4,4,1);
 coffeeroast_tcp_admission_copy(&s);
 assert(s.eventSeq==0&&s.eventCount==8&&s.events[7].eventSeq==0&&s.events[7].sourcePort==77);
 coffeeroast_tcp_syn_rejected(80,99,111,4,4,1);
 coffeeroast_tcp_admission_copy(&s);
 assert(s.eventSeq==1&&s.eventCount==8&&s.events[0].sourcePort==99);
 coffeeroast_tcp_admission_copy(0);
 return 0;
}
''')
    subprocess.run(['cc','-std=c11','-Wall','-Wextra','-Werror','-fsanitize=address,undefined','-I',str(p),'-I',str(SKETCH),str(p/'test.c'),'-o',str(p/'test')],check=True)
    subprocess.run([str(p/'test')],check=True)
print('PASS exact upstream restoration/hash, C counters, non-HTTP exclusion, reason classification, last-eight rejection retention; ASAN/UBSAN')
