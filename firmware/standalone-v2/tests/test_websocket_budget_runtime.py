"""Compile actual vendored WS method bodies against deterministic I/O/time seams."""
from pathlib import Path
import subprocess, tempfile
ROOT=Path(__file__).resolve().parents[3]
V=ROOT/'firmware/standalone-v2/src/vendor/WebSockets'
def extract(path,signature):
 s=path.read_text();a=s.index(signature);i=s.index('{',a);depth=1;j=i+1
 while depth:depth+=(s[j]=='{')-(s[j]=='}');j+=1
 return s[a:j]
write=extract(V/'WebSockets.cpp','size_t WebSockets::write(WSclient_t * client, uint8_t * out, size_t n)')
read=extract(V/'WebSockets.cpp','bool WebSockets::readCb(')
accept=extract(V/'WebSocketsServer.cpp','void WebSocketsServer::handleNewClients(void)')
pre=r'''
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstddef>
#include <cerrno>
#include <functional>
#include <vector>
#include <sys/types.h>
#include <sys/socket.h>
#define ESP32 1
#define NETWORK_ESP8266_ASYNC 0
#define NETWORK_ESP8266 1
#define NETWORK_ESP32 4
#define NETWORK_RP2040 6
#define NETWORK_WIFI_NINA 8
#define WEBSOCKETS_NETWORK_TYPE NETWORK_ESP32
#define HAS_SSL 1
#define WEBSOCKETS_TCP_TIMEOUT 100
#define DEBUG_WEBSOCKETS(...) ((void)0)
std::uint32_t now=0;int sleeps=0,yields=0,mode=0,rawCalls=0,legacyCalls=0;std::vector<std::uint8_t> sent;
std::uint32_t millis(){return now;}
#define WEBSOCKETS_YIELD() (++yields,++now)
#define WEBSOCKETS_YIELD_MORE() (++sleeps,++now)
ssize_t fakeSend(int fd,const void* p,std::size_t n,int flags){
 ++rawCalls; assert(fd==7);assert(flags&MSG_DONTWAIT);assert(n<=256);++now;
 if(mode==1){errno=EAGAIN;return -1;}
 if(mode==3){errno=EPIPE;return -1;}
 if(mode==4)return 0;
 if(mode==5){errno=EINTR;return -1;}
 std::size_t k=mode==2?1:n;auto b=static_cast<const std::uint8_t*>(p);sent.insert(sent.end(),b,b+k);return k;
}
#define send fakeSend
struct FakeTcp {
 bool alive=true;int descriptor=7;
 bool connected(){return alive;}int fd(){return descriptor;}
 void stop(){alive=false;}
 std::size_t write(const std::uint8_t* p,std::size_t n){++legacyCalls;++now;if(mode==1)return 0;auto k=mode==2?std::size_t(1):n;sent.insert(sent.end(),p,p+k);return k;}
 int available(){return mode==1?0:1;}
 int read(std::uint8_t* p,std::size_t n){++now;if(mode==3)return -1;const auto k=mode==2?std::size_t(1):n;std::fill(p,p+k,7);return int(k);}
};
struct WSclient_t{FakeTcp* tcp;bool isSSL=false;};
class WebSockets {public:using WSreadWaitCb=std::function<void(WSclient_t*,bool)>;std::size_t write(WSclient_t*,std::uint8_t*,std::size_t);bool readCb(WSclient_t*,std::uint8_t*,std::size_t,WSreadWaitCb);};
struct Server {int pending=9,accepted=0;bool continuous=false;bool hasClient(){return continuous||pending>0;}FakeTcp accept(){--pending;++accepted;if(accepted>100)throw 1;return {};}};
#define WEBSOCKETS_NETWORK_CLASS FakeTcp
class WebSocketsServer {public:Server* _server;int admitted=0,dropped=0;bool full=false;void handleNewClients();void handleNewClient(FakeTcp* p){if(full)++dropped;else ++admitted;delete p;}};
void reset(int m=0,std::uint32_t start=0){mode=m;now=start;sleeps=yields=rawCalls=legacyCalls=0;sent.clear();}
'''
post=r'''
int main(int argc,char** argv){
 assert(argc==2);const int test=argv[1][0]-'0';std::uint8_t bytes[1024];for(std::size_t i=0;i<sizeof(bytes);++i)bytes[i]=i%251;
 WebSockets w;FakeTcp tcp;WSclient_t c{&tcp,false};
 if(test==0){reset(1);auto n=w.write(&c,bytes,256);assert(n==0);assert(now<=102);assert(sleeps>0);assert(legacyCalls==0);}
 if(test==1){reset(2);auto n=w.write(&c,bytes,256);assert(n>0&&n<256);assert(now<=102);assert(sleeps>0);assert(sent==std::vector<std::uint8_t>(bytes,bytes+n));}
 if(test==2){reset();assert(w.write(&c,bytes,sizeof(bytes))==sizeof(bytes));assert(sent==std::vector<std::uint8_t>(bytes,bytes+sizeof(bytes)));assert(rawCalls==4);assert(legacyCalls==0);}
 if(test==3){for(int m:{1,3,4,5}){tcp.alive=true;reset(m,UINT32_MAX-30);auto start=now;assert(w.write(&c,bytes,256)==0);assert(std::uint32_t(now-start)<=102);}reset();assert(w.write(nullptr,bytes,1)==0);assert(w.write(&c,nullptr,1)==0);tcp.alive=false;assert(w.write(&c,bytes,1)==0);}
 if(test==4){reset();c.isSSL=true;assert(w.write(&c,bytes,16)==16);assert(rawCalls==0&&legacyCalls==1);}
 if(test==5){reset(2);bool called=false,ok=true;assert(!w.readCb(&c,bytes,256,[&](WSclient_t*,bool value){called=true;ok=value;}));assert(called&&!ok);assert(now<=102);assert(sleeps>0);}
 if(test==6){reset();bool called=false;assert(w.readCb(&c,bytes,16,[&](WSclient_t*,bool ok){called=ok;}));assert(called);reset(1,UINT32_MAX-30);auto start=now;assert(!w.readCb(&c,bytes,16,{}));assert(std::uint32_t(now-start)<=102);}
 if(test==7){Server s;WebSocketsServer ws{&s};ws.handleNewClients();assert(s.accepted==1&&s.pending==8&&ws.admitted==1);ws.full=true;ws.handleNewClients();assert(s.accepted==2&&s.pending==7&&ws.dropped==1);s.continuous=true;ws.handleNewClients();assert(s.accepted==3);}
}
'''
with tempfile.TemporaryDirectory(prefix='coffeeroast-ws-budget-') as d:
 p=Path(d);(p/'probe.cpp').write_text(pre+write+'\n'+read+'\n'+accept+post)
 subprocess.run(['c++','-std=c++17','-Wall','-Wextra','-Werror','-Wno-missing-field-initializers','-fsanitize=address,undefined','-g',str(p/'probe.cpp'),'-o',str(p/'probe')],check=True)
 failures=[]
 for i in range(8):
  r=subprocess.run([str(p/'probe'),str(i)],capture_output=True,text=True,timeout=5)
  if r.returncode:failures.append(i);print('FAIL',i,r.stderr.strip()[:500])
 assert not failures,f'production WS budget regressions failed: {failures}'
print('PASS production WS bodies: nonblocking writes, absolute deadlines, sleeps, partial bytes, errors/wrap, TLS path, read deadline, bounded accept')
