#!/usr/bin/env python3
"""Exercise the actual SerialHttpBridge::begin allocation/stack fallback."""
from pathlib import Path
import tempfile,subprocess
p=Path(__file__).resolve().parents[1]/'examples/CoffeeRoastStandalone/SerialHttpBridge.cpp'
s=p.read_text();start=s.index('bool SerialHttpBridge::begin()');body=s[start:s.index('\n}\n',start)+3]
prefix=r'''
#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <cstddef>
constexpr unsigned MALLOC_CAP_SPIRAM=1,MALLOC_CAP_8BIT=2,MALLOC_CAP_INTERNAL=4;
constexpr unsigned kWorkerStackBytes=4096;
constexpr int ARDUINO_RUNNING_CORE=1,pdPASS=1;
using BaseType_t=int;
bool psram=true,allFail=false,taskFail=false;unsigned capsSeen=0;int freed=0;
void* heap_caps_malloc(std::size_t n,unsigned caps){return allFail||(!psram&&(caps&1))?nullptr:std::malloc(n);}
void heap_caps_free(void*p){++freed;std::free(p);}
int xTaskCreatePinnedToCoreWithCaps(void(*)(void*),const char*,unsigned,void*,unsigned,void**out,int,unsigned caps){
 capsSeen=caps;if(taskFail||(!psram&&(caps&1)))return 0;*out=reinterpret_cast<void*>(1);return pdPASS;
}
struct SerialHttpBridge{
 static constexpr unsigned kMaximumRequestBytes=8192;
 void*task_=nullptr;std::uint8_t*buffer_=nullptr;
 static void taskEntry(void*){};bool begin();
 ~SerialHttpBridge(){std::free(buffer_);}
};
'''
suffix=r'''
int main(){
 {SerialHttpBridge b;assert(b.begin());assert(capsSeen==3);auto p=b.buffer_;assert(b.begin()&&b.buffer_==p);}
 psram=false;{SerialHttpBridge b;assert(b.begin());assert(capsSeen==6);}
 allFail=true;{SerialHttpBridge b;assert(!b.begin());assert(!b.buffer_&&!b.task_);}
 allFail=false;taskFail=true;{SerialHttpBridge b;assert(!b.begin());assert(!b.buffer_&&!b.task_);assert(freed==1);}
}
'''
with tempfile.TemporaryDirectory() as td:
 d=Path(td);src=d/'test.cpp';src.write_text(prefix+body+suffix)
 subprocess.run(['c++','-std=c++17','-Wall','-Wextra',str(src),'-o',str(d/'test')],check=True)
 subprocess.run([str(d/'test')],check=True)
print('PASS actual USB worker initialization: PSRAM, internal fallback, buffer/task failure cleanup, idempotent begin')
