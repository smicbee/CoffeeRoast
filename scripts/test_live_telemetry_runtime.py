"""Compile the production WebSocket sender; inspect its real JSON contract."""
import json, subprocess, tempfile
from pathlib import Path
root=Path(__file__).resolve().parents[1]
s=(root/'firmware/standalone-v2/examples/CoffeeRoastStandalone/LocalNetworkApi.cpp').read_text()
a=s.index('void LocalNetworkApi::sendLiveTelemetry()');b=s.index('\nvoid LocalNetworkApi::handleWebSocketEvent',a)
body=s[a:b]
pre=r'''
#include <array>
#include <string>
#include <cstdio>
#include <cmath>
#include <cassert>
#include <iostream>
#include "coffeeroast/core.hpp"
int locks=0;
#define portENTER_CRITICAL(x) (++locks)
#define portEXIT_CRITICAL(x) (--locks)
struct FakeServer {
 bool fail=false; int closed=0; std::string payload; int sends=0;
 bool sendTXT(std::uint8_t c,char* p,std::size_t n){assert(!locks);assert(c==0);payload.assign(p,n);++sends;return !fail;}
 void disconnect(std::uint8_t){assert(!locks);++closed;}
};
struct LocalNetworkApi {
 coffeeroast::TelemetrySample latestTelemetry_{}; bool latestTelemetryPending_=false;
 std::array<bool,2> webSocketClients_{{true,false}}; FakeServer webSocketServer_;
 void sendLiveTelemetry();
};
'''
post=r'''
int main(){
 LocalNetworkApi a;a.sendLiveTelemetry();assert(a.webSocketServer_.sends==0);
 a.latestTelemetryPending_=true;auto& s=a.latestTelemetry_;s.sequence=42;s.runId=0xfedcba9876543210ULL;s.deviceTimeMs=4000;s.temperatureC=51.25;s.targetC=80;s.state=coffeeroast::RoastState::Ready;
 a.sendLiveTelemetry();assert(!a.latestTelemetryPending_);assert(a.webSocketServer_.sends==1);assert(locks==0);std::cout<<a.webSocketServer_.payload<<'\n';
 a.sendLiveTelemetry();assert(a.webSocketServer_.sends==1);
 a.latestTelemetryPending_=true;s.temperatureC=NAN;a.webSocketServer_.fail=true;a.sendLiveTelemetry();assert(a.webSocketServer_.closed==1);std::cout<<a.webSocketServer_.payload<<'\n';
 a.latestTelemetryPending_=true;a.webSocketClients_[0]=false;a.sendLiveTelemetry();assert(a.webSocketServer_.sends==2);
}
'''
with tempfile.TemporaryDirectory(prefix='coffeeroast-live-') as d:
 p=Path(d);(p/'test.cpp').write_text(pre+body+post)
 subprocess.run(['c++','-std=c++17','-Wall','-Wextra','-Werror','-fsanitize=address,undefined','-I'+str(root/'firmware/standalone-v2/src'),str(p/'test.cpp'),str(root/'firmware/standalone-v2/src/core.cpp'),str(root/'firmware/standalone-v2/src/fan_limit.cpp'),'-o',str(p/'test')],check=True)
 rows=subprocess.check_output([str(p/'test')],text=True,timeout=10).splitlines()
 frames=[json.loads(x,parse_constant=lambda v: (_ for _ in ()).throw(ValueError(v))) for x in rows]
 assert len(frames)==2
 for x in frames:
  assert x['type']=='telemetry' and x['sample']['seq']==42
  assert x['sample']['runId']=='fedcba9876543210'
 assert frames[0]['sample']['temperatureC']==51.25 and frames[1]['sample']['temperatureC'] is None
print('PASS production sender: Android envelope, lossless run ID, mailbox, finite/null temperature, lock-free send, live-only delivery, failed-send cleanup')
