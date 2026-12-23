"""Host-test production admission with the actual pinned Arduino parser methods.

Usage: python3 test_http_pinned_parser.py /path/to/esp32/3.3.10
No target compile: String, socket, handler registration and argument storage are
host seams. Header/raw/multipart parsing, Stream per-byte reads, NetworkClient
readBytes and production admission/replay code execute unchanged.
"""
from pathlib import Path
import hashlib
import subprocess
import sys
import tempfile
from test_http_lifecycle_runtime import ADAPTER, cls, methods, extract

sdk = Path(sys.argv[1]).resolve()
assert sdk.name == '3.3.10', 'Only reviewed Arduino ESP32 3.3.10 is supported'
parsing = (sdk / 'libraries/WebServer/src/Parsing.cpp').read_text()
stream = (sdk / 'cores/esp32/Stream.cpp').read_text()
client = (sdk / 'libraries/Network/src/NetworkClient.cpp').read_text()
functions = '\n'.join([
    extract(stream, 'int Stream::timedRead()'),
    extract(stream, 'String Stream::readStringUntil('),
    extract(client, 'size_t NetworkClient::readBytes(char'),
    extract(parsing, 'static char *readBytesWithTimeout('),
    extract(parsing, 'bool WebServer::_parseRequest('),
    extract(parsing, 'bool WebServer::_parseForm('),
    extract(parsing, 'bool WebServer::_parseFormUploadAborted('),
    extract(parsing, 'int WebServer::_uploadReadByte('),
    extract(parsing, 'void WebServer::_uploadWriteByte('),
])
assert hashlib.sha256(functions.encode()).hexdigest() == '9e18b963d0cee9946ce1548ab85575ba3683899e628dd9603437f56ff1626a56', 'Pinned parser methods changed; review before updating'
post = r'''
size_t BoundedWebServer::_currentClientWrite(const char*,size_t n){return n;}
size_t BoundedWebServer::_currentClientWrite_P(PGM_P,size_t n){return n;}
auto enqueue(BoundedWebServer&s,const std::string& wire){
  auto p=std::make_shared<Socket>();p->id=7;
  for(unsigned char c:wire)p->wire.push_back(c);
  s._server.pending.emplace_back(p);return p;
}
void ticks(BoundedWebServer&s){for(int i=0;i<12;++i)s.handleClient();}
int main(int argc,char**argv){
  assert(argc==2);int test=std::stoi(argv[1]);BoundedWebServer s(80);
  if(test==0){
    auto p=enqueue(s,"POST /ota HTTP/1.1\r\nContent-Length: 12000\r\nX: incomplete");
    ticks(s);assert(s.handler.selected==0&&s.handler.rawStarts==0&&s.dispatched==0);
    now=350;ticks(s);assert(!p->open);
  }
  if(test==1){
    std::string body(12000,'x');body[1436]='\0';body[8000]='\xff';
    auto p=enqueue(s,"POST /ota HTTP/1.1\r\nContent-Length: 12000\r\n\r\n"+body);
    p->bodyReadMs=60;ticks(s);
    assert(s.handler.rawStarts==1&&s.handler.rawEnds==1&&s.handler.rawAborts==0);
    assert(s.handler.body==body&&now>350&&s.dispatched==1&&!p->open);
  }
  if(test==2){
    auto p=enqueue(s,"POST /ota HTTP/1.1\r\nContent-Length: 12000\r\n\r\nshort");
    ticks(s);assert(s.handler.rawStarts==1&&s.handler.rawEnds==0&&s.handler.rawAborts==1&&s.dispatched==0&&!p->open);
  }
  if(test==3){
    std::string file(16000,'z');file[4000]='\0';file[8000]='\xff';
    const std::string body="--test-boundary\r\nContent-Disposition: form-data; name=\"file\"; filename=\"large.bin\"\r\nContent-Type: application/octet-stream\r\n\r\n"+file+"\r\n--test-boundary--\r\n";
    auto p=enqueue(s,"POST /upload HTTP/1.1\r\nContent-Type: multipart/form-data; boundary=test-boundary\r\nContent-Length: "+std::to_string(body.size())+"\r\n\r\n"+body);
    ticks(s);assert(s.handler.uploadStarts==1&&s.handler.uploadEnds==1&&s.handler.uploadAborts==0);
    assert(s.handler.body==file&&s.dispatched==1&&!p->open);
  }
  if(test==4){
    auto p=enqueue(s,"POST /upload HTTP/1.1\r\nContent-Type: multipart/form-data; boundary=test-boundary\r\nContent-Length: 10000\r\n\r\n--test-boundary\r\nContent-Disposition: form-data; name=\"file\"; filename=\"bad.bin\"\r\n\r\nshort");
    ticks(s);assert(s.handler.uploadStarts==1&&s.handler.uploadEnds==0&&s.handler.uploadAborts==1&&s.dispatched==0&&!p->open);
  }
  if(test==5){
    s.handler.rawEnabled=false;
    std::string body(9000,'q');
    auto p=enqueue(s,"POST /plain HTTP/1.1\r\nContent-Type: text/plain\r\nContent-Length: 9000\r\n\r\n"+body);
    p->bodyReadMs=500;ticks(s);
    assert(s.dispatched==1&&s._currentArgCount==1&&s._currentArgs[0].value.value==body&&now>350&&!p->open);
  }
  if(test==6){
    // Header plus body in NetworkClient's prefetched RX buffer, not raw socket.
    std::string body(2000,'r');auto p=enqueue(s,"POST /raw HTTP/1.1\r\nContent-Length: 2000\r\n\r\n"+body);
    p->buffered.swap(p->wire);ticks(s);
    assert(s.handler.body==body&&s.handler.rawEnds==1&&s.dispatched==1&&!p->open);
  }
  if(test==7){
    for(const auto& request:std::vector<std::string>{"POST / HTTP/1.1\r\nbroken\r\n\r\n","POST / HTTP/1.1\r\nContent-Length: 1\r\nContent-Length: 2\r\n\r\nx"}){
      auto p=enqueue(s,request);ticks(s);assert(s.handler.selected==0&&s.handler.rawStarts==0&&s.dispatched==0&&!p->open);
    }
  }
  if(test==8){
    std::string h="GET / HTTP/1.1\r\nX: ";h+=std::string(4096-h.size()-4,'x');h+="\r\n\r\n";
    auto p=enqueue(s,h);ticks(s);assert(s.dispatched==1&&!p->open);
  }
  if(test==9){
    auto a=enqueue(s,"POST /ota HTTP/1.1\r\nX: "+std::string(1500,'x')+"\r\nContent-Length: 12000\r\n\r\n"+std::string(12000,'b'));
    a->bodyReadMs=60;s.handleClient();
    auto b=enqueue(s,"GET / HTTP/1.1\r\n\r\n");s.handleClient();
    assert(now>350&&s.dispatched==1&&b->open);ticks(s);
    assert(s.dispatched==2&&!b->open);
  }
}
'''
with tempfile.TemporaryDirectory(prefix='coffeeroast-pinned-parser-') as directory:
    p = Path(directory)
    (p / 'probe.cpp').write_text('#include "http_parser_host_shim.h"\n' + functions + cls + methods + post)
    subprocess.run(['c++', '-std=c++17', '-Wall', '-Wextra', '-Werror', '-Wno-sign-compare',
                    '-fsanitize=address,undefined', '-fno-pie', '-no-pie', '-g',
                    '-I', str(ADAPTER), '-I', str(Path(__file__).parent),
                    str(p / 'probe.cpp'), '-o', str(p / 'probe')], check=True)
    for i in range(10):
        subprocess.run([str(p / 'probe'), str(i)], check=True, timeout=10)
print('PASS 10 production + pinned parser scenarios: partial rejection, streamed binary/raw abort, multipart/abort, plain, buffered RX, malformed, exact cap')
print('Executed pinned method SHA256:', hashlib.sha256(functions.encode()).hexdigest())
