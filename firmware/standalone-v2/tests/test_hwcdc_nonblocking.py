"""Behavioral before/after test of the exact pinned HWCDC::write implementation."""
from pathlib import Path
import importlib.util, subprocess, tempfile
root = Path(__file__).resolve().parents[1]
spec=importlib.util.spec_from_file_location('patcher',root/'tools/patch_hwcdc_nonblocking.py')
assert spec is not None and spec.loader is not None
patcher=importlib.util.module_from_spec(spec);spec.loader.exec_module(patcher)
original=(root/'tests/fixtures/hwcdc-3.3.10.cpp').read_text()
fixed=patcher.patched(original)
assert patcher.patched(fixed)==fixed
prefix=r"""
#include <cstdint>
#include <cstddef>
#include <string>
#include <cassert>
#include <iostream>
constexpr int pdPASS=1,pdTRUE=1,portTICK_PERIOD_MS=1;
void* tx_ring_buf=(void*)1;void* tx_lock=(void*)1;
unsigned tx_timeout_ms=0;bool connected=false;bool lockable=true;
std::string queued="already-queued";std::size_t room=0,calls=0,flushes=0;
int xSemaphoreTake(void*,unsigned t){assert(t==0);return lockable?1:0;}
void xSemaphoreGive(void*){}
std::size_t xRingbufferGetMaxItemSize(void*){return 1024;}
int xRingbufferSend(void*,void* data,std::size_t n,unsigned t){
 assert(t==0);++calls;if(n>room)return 0;
 queued.append((char*)data,n);room-=n;return 1;
}
void hw_cdc_enable_tx_intr(){}
bool isCDC_Connected(){return connected;}
bool isPlugged(){return connected;}
void flushTXBuffer(const uint8_t*,std::size_t){++flushes;queued="CORRUPTED";}
struct HWCDC{std::size_t write(const uint8_t*,std::size_t);};
"""
post=r"""
int main(){
 HWCDC c;const auto* b=(const uint8_t*)"abc";
 // Caller thought connected; line-state flips before actual write.
 assert(c.write(b,3)==0);assert(queued=="already-queued");assert(flushes==0);assert(calls==1);
 connected=true;assert(c.write(b,3)==0);assert(calls==2);
 room=2;assert(c.write(b,3)==0);assert(queued=="already-queued");
 room=3;connected=false;assert(c.write(b,3)==3);assert(queued=="already-queuedabc");
 lockable=false;const auto before=calls;assert(c.write(b,3)==0);assert(calls==before);
 assert(flushes==0);std::cout<<"PASS pinned HWCDC: zero-timeout disconnect race preserves FIFO, truthful count, one attempt\n";
}
"""
with tempfile.TemporaryDirectory(prefix='coffeeroast-hwcdc-') as d:
 p=Path(d)
 for name,text in [('before',original),('after',fixed)]:
  a=text.index('size_t HWCDC::write(const uint8_t *buffer, size_t size)')
  b=text.index('size_t HWCDC::write(uint8_t c)',a)
  (p/(name+'.cpp')).write_text(prefix+text[a:b]+post)
  subprocess.run(['c++','-std=c++17','-Wall','-Wextra','-Werror','-fsanitize=address,undefined',str(p/(name+'.cpp')),'-o',str(p/name)],check=True)
  result=subprocess.run([str(p/name)],capture_output=True,text=True,timeout=5)
  if name=='before':
   assert result.returncode!=0,'regression did not fail on old core'
   print('PASS regression fails on original HWCDC disconnect branch')
  else:
   assert result.returncode==0,result.stderr
   print(result.stdout,end='')
