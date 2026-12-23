#!/usr/bin/env python3
"""Compile actual production reset serializers; validate maximal field values."""
from pathlib import Path
import tempfile, subprocess, json
base=Path(__file__).resolve().parents[1]/'examples/CoffeeRoastStandalone'
s=(base/'CoffeeRoastStandalone.ino').read_text(); a=(base/'LocalNetworkApi.cpp').read_text(); h=(base/'LocalNetworkApi.h').read_text()
types=h[h.index('enum class ResetDiagnosticsFailureStage'):h.index('class BoundedWebServer')]
w=s[s.index('void resetReportingTaskEntry'):]
payload=w[w.index('char payload[512]'):w.index('if (payloadLength')]
r=a[a.index('server_.on("/api/v1/diagnostics/reset"'):]
body=r[r.index('char body['):r.index('if (length <')]
cpp='''#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cassert>
'''+types+'''int main(){
ResetDiagnosticsReport report{};
report.eventId.fill('a');report.eventId.back()=0;
report.deviceId.fill('b');report.deviceId.back()=0;
report.firmware.fill('c');report.firmware.back()=0;
report.resetReason.fill('d');report.resetReason.back()=0;
report.resetCode=UINT32_MAX;report.uptimeMs=UINT32_MAX;
report.watchdogLoopPhase=UINT32_MAX;report.previousUptimeMs=UINT32_MAX;
report.previousContextValid=true;
report.failureCode=INT32_MIN;report.tlsLastError=INT32_MIN;
report.lastHttpStatus=UINT16_MAX;report.uploadAttempts=UINT8_MAX;
'''+payload+body+'''
assert(payloadLength>0 && payloadLength<int(sizeof(payload)));
assert(length>0 && length<int(sizeof(body)));
puts(payload);puts(body);
}
'''
with tempfile.TemporaryDirectory() as d:
 p=Path(d);(p/'test.cpp').write_text(cpp)
 subprocess.run(['g++','-std=c++17','-Wall','-Wextra','-Werror',str(p/'test.cpp'),'-o',str(p/'test')],check=True)
 result=subprocess.check_output([str(p/'test')],text=True)
x,y=map(json.loads,result.splitlines())
assert set(x)=={'schemaVersion','eventId','deviceId','firmware','resetReason','resetCode','uptimeMs','watchdogLoopPhase','previousUptimeMs','previousContextValid'}
assert x['schemaVersion']==2 and x['previousContextValid'] is True
assert all(y[k]==v for k,v in x.items())
print('PASS actual upload/local serializers: schema2, exact keys, previous-context values, worst-case buffers')
