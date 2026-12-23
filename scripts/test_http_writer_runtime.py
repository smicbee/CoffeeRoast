"""Execute the actual target writer body with deterministic socket/time fault injection."""
from pathlib import Path
import subprocess,tempfile
root=Path(__file__).resolve().parents[1]
s=(root/'firmware/standalone-v2/examples/CoffeeRoastStandalone/LocalNetworkApi.cpp').read_text()
a=s.index('bool writeHttpBodyWithinDeadline(');start=s.index('{',a);depth=1;i=start+1
while depth:
    depth+=(s[i]=='{')-(s[i]=='}');i+=1
body=s[a:i]
a=s.index('void httpDiagClose(');start=s.index('{',a);depth=1;i=start+1
while depth:
    depth+=(s[i]=='{')-(s[i]=='}');i+=1
close_body=s[a:i]
a=s.index('enum HttpDiagError');b=s.index('};',a)+2
errors=s[a:b]
pre=r'''
#include <algorithm>
#include <cstdint>
#include <cstddef>
#include <cassert>
#include <cerrno>
#include <vector>
#include <array>
#include <sys/socket.h>
#include <sys/select.h>
constexpr std::size_t kHttpSocketWriteChunkBytes=256;
constexpr std::uint32_t kHttpBodyWriteDeadlineMs=300,kHttpBodyWritePollMs=20;
struct NetworkClient { int closes=0; int fd(){return 3;} void stop(){++closes;} };
struct Snapshot {
 std::uint32_t bodyRequestedBytes=0,headerWrittenBytes=0,bodyWrittenBytes=0;
 std::uint32_t phase=0,phaseMs=0,lastCloseStartMs=0,lastCloseEndMs=0,lastError=0;
 int fd=-1;std::array<std::uint32_t,10> lifecycleReasons{};
};
namespace coffeeroast {enum class HttpLifecycleReason {WriteFailure=7};}
struct Diagnostics {int mux;Snapshot snapshot;};
Diagnostics* gHttpDiagnostics=nullptr;
bool gHttpWritingHeader=false;
#define portENTER_CRITICAL(x) ((void)0)
#define portEXIT_CRITICAL(x) ((void)0)
enum {HttpDiagHeaderWrite,HttpDiagBodyWrite,HttpDiagClose};
void httpDiagPhase(int,int){}
std::uint32_t now=0;
std::uint32_t millis(){return now;}
int mode=0;std::vector<int> flags;
ssize_t fakeSend(int,const void*,size_t n,int f){
 flags.push_back(f);
 if(mode==1){now+=31;return 1;}
 if(mode==2){errno=EAGAIN;return -1;}
 if(mode==3)return 0;
 if(mode==4){errno=EPIPE;return -1;}
 return n;
}
int fakeSelect(int,fd_set*,fd_set*,fd_set*,timeval*){now+=20;return 0;}
#define send fakeSend
#define select fakeSelect
'''
post=r'''
int main(){
 std::uint8_t data[992]{};NetworkClient c;Diagnostics diagnostic{};gHttpDiagnostics=&diagnostic;
 assert(writeHttpBodyWithinDeadline(c,data,sizeof(data)));
 assert(flags.size()==4);
 for(size_t i=0;i+1<flags.size();++i)assert(flags[i]&MSG_MORE);
 assert(!(flags.back()&MSG_MORE));assert(c.closes==0);
 for(int m=1;m<=4;++m){
  mode=m;now=0;flags.clear();NetworkClient failed;
  assert(!writeHttpBodyWithinDeadline(failed,data,sizeof(data)));
  assert(failed.closes==1);
  assert(diagnostic.snapshot.lifecycleReasons[7]==static_cast<unsigned>(m));
  if(m==1||m==2)assert(now<=331);
 }
}
'''
with tempfile.TemporaryDirectory(prefix='coffeeroast-writer-') as d:
 p=Path(d);(p/'test.cpp').write_text(pre+errors+close_body+body+post)
 subprocess.run(['c++','-std=c++17','-Wall','-Wextra','-Werror',str(p/'test.cpp'),'-o',str(p/'test')],check=True)
 subprocess.run([str(p/'test')],check=True,timeout=5)
print('PASS actual writer: coalescing, final flush flag, partial-progress deadline, EAGAIN, EOF, EPIPE, exactly-once close')
