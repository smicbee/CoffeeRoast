"""Execute production HTTP admission/lifecycle, with deterministic Client/clock seams.
The parser seam checks complete framing and streams bodies; it is not an Arduino
parser integration test. No real sockets, hardware or network traffic are used.
"""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
ADAPTER = ROOT / 'examples/CoffeeRoastStandalone'

def extract(source, signature):
    start = source.index(signature)
    i = source.index('{', start)
    depth, j = 1, i + 1
    while depth:
        depth += (source[j] == '{') - (source[j] == '}')
        j += 1
    return source[start:j]

header = (ADAPTER / 'LocalNetworkApi.h').read_text()
source = (ADAPTER / 'LocalNetworkApi.cpp').read_text()
cls = extract(header, 'class BoundedWebServer final') + ';\n'
methods = '\n'.join(extract(source, signature) for signature in (
    'bool BoundedWebServer::canPreserveCurrentClient() const',
    'void BoundedWebServer::handleClient()',
))
for signature in ('void BoundedWebServer::close()', 'void BoundedWebServer::closeSlot('):
    if signature in source:
        methods += '\n' + extract(source, signature)
pre = r'''
#include <cassert>
#include <cstdint>
#include <cstddef>
#include <cstring>
#include <algorithm>
#include <array>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <vector>
using PGM_P = const char*;
std::uint32_t now = 0;
std::uint32_t millis() { return now; }
struct Socket { int id; bool open{true}; unsigned timeout{}; std::deque<unsigned char> bytes; };
struct NetworkClient {
  std::shared_ptr<Socket> socket;
  NetworkClient() = default;
  NetworkClient(std::shared_ptr<Socket> s): socket(s) {}
  virtual ~NetworkClient() = default;
  explicit operator bool() const { return fd() >= 0; }
  virtual int fd() const { return socket && socket->open ? socket->id : -1; }
  virtual int available() { return fd() >= 0 ? int(socket->bytes.size()) : 0; }
  virtual int read() { if (!available()) return -1; int c=socket->bytes.front(); socket->bytes.pop_front(); return c; }
  int read(std::uint8_t* b, size_t n) { size_t i=0; for (;i<n && available();++i) b[i]=static_cast<uint8_t>(read()); return int(i); }
  virtual int peek() { return available() ? socket->bytes.front() : -1; }
  void setTimeout(unsigned ms) { if(socket) socket->timeout=ms; }
  virtual void stop() { if(socket) socket->open=false; }
  void clear() { if(socket) socket->bytes.clear(); }
};
struct HttpDiagnosticsState { int mux{}; struct { unsigned acceptedRequests{}; std::array<unsigned, 10> lifecycleReasons{}; } snapshot; };
HttpDiagnosticsState* gHttpDiagnostics = nullptr;
#define portENTER_CRITICAL(x) ((void)(x))
#define portEXIT_CRITICAL(x) ((void)(x))
enum { HttpDiagAccept, HttpDiagParse, HttpDiagHandler, HC_NONE, HC_WAIT_READ, CONTENT_LENGTH_NOT_SET };
void httpDiagPhase(int, int = -1) {}
void httpDiagClose(NetworkClient& client) { client.stop(); }
struct Server {
  std::deque<NetworkClient> pending;
  NetworkClient accept() { if(pending.empty()) return {}; auto c=pending.front();pending.pop_front();return c; }
};
struct Chain { template<class T,class F> void runChain(T&,F f) { f(); } };
struct WebServer {
  explicit WebServer(int) {}
  virtual ~WebServer()=default;
  virtual size_t _currentClientWrite(const char*,size_t n) { return n; }
  virtual size_t _currentClientWrite_P(PGM_P,size_t n) { return n; }
  virtual void close() {}
  void stop() { close(); }
  Server _server;
  NetworkClient _currentClient;
  int _currentStatus{HC_NONE};
  std::uint32_t _statusChange{};
  int _contentLength{},_responseCode{};
  std::unique_ptr<int> _currentUpload,_currentRaw;
  std::unique_ptr<Chain> _chain;
  std::function<void()> handler=[]{};
  std::vector<int> dispatched;
  unsigned parseCalls{}, rawStarts{}, rawEnds{};
  bool parseOk{true};
  std::string body;
  bool _parseRequest(NetworkClient& c) {
    ++parseCalls;
    std::string h;
    while(c.available()) { int b=c.read(); if(b<0) break; h+=char(b); if(h.size()>=4 && h.substr(h.size()-4)=="\r\n\r\n") break; }
    if(!parseOk) return false;
    // Deliberately permissive like the old parser's timeout/empty-line exit:
    // admission must prevent this callback on incomplete/malformed input.
    auto pos=h.find("Content-Length: ");
    if(pos!=std::string::npos) {
      ++rawStarts;
      size_t n=std::stoul(h.substr(pos+16));
      body.clear();
      while(body.size()<n) { int b=c.read(); if(b<0) return false; body+=char(b); now+=1; }
      ++rawEnds;
    }
    c.clear(); return true;
  }
  void _clearResponseHeaders() {}
  void _handleRequest() { dispatched.push_back(_currentClient.fd()); handler(); }
};
'''
if (ADAPTER / 'HttpHeaderAdmission.h').exists():
    pre += '#include "HttpHeaderAdmission.h"\n'
post = r'''
size_t BoundedWebServer::_currentClientWrite(const char*,size_t n) { return n; }
size_t BoundedWebServer::_currentClientWrite_P(PGM_P,size_t n) { return n; }
auto enqueue(BoundedWebServer& s,int id,const std::string& bytes="") {
  auto p=std::make_shared<Socket>();p->id=id;
  for(unsigned char c:bytes) p->bytes.push_back(c);
  s._server.pending.emplace_back(p);return p;
}
void feed(std::shared_ptr<Socket> p,const std::string& b) { for(unsigned char c:b)p->bytes.push_back(c); }
const std::string get="GET / HTTP/1.1\r\nHost: roaster\r\n\r\n";
void tick(BoundedWebServer& s,unsigned count=8) { for(unsigned i=0;i<count;++i)s.handleClient(); }
int main(int argc,char**argv) {
  assert(argc==2);int test=std::stoi(argv[1]);BoundedWebServer s(80);
  HttpDiagnosticsState diagnostics; s.setDiagnostics(&diagnostics);
  if(test==0) { auto a=enqueue(s,1,"POST /mutate HTTP/1.1\r\nX: partial");tick(s);assert(s.parseCalls==0 && s.dispatched.empty());now=350;tick(s);assert(!a->open); }
  if(test==1) { auto a=enqueue(s,1);auto b=enqueue(s,2,get);tick(s);assert(a->open && s.dispatched==std::vector<int>{2} && !b->open && now==0); }
  if(test==2) { auto a=enqueue(s,1,"GET / HTTP/1.1\r\nX: ");s.handleClient();for(int i=0;i<4;++i){now+=100;feed(a,"a");s.handleClient();}assert(!a->open && s.parseCalls==0); assert(diagnostics.snapshot.lifecycleReasons[1]==1); }
  if(test==3) { std::string h="GET / HTTP/1.1\r\nX: ";h+=std::string(4096-h.size()-4,'a');h+="\r\n\r\n";auto a=enqueue(s,1,h);tick(s);assert(!a->open && s.dispatched.size()==1); }
  if(test==4) { auto a=enqueue(s,1,"GET / HTTP/1.1\r\nX: "+std::string(4096,'a'));tick(s);assert(!a->open && s.parseCalls==0); assert(diagnostics.snapshot.lifecycleReasons[2]==1); }
  if(test==5) { auto a=enqueue(s,1,"POST /mutate HTTP/1.1\r\nbroken\r\n\r\n");tick(s);assert(!a->open && s.parseCalls==0 && s.rawStarts==0); assert(diagnostics.snapshot.lifecycleReasons[3]==1); }
  if(test==6) { now=UINT32_MAX-100;auto a=enqueue(s,1,"GET ");s.handleClient();now+=349;tick(s);assert(a->open);now+=1;tick(s);assert(!a->open && s.parseCalls==0); }
  if(test==7) { auto a=enqueue(s,7,"GET /old ");s.handleClient();a->open=false;auto b=enqueue(s,7,get);tick(s);assert(!b->open && s.dispatched==std::vector<int>{7}); }
  if(test==8) { auto a=enqueue(s,1,"POST /old ");s.handleClient();s.stop();assert(!a->open);auto b=enqueue(s,1,get);tick(s);assert(!b->open && s.dispatched.size()==1); }
  if(test==9) { std::string body(12000,'x');body[1436]='\0';auto a=enqueue(s,1,"POST /ota HTTP/1.1\r\nContent-Length: 12000\r\n\r\n"+body);tick(s);assert(!a->open && s.body==body && s.rawStarts==1 && s.rawEnds==1 && now>350 && s.dispatched.size()==1); }
  if(test==10) { s.handler=[&]{if(s.canPreserveCurrentClient())s.preserveCurrentClient();};auto a=enqueue(s,1,get);tick(s);assert(a->open);for(int i=0;i<3;++i){feed(a,get);tick(s);}assert(!a->open && s.dispatched.size()==4); }
  if(test==11) { s.handler=[&]{if(s.canPreserveCurrentClient())s.preserveCurrentClient();};auto a=enqueue(s,1,get);tick(s);now=250;feed(a,get);tick(s);assert(!a->open && s.dispatched.size()==1); }
  if(test==12) { auto a=enqueue(s,1,get);s.parseOk=false;s._currentRaw=std::make_unique<int>(1);s._currentUpload=std::make_unique<int>(2);tick(s);assert(!a->open && s.dispatched.empty() && !s._currentRaw && !s._currentUpload); assert(diagnostics.snapshot.lifecycleReasons[4]==1); }
  if(test==13) { s._chain=std::make_unique<Chain>();auto a=enqueue(s,1,get);tick(s);assert(!a->open && a->timeout==350 && s.dispatched.size()==1); }
  if(test==14) { for(const auto& bad:std::vector<std::string>{"Bad line\r\n\r\n","GET / HTTP/1.1\n\n","POST / HTTP/1.1\r\nContent-Length: -1\r\n\r\n","POST / HTTP/1.1\r\nContent-Length: 1\r\nContent-Length: 1\r\n\r\nx","POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n","POST / HTTP/1.1\r\nContent-Length: 2147483648\r\n\r\n"}) { auto a=enqueue(s,1,bad);tick(s);assert(!a->open && s.parseCalls==0); } }
  if(test==15) { auto a=enqueue(s,1,"GET / HTTP/1.1\r\nX: slow");s.handleClient();auto b=enqueue(s,2,get);tick(s);assert(a->open && !b->open && s.dispatched==std::vector<int>{2});feed(a,"\r\n\r\n");tick(s);assert(!a->open && s.dispatched==std::vector<int>({2,1})); }
}
'''
def run_cases(test_source, count):
    with tempfile.TemporaryDirectory(prefix='coffeeroast-http-lifecycle-') as directory:
        p = Path(directory)
        (p / 'probe.cpp').write_text(pre + cls + methods + test_source)
        subprocess.run(['c++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
                        '-fsanitize=address,undefined', '-fno-pie', '-no-pie', '-g',
                        '-I', str(ADAPTER), str(p / 'probe.cpp'), '-o', str(p / 'probe')], check=True)
        failures = []
        for i in range(count):
            r = subprocess.run([str(p / 'probe'), str(i)], capture_output=True, text=True, timeout=10)
            if r.returncode:
                failures.append(i)
                print('FAIL', i, r.stderr.strip()[:800], flush=True)
        assert not failures, f'production HTTP lifecycle regressions failed: {failures}'

if __name__ == "__main__":
    run_cases(post, 16)
    print("PASS 16 production HTTP admission/lifecycle scenarios (ASan/UBSan)")
