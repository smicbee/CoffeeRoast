#!/usr/bin/env python3
"""Offline regression for the diagnostic-only API/USB and worker wiring."""
import json
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SKETCH = ROOT / 'examples/CoffeeRoastStandalone'
FIELDS = ('sampleSeq sampleMs activePcbs timeWaitPcbs boundPcbs listenPcbs '
          'httpPending httpBacklog wsPending wsBacklog synReceivedPcbs '
          'establishedPcbs closeWaitPcbs httpSynReceivedPcbs httpEstablishedPcbs '
          'truncatedLists queueFailures skippedSamples').split()


def main():
    api = (SKETCH/'LocalNetworkApi.cpp').read_text()
    ino = (SKETCH/'CoffeeRoastStandalone.ino').read_text()
    assert 'std::strcmp(line, "get tcp") == 0' in ino, 'missing read-only serial dispatch'
    assert 'server_.on("/api/v1/diagnostics/tcp", HTTP_GET' in api, 'missing read-only endpoint'
    assert not re.search(r'"/api/v1/diagnostics/tcp",\s*HTTP_(?:POST|PUT|DELETE)', api)
    assert api.count('initializeTcpDiagnostics()') == 1
    task = api[api.index('void LocalNetworkApi::httpTask()'):api.index('void LocalNetworkApi::service()')]
    assert 'initializeTcpDiagnostics()' in task
    assert '!networkReconfigurationRequested && (stationConnected || recoveryActive)' in task
    assert "5'000U" in task and 'tcpDiagnosticsAttempted' in task
    serial = ino[ino.index('void printTcpDiagnostics()'):ino.index('bool handleSerialConfiguration')]
    assert 'serialHttpBridge.busy()' in serial and 'serialOutput.enqueueLine' in serial
    assert 'copyTcpDiagnostics()' in serial and 'formatTcpDiagnosticsJson' in serial
    assert 'serialOutput.print(' not in serial and 'serialOutput.write(' not in serial
    unit = r'''#include "TcpDiagnosticsJson.h"
#include <cassert>
#include <cstdio>
#include <cstdint>
int main() {
  TcpDiagnosticsSnapshot s{};
  char body[1024];
  int n=formatTcpDiagnosticsJson(s, 10U, body, sizeof(body));
  assert(n>0 && n<1024); std::puts(body);
  s.initialized=true;
  FILL
  s.sampleMs=0xfffffff0U;
  n=formatTcpDiagnosticsJson(s, 0x10U, body, sizeof(body));
  assert(n>0 && n<1024); std::puts(body);
  char small[8]={'x'};
  n=formatTcpDiagnosticsJson(s, 0U, small, sizeof(small));
  assert(n>=8 && small[7]=='\0');
}
'''.replace('FILL', '\n'.join('s.'+field+'=UINT32_MAX;' for field in FIELDS))
    with tempfile.TemporaryDirectory(prefix='tcp-diag-json-') as temp:
        path=Path(temp); (path/'main.cpp').write_text(unit)
        subprocess.run(['g++','-std=c++17','-Wall','-Wextra','-Werror',
                        '-fsanitize=address,undefined','-fno-omit-frame-pointer',
                        '-I',str(SKETCH),str(path/'main.cpp'),'-o',str(path/'test')],check=True)
        rows=[json.loads(line) for line in subprocess.check_output([str(path/'test')],text=True).splitlines()]
    assert len(rows)==2
    assert rows[0]['kind']=='tcp.diagnostics' and not rows[0]['initialized'] and not rows[0]['sampleValid']
    assert rows[1]['initialized'] and rows[1]['sampleValid'] and rows[1]['sampleAgeMs']==32
    for field in FIELDS:
        assert rows[1][field]==(0xfffffff0 if field=='sampleMs' else 0xffffffff)
    assert set(rows[1])=={'kind','schemaVersion','initialized','sampleValid','sampleAgeMs',*FIELDS}
    print('PASS diagnostic-only wiring, complete numeric JSON, invalid samples, maximum values, wrap age and overflow; ASAN/UBSAN')


if __name__ == '__main__': main()
