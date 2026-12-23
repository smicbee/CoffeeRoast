"""Compile the production USB output adapter with a short-write/stalled transport."""
import pathlib, subprocess, tempfile, os
root = pathlib.Path(__file__).resolve().parents[1]
mock = r"""
#pragma once
#include <cstdint>
#include <cstddef>
#include <string>
#include <algorithm>
using portMUX_TYPE = int;
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(p) ((void)(p))
#define portEXIT_CRITICAL(p) ((void)(p))
class Print {
 public:
 virtual ~Print() = default;
 virtual std::size_t write(std::uint8_t) = 0;
 std::size_t write(const std::uint8_t* p, std::size_t n) {for(std::size_t i=0;i<n;++i)write(p[i]);return n;}
};
struct NativeSerial {
 bool connected = true;
 std::size_t limit = 0, calls = 0;
 std::string bytes;
 explicit operator bool() const {return connected;}
 std::size_t write(const std::uint8_t* p,std::size_t n) {
   ++calls; n=std::min(n,limit); bytes.append(reinterpret_cast<const char*>(p),n);return n;
 }
};
extern NativeSerial Serial;
"""
test = r"""
#include "SerialOutput.h"
#include <cassert>
#include <iostream>
#include <cstdlib>
NativeSerial Serial;
extern "C" void coffeeroast_hwcdc_nonblocking_v1() {}
void legacy(const std::string& s) {for(unsigned char c:s)serialOutput.write(c);}
int main() {
  if (std::getenv("TX_ALLOC_FAIL")) {
    assert(!serialOutput.begin()); assert(!serialOutput.canAcceptAck());
    assert(!serialOutput.enqueueLine("x")); serialOutput.service();
    assert(Serial.calls==0); return 0;
  }
  assert(serialOutput.begin());
  const std::string ack="{\"kind\":\"api.ack\",\"id\":1}";
  const std::string end="{\"kind\":\"api.response.end\",\"ok\":true}";
  assert(serialOutput.enqueueLine(ack.c_str()));
  for(int i=0;i<10000;++i) serialOutput.service();
  assert(Serial.bytes.empty()); assert(Serial.calls==10000);
  // A partial frame stays ahead of concurrently enqueued diagnostic/end frames.
  Serial.limit=1; serialOutput.service();
  legacy("{\"event\":\"x\"}\n");
  assert(serialOutput.enqueueLine(end.c_str(),512));
  for(int i=0;i<1000;++i){Serial.limit=i%7;serialOutput.service();}
  assert(Serial.bytes==ack+"\r\n{\"event\":\"x\"}\r\n"+end+"\r\n");
  // No half-frame on queue overflow; reserved ACK remains usable.
  Serial.bytes.clear(); Serial.limit=0;
  std::string frame(380,'x'); std::string expected;
  while(serialOutput.enqueueLine(frame.c_str(),512)) expected+=frame+"\r\n";
  assert(serialOutput.canAcceptAck());
  assert(serialOutput.enqueueLine(ack.c_str())); expected+=ack+"\r\n";
  // Whole legacy lines are dropped on overflow, not prefixes/suffixes.
  legacy(std::string(9000,'z')+"\n");
  Serial.connected=false;const auto calls=Serial.calls;
  for(int i=0;i<1000;++i){serialOutput.service();}
  assert(Serial.calls==calls);
  Serial.connected=true; Serial.limit=13;
  for(int i=0;i<2000;++i){serialOutput.service();}
  assert(Serial.bytes==expected);
  // Wrap the ring many times with alternating zero/short acceptance.
  for(int k=0;k<2000;++k){
    Serial.bytes.clear();legacy("abc\r\n");
    for(int i=0;i<8;++i){Serial.limit=i%3;serialOutput.service();}
    assert(Serial.bytes=="abc\r\n");
  }
  std::cout<<"PASS: production adapter stalls, partial writes, frame ordering, reserve, overflow, reconnect, ring wrap\n";
}
"""
with tempfile.TemporaryDirectory(prefix="coffeeroast-tx-") as d:
    path=pathlib.Path(d)
    (path/'Arduino.h').write_text(mock)
    (path/'esp_heap_caps.h').write_text('#pragma once\n#include <cstdlib>\n#define MALLOC_CAP_SPIRAM 1\n#define MALLOC_CAP_8BIT 2\n#define MALLOC_CAP_INTERNAL 4\ninline void* heap_caps_malloc(std::size_t n, unsigned caps){if(std::getenv("TX_ALLOC_FAIL"))return nullptr;if(std::getenv("TX_NO_PSRAM") && (caps & 1))return nullptr;return std::malloc(n); }\n')
    (path/'test.cpp').write_text(test)
    sketch=root/'examples/CoffeeRoastStandalone'
    subprocess.run(['c++','-std=c++17','-Wall','-Wextra','-Werror',
                    '-fsanitize=address,undefined','-I'+d,'-I'+str(root/'src'),
                    '-I'+str(sketch),str(path/'test.cpp'),str(sketch/'SerialOutput.cpp'),
                    '-o',str(path/'test')],check=True)
    for flags in [{}, {"TX_NO_PSRAM":"1"}, {"TX_ALLOC_FAIL":"1"}]:
        subprocess.run([str(path/'test')],check=True,timeout=10,env={**os.environ,**flags})
    print("PASS PSRAM, internal-RAM fallback, allocation-failure paths")
# Guard transport ownership; this is supplemental, not the behavioral proof.
for filename in ['CoffeeRoastStandalone.ino','SerialHttpBridge.cpp']:
    text=(sketch/filename).read_text()
    assert 'Serial.write(' not in text and 'Serial.print' not in text, filename
