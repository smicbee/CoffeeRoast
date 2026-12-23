#!/usr/bin/env python3
"""Compile actual allocator against capability-aware mocks, including old-code mutant."""
from pathlib import Path
import subprocess,tempfile
ROOT=Path(__file__).resolve().parents[1]
s=(ROOT/'examples/CoffeeRoastStandalone/CoffeeRoastStandalone.ino').read_text()
body=s[s.index('void* cryptoCalloc('):s.index('\n}\n',s.index('void* cryptoCalloc('))+3]
prefix=r'''
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <vector>
constexpr unsigned MALLOC_CAP_SPIRAM=1, MALLOC_CAP_8BIT=2, MALLOC_CAP_INTERNAL=4;
bool psram=true, failExternal=false, failInternal=false;
std::vector<unsigned> calls;
bool psramFound(){return psram;}
void* heap_caps_calloc(std::size_t n,std::size_t z,unsigned caps){
 calls.push_back(caps);
 if ((caps&1 && failExternal)||(caps&4 && failInternal)) return nullptr;
 return std::calloc(n,z);
}
'''
suffix=r'''
int main(){
 for (auto size:{16U,64U,256U,1024U,4096U,16384U}) {
  calls.clear();auto p=cryptoCalloc(1,size);assert(p);
  assert(calls.size()==1 && calls[0]==(MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT));
  for(unsigned i=0;i<size;i++) assert(static_cast<unsigned char*>(p)[i]==0);
  std::free(p);
 }
 calls.clear();assert(!cryptoCalloc(SIZE_MAX,2));assert(calls.empty());
 psram=false;calls.clear();auto p=cryptoCalloc(1,64);assert(p);
 assert(calls.size()==1 && calls[0]==(MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT));std::free(p);
 psram=true;failExternal=true;calls.clear();p=cryptoCalloc(1,64);assert(p);
 assert(calls.size()==2 && calls[1]==(MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT));std::free(p);
 failInternal=true;assert(!cryptoCalloc(1,64));
}
'''
with tempfile.TemporaryDirectory() as td:
 d=Path(td)
 for name,code in [('fixed',body),('old-small-internal',body.replace('if (psramFound())','if (count * size >= 4096U && psramFound())'))]:
  src=d/(name+'.cpp');src.write_text(prefix+code+suffix);exe=d/name
  subprocess.run(['c++','-std=c++17','-Wall','-Wextra',str(src),'-o',str(exe)],check=True)
  result=subprocess.run([str(exe)],capture_output=True)
  assert (result.returncode==0)==(name=='fixed'),(name,result.stderr)
  print('PASS',name, 'accepted' if result.returncode==0 else 'regression detected')
