"""Exercise real WS write/framing/handshake/caller/cleanup bodies under ASan/UBSan."""
from pathlib import Path
import subprocess
import tempfile
ROOT=Path(__file__).resolve().parents[3]
V=ROOT/'firmware/standalone-v2/src/vendor/WebSockets'
def extract(file, signature):
 s=file.read_text();start=s.index(signature);i=s.index('{',start);depth=1;j=i+1
 while depth:depth+=(s[j]=='{')-(s[j]=='}');j+=1
 return s[start:j]
core=[
 'void WebSockets::clientDisconnect(WSclient_t * client, uint16_t code, char * reason, size_t reasonLen)',
 'uint8_t WebSockets::createHeader(',
 'bool WebSockets::sendFrameHeader(',
 'bool WebSockets::sendFrame(',
 'void WebSockets::headerDone(',
 'size_t WebSockets::write(WSclient_t * client, uint8_t * out, size_t n)']
server=[
 'bool WebSocketsServerCore::sendTXT(uint8_t num, uint8_t * payload, size_t length, bool headerToPayload)',
 'bool WebSocketsServerCore::broadcastTXT(uint8_t * payload, size_t length, bool headerToPayload)',
 'void WebSocketsServerCore::dropNativeClient(',
 'void WebSocketsServerCore::clientDisconnect(WSclient_t * client)',
 'bool WebSocketsServerCore::clientIsConnected(WSclient_t * client)',
 'void WebSocketsServerCore::handleHeader(',
 'bool WebSocketsServerCore::readHttpHeader(',
 'WSclient_t * WebSocketsServerCore::newClient(',
 'WSclient_t * WebSocketsServerCore::handleNewClient(',
 'void WebSocketsServerCore::handleClientData(']
bodies='\n'.join(extract(V/'WebSockets.cpp',s) for s in core)+'\n'+'\n'.join(extract(V/'WebSocketsServer.cpp',s) for s in server)
pre=r'''
#include <algorithm>
#include <cassert>
#include <cerrno>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>
#include <sys/types.h>
#include <sys/socket.h>
#define ESP32 1
#define NETWORK_ESP8266_ASYNC 0
#define NETWORK_ESP8266 1
#define NETWORK_ESP32 4
#define NETWORK_RP2040 6
#define NETWORK_WIFI_NINA 8
#define NETWORK_SAMD_SEED 9
#define WEBSOCKETS_NETWORK_TYPE NETWORK_ESP32
#define HAS_SSL 1
#define WEBSOCKETS_USE_BIG_MEM
#define WEBSOCKETS_MAX_HEADER_SIZE 14
#define WEBSOCKETS_SERVER_CLIENT_MAX 2
#define WEBSOCKETS_TCP_TIMEOUT 100
#define WEBSOCKETS_HTTP_HEADER_READ_BUDGET 32U
#define WEBSOCKETS_HTTP_HEADER_MAX_LINE_SIZE 512U
#define WEBSOCKETS_HTTP_HEADER_MAX_SIZE 4096U
#define WEBSOCKETS_HTTP_HANDSHAKE_TIMEOUT 5000UL
#define NODEBUG_WEBSOCKETS
#define DEBUG_WEBSOCKETS(...) ((void)0)
#define WEBSOCKETS_STRING(s) s
// Shim boundary: the extracted production bodies below are real, but this host
// probe cannot include Arduino's target WSclient_t/transport declarations.
// This minimal shim mirrors only fields/methods touched by those bodies; it is
// not a substitute for a target compile or HIL/network validation.
std::uint32_t now=0;int mode=0,stops=0,destroyed=0,payloadAttempts=0;std::size_t freeHeap=0;std::string input;std::size_t inputPos=0;
#define GET_FREE_HEAP freeHeap
#define bit(x) (1U<<(x))
std::uint32_t millis(){return now;}
#define WEBSOCKETS_YIELD() (++now)
#define WEBSOCKETS_YIELD_MORE() (++now)
long random(long n){return n/2;}
class String:public std::string {
public:
 using std::string::string;using std::string::operator=;
 String(const std::string& s):std::string(s){}
 void trim(){auto a=find_first_not_of(" \r\n\t"),b=find_last_not_of(" \r\n\t");*this=a==npos?"":substr(a,b-a+1);}
 bool startsWith(const char* p)const{return rfind(p,0)==0;}
 int indexOf(char c,int off=0)const{auto i=find(c,off);return i==npos?-1:int(i);}
 int indexOf(const char* p)const{auto i=find(p);return i==npos?-1:int(i);}
 String substring(int a,int b=-1)const{return substr(a,b<0?npos:std::size_t(b-a));}
 bool equalsIgnoreCase(const String& s)const{auto a=*this,b=s;a.toLowerCase();b.toLowerCase();return a==b;}
 void toLowerCase(){for(char& c:*this)c=std::tolower(static_cast<unsigned char>(c));}
 long toInt()const{return std::strtol(c_str(),nullptr,10);}
 void remove(int a,int n){erase(a,n);}
};
enum WSclientsStatus_t{WSC_NOT_CONNECTED,WSC_HEADER,WSC_CONNECTED};
enum WSopcode_t{WSop_text=1,WSop_close=8,WSop_ping=9};
enum WStype_t{WStype_DISCONNECTED,WStype_CONNECTED};
struct FakeTcp{int descriptor=7;bool alive=true;std::string rx;std::size_t rxPos=0;bool connected(){return alive;}int fd(){return descriptor;}
 void setNoDelay(bool){}void setTimeout(unsigned long){}
 void stop(){if(alive){alive=false;++stops;}}void flush(){}
 int available(){return alive?static_cast<int>(rx.size()-rxPos):0;}
 int read(){return rxPos<rx.size()?static_cast<unsigned char>(rx[rxPos++]):-1;}
 std::size_t write(const std::uint8_t*,std::size_t){assert(false&&"unexpected TLS/client write");return 0;}
 ~FakeTcp(){++destroyed;}
};
struct WSclient_t {
 FakeTcp* tcp=nullptr;FakeTcp* ssl=nullptr;bool isSSL=false,cIsClient=false,cIsUpgrade=true,cIsWebsocket=true,cHttpHeadersValid=true;
 std::uint32_t pingInterval=0,pongTimeout=0,lastPing=0;std::uint8_t disconnectTimeoutCount=0;bool pongReceived=false;
 std::uint8_t num=0,cWsRXsize=0;std::size_t cMandatoryHeadersCount=0;int cVersion=13;
 WSclientsStatus_t status=WSC_NOT_CONNECTED;
 String cUrl="/live",cKey="key",cProtocol,cExtensions,base64Authorization,cHttpLine;
 std::size_t cHttpHeaderBytes=0;std::uint32_t cHttpHandshakeStart=0;
};
std::map<int,int> calls;std::map<int,std::vector<std::uint8_t>> sent;
ssize_t fakeSend(int fd,const void* p,std::size_t n,int flags){
 assert(flags&MSG_DONTWAIT);assert(n<=256);++now;int call=++calls[fd];
 if(fd==7){
  if(mode==1){errno=EPIPE;return -1;}
  if(mode==2){if(call==1){sent[fd].push_back(*static_cast<const std::uint8_t*>(p));return 1;}if(n>1)++payloadAttempts;errno=EAGAIN;return -1;}
  if(mode==3&&call>1){if(call==2){sent[fd].push_back(*static_cast<const std::uint8_t*>(p));return 1;}errno=ECONNRESET;return -1;}
  if(mode==4&&call>1){errno=EPIPE;return -1;}
 }
 auto bytes=static_cast<const std::uint8_t*>(p);sent[fd].insert(sent[fd].end(),bytes,bytes+n);return n;
}
#define send fakeSend
#define WEBSOCKETS_NETWORK_CLASS FakeTcp
class WebSockets {
public:
 virtual ~WebSockets()=default;
 virtual void clientDisconnect(WSclient_t*)=0;
 void clientDisconnect(WSclient_t*,std::uint16_t,char*=nullptr,std::size_t=0);
 std::uint8_t createHeader(std::uint8_t*,WSopcode_t,std::size_t,bool,std::uint8_t[4],bool);
 bool sendFrameHeader(WSclient_t*,WSopcode_t,std::size_t=0,bool=true);
 bool sendFrame(WSclient_t*,WSopcode_t,std::uint8_t*=nullptr,std::size_t=0,bool=true,bool=false);
 void headerDone(WSclient_t*);
 std::size_t write(WSclient_t*,std::uint8_t*,std::size_t);
 void handleWebsocket(WSclient_t*){}
};
class WebSocketsServerCore:public WebSockets {
public:
 WSclient_t _clients[2];String _base64Authorization,_origin,_protocol;std::size_t _mandatoryHttpHeaderCount=0;
 std::uint32_t _pingInterval=0,_pongTimeout=0;std::uint8_t _disconnectTimeoutCount=0;
 int disconnected=0,connected=0;
 void clientDisconnect(WSclient_t*)override;void dropNativeClient(WSclient_t*);bool clientIsConnected(WSclient_t*);
 bool sendTXT(std::uint8_t,std::uint8_t*,std::size_t,bool=false);
 bool broadcastTXT(std::uint8_t*,std::size_t,bool=false);
 void handleHeader(WSclient_t*,String*);
 bool readHttpHeader(WSclient_t*);
 WSclient_t *newClient(FakeTcp*); WSclient_t *handleNewClient(FakeTcp*); void handleClientData();
 void handleWebsocket(WSclient_t*){}
 void handleHBPing(WSclient_t*){}
 void handleHBTimeout(WSclient_t*){}
 void runCbEvent(std::uint8_t,WStype_t t,std::uint8_t*,std::size_t){if(t==WStype_CONNECTED)++connected;else ++disconnected;}
 bool hasMandatoryHeader(String){return false;}bool execHttpHeaderValidation(String,String){return true;}
 String acceptKey(String){return "test-accept";}
 void handleAuthorizationFailed(WSclient_t* c){clientDisconnect(c);}
 void handleNonWebsocketConnection(WSclient_t* c){clientDisconnect(c);}
 void attach(int i,WSclientsStatus_t status=WSC_CONNECTED){_clients[i]=WSclient_t{};_clients[i].num=i;_clients[i].tcp=new FakeTcp();_clients[i].tcp->descriptor=7+i;_clients[i].status=status;}
 ~WebSocketsServerCore(){for(auto& c:_clients)if(c.tcp)clientDisconnect(&c);}
};
'''.replace('char*=','char * =').replace('std::uint8_t*=','std::uint8_t * =')
post=r'''
int main(int argc,char** argv){
 assert(argc==2);int test=std::atoi(argv[1]);WebSocketsServerCore w;w.attach(0);auto& c=w._clients[0];std::uint8_t bytes[64];std::fill(bytes,bytes+64,'z');
 auto feed=[](WSclient_t& client,const std::string& data){client.tcp->rx=data;client.tcp->rxPos=0;};
 if(test==0){mode=2;assert(!w.sendTXT(0,bytes,8));assert(payloadAttempts==0);assert(!c.tcp&&c.status==WSC_NOT_CONNECTED);assert(w.disconnected==1&&stops==1&&destroyed==1);}
 if(test==1){mode=1;assert(!w.sendTXT(0,bytes,8));assert(!c.tcp&&w.disconnected==1&&stops==1);assert(calls[7]==1);}
 if(test==2){mode=3;assert(!w.sendTXT(0,bytes,8));assert(!c.tcp&&w.disconnected==1);assert(sent[7].size()==3);}
 if(test==3){mode=2;freeHeap=9000;assert(!w.sendTXT(0,bytes,8));assert(!c.tcp&&w.disconnected==1&&destroyed==1);}
 if(test==4){mode=2;c.status=WSC_HEADER;String line="\r\n";w.handleHeader(&c,&line);assert(!c.tcp&&c.status==WSC_NOT_CONNECTED);assert(w.connected==0&&w.disconnected==1);}
 if(test==5){mode=4;c.status=WSC_HEADER;String line="\r\n";w.handleHeader(&c,&line);assert(!c.tcp);assert(w.connected==0&&w.disconnected==1);}
 if(test==6){c.status=WSC_HEADER;String line="\r\n";w.handleHeader(&c,&line);assert(c.tcp&&c.status==WSC_CONNECTED);assert(w.connected==1&&w.disconnected==0);}
 if(test==7){mode=1;w.attach(1);assert(!w.broadcastTXT(bytes,8));assert(!c.tcp&&w._clients[1].tcp);assert(w.disconnected==1);assert(sent[8].size()==10);}
 if(test==8){mode=1;assert(!w.sendFrame(&c,WSop_ping));assert(!c.tcp&&w.disconnected==1);w.clientDisconnect(&c);assert(w.disconnected==1);}
 if(test==9){mode=1;w.WebSockets::clientDisconnect(&c,1000);assert(!c.tcp&&w.disconnected==1&&stops==1);}
 if(test==10){mode=2;assert(!w.sendFrameHeader(&c,WSop_text,8));assert(!c.tcp&&w.disconnected==1);}
 if(test==11){assert(w.sendTXT(0,bytes,8));assert(sent[7].size()==10&&sent[7][0]==0x81&&sent[7][1]==8);assert(std::equal(bytes,bytes+8,sent[7].begin()+2));assert(w.disconnected==0);}
 if(test==12){freeHeap=9000;assert(w.sendTXT(0,bytes,8));assert(sent[7].size()==10);assert(std::equal(bytes,bytes+8,sent[7].begin()+2));assert(w.disconnected==0);}
 if(test==13){c.status=WSC_HEADER;c.cUrl="";c.cHttpHandshakeStart=now;feed(c,"GET /live HTTP/1.1");assert(w.readHttpHeader(&c));assert(c.cHttpLine=="GET /live HTTP/1.1"&&c.cUrl.empty());c.tcp->rx+="\r\n";assert(w.readHttpHeader(&c));assert(c.cHttpLine.empty()&&c.cUrl=="/live");}
 if(test==14){c.status=WSC_HEADER;c.cHttpHandshakeStart=now;feed(c,"GET /live HTTP/1.1\r\nConnection: Upgrade\r\nUpgrade: websocket\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Key: key\r\n\r\n");for(int i=0;i<20&&c.status==WSC_HEADER;++i)w.readHttpHeader(&c);assert(c.status==WSC_CONNECTED&&c.cUrl=="/live");}
 if(test==15){c.status=WSC_HEADER;c.cHttpHandshakeStart=now;feed(c,std::string(513,'x'));for(int i=0;i<20&&c.tcp;++i)w.readHttpHeader(&c);assert(!c.tcp&&w.disconnected==1);}
 if(test==16){c.status=WSC_HEADER;c.cHttpHandshakeStart=now;std::string oversized;for(int i=0;i<400;++i)oversized+="X-Test: a\r\n";feed(c,oversized);for(int i=0;i<200&&c.tcp;++i)w.readHttpHeader(&c);assert(!c.tcp&&w.disconnected==1);}
 if(test==17){c.status=WSC_HEADER;c.cHttpHandshakeStart=UINT32_MAX-10;c.cHttpLine="x";now=4;assert(w.readHttpHeader(&c));now=4995;assert(!w.readHttpHeader(&c));assert(!c.tcp&&w.disconnected==1);}
 if(test==18){w.attach(1,WSC_HEADER);c.status=WSC_HEADER;c.cHttpHandshakeStart=now;w._clients[1].cHttpHandshakeStart=now;feed(c,std::string(100,'x'));assert(w.readHttpHeader(&c));const auto first=c.tcp->rxPos;feed(w._clients[1],std::string(100,'y'));assert(w.readHttpHeader(&w._clients[1]));assert(first==32&&w._clients[1].cHttpLine.size()==32);}
 if(test==19){c.status=WSC_HEADER;c.cHttpHandshakeStart=0;now=4999;w.handleClientData();assert(c.tcp);now=5000;w.handleClientData();assert(c.tcp);now=5001;w.handleClientData();assert(!c.tcp&&w.disconnected==1);}
 if(test==20){c.status=WSC_HEADER;c.cHttpHandshakeStart=now;feed(c,"GET /live HTTP/1.1\r\nConnection: Upgrade\r\nUpgrade: websocket\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Key: key\r\n\r\n");for(int i=0;i<20&&c.status==WSC_HEADER;++i)w.handleClientData();assert(c.status==WSC_CONNECTED&&w.connected==1);}
 if(test==21){c.status=WSC_HEADER;c.cHttpHandshakeStart=now;feed(c,std::string(100,'x'));w.handleClientData();assert(c.tcp&&c.cHttpLine.size()==32);const auto before=c.tcp->rxPos;w.attach(1,WSC_HEADER);w._clients[1].cHttpHandshakeStart=now;feed(w._clients[1],std::string(100,'y'));w.handleClientData();assert(c.tcp->rxPos==before+32&&w._clients[1].tcp->rxPos==32);}
 if(test==22){w.clientDisconnect(&c);auto* first=w.handleNewClient(new FakeTcp());assert(first==&w._clients[0]&&first->status==WSC_HEADER&&first->cHttpHeaderBytes==0);w.clientDisconnect(first);now=123;auto* reused=w.handleNewClient(new FakeTcp());assert(reused==first&&reused->status==WSC_HEADER&&reused->cHttpLine.empty()&&reused->cHttpHeaderBytes==0&&reused->cHttpHandshakeStart==123);}
 if(test==23){c.status=WSC_HEADER;c.cHttpHandshakeStart=UINT32_MAX-2;now=UINT32_MAX-1;w.handleClientData();assert(c.tcp);now=1;w.handleClientData();assert(c.tcp);now=4997;w.handleClientData();assert(c.tcp);now=4998;w.handleClientData();assert(!c.tcp);}
}
'''
with tempfile.TemporaryDirectory(prefix='coffeeroast-ws-cleanup-') as d:
 p=Path(d);(p/'probe.cpp').write_text(pre+bodies+post)
 subprocess.run(['c++','-std=c++17','-Wall','-Wextra','-Werror','-Wno-unused-parameter','-fsanitize=address,undefined','-g',str(p/'probe.cpp'),'-o',str(p/'probe')],check=True)
 failures=[]
 for i in range(24):
  r=subprocess.run([str(p/'probe'),str(i)],capture_output=True,text=True,timeout=5)
  if r.returncode:failures.append(i);print('FAIL',i,r.stderr.strip()[:500])
 assert not failures,f'production WS cleanup failures: {failures}'
print('PASS 24 production WS scenarios: real handleClientData/newClient/handleNewClient bodies, fragmented handshake, 32-byte fairness, 4096/512 limits, 4999/5000/5001ms deadline and wrap, slot reuse/disconnect, framing and exactly-once cleanup')
