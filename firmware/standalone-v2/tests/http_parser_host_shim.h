// Host seams for executing unmodified pinned Arduino parser/Stream methods.
// String and sockets are deterministic test doubles, not parser replacements.
#pragma once
#include <algorithm>
#include <array>
#include <cassert>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <vector>
using PGM_P = const char*;
#define F(x) x
#define FPSTR(x) x
#define PROGMEM
#define log_v(...) ((void)0)
#define log_e(...) ((void)0)
#define log_w(...) ((void)0)
std::uint32_t now=0;
std::uint32_t millis() { return now; }
void delay(unsigned n) { now+=n; }
void yield() { ++now; }
class String {
 public:
  std::string value;
  String()=default;
  String(const char* s):value(s?s:""){}
  String(std::string s):value(std::move(s)){}
  size_t length()const{return value.size();}
  const char* c_str()const{return value.c_str();}
  int indexOf(char c,unsigned from=0)const{auto n=value.find(c,from);return n==std::string::npos?-1:int(n);}
  String substring(unsigned begin,unsigned end=UINT32_MAX)const{
    begin=std::min(begin,unsigned(value.size()));end=std::min(end,unsigned(value.size()));
    if(begin>end)std::swap(begin,end);
    return value.substr(begin,end-begin);
  }
  bool startsWith(const String& s)const{return value.rfind(s.value,0)==0;}
  bool equalsIgnoreCase(const String& s)const{
    if(value.size()!=s.value.size())return false;
    for(size_t i=0;i<value.size();++i)if(std::tolower((unsigned char)value[i])!=std::tolower((unsigned char)s.value[i]))return false;
    return true;
  }
  void trim(){auto first=value.find_first_not_of(" \t\r\n");if(first==std::string::npos){value.clear();return;}value=value.substr(first,value.find_last_not_of(" \t\r\n")-first+1);}
  void replace(const char* a,const char* b){for(size_t pos=0;(pos=value.find(a,pos))!=std::string::npos;pos+=std::strlen(b))value.replace(pos,std::strlen(a),b);}
  long toInt()const{return std::strtol(value.c_str(),nullptr,10);}
  String& operator+=(const String& b){value+=b.value;return *this;}
  String& operator+=(char c){value+=c;return *this;}
  friend String operator+(const String&a,const String&b){return a.value+b.value;}
  friend bool operator==(const String&a,const String&b){return a.value==b.value;}
  friend bool operator!=(const String&a,const String&b){return !(a==b);}
};
class Stream {
 protected:
  unsigned long _timeout=1000,_startMillis=0;
 public:
  virtual ~Stream()=default;
  virtual int read()=0;
  int timedRead();
  String readStringUntil(char terminator);
  unsigned long getTimeout()const{return _timeout;}
};
struct Socket {
  int id;
  bool open=true;
  std::deque<uint8_t> buffered, wire;
  size_t received=0;
  // Each bulk body read advances the clock, preserving valid slow uploads.
  unsigned bodyReadMs=0;
};
class NetworkClient : public Stream {
 public:
  std::shared_ptr<Socket> socket;
  NetworkClient()=default;
  NetworkClient(std::shared_ptr<Socket>s):socket(s){}
  virtual int fd()const{return socket&&socket->open?socket->id:-1;}
  virtual int available(){return fd()<0?0:int(socket->buffered.size()+socket->wire.size());}
  virtual int read(){uint8_t c;int n=read(&c,1);if(n<=0){++now;return -1;}return c;}
  int read(uint8_t* p,size_t n){
    if(fd()<0)return -1;
    if(n>1)now+=socket->bodyReadMs;
    size_t i=0;
    for(;i<n && available();++i){
      if(socket->buffered.empty())for(size_t j=0;j<1436&&!socket->wire.empty();++j){socket->buffered.push_back(socket->wire.front());socket->wire.pop_front();}
      p[i]=socket->buffered.front();socket->buffered.pop_front();++socket->received;
    }
    return int(i);
  }
  virtual int peek(){if(!available())return -1;return socket->buffered.empty()?socket->wire.front():socket->buffered.front();}
  size_t readBytes(char* buffer,size_t length);
  size_t readBytes(uint8_t* buffer,size_t length){return readBytes(reinterpret_cast<char*>(buffer),length);}
  void setTimeout(unsigned ms){_timeout=ms;}
  virtual void stop(){if(socket)socket->open=false;socket.reset();}
  void clear(){if(socket){socket->wire.clear();socket->buffered.clear();}}
  bool connected(){return fd()>=0;}
};
#include "HttpHeaderAdmission.h"
struct HttpDiagnosticsState {int mux{};struct {unsigned acceptedRequests{};std::array<unsigned,10> lifecycleReasons{};}snapshot;};
#define portENTER_CRITICAL(x) ((void)(x))
#define portEXIT_CRITICAL(x) ((void)(x))
enum {HttpDiagAccept,HttpDiagParse,HttpDiagHandler,HC_NONE,HC_WAIT_READ,CONTENT_LENGTH_NOT_SET};
void httpDiagPhase(int,int=-1){}
void httpDiagClose(NetworkClient& c){c.stop();}
struct Server {std::deque<NetworkClient> pending;NetworkClient accept(){if(pending.empty())return {};auto c=pending.front();pending.pop_front();return c;}};
struct Chain {template<class T,class F>void runChain(T&,F f){f();}};
enum HTTPMethod {HTTP_ANY,HTTP_GET,HTTP_POST,HTTP_PUT,HTTP_PATCH,HTTP_DELETE};
const char* _http_method_str[]={"ANY","GET","POST","PUT","PATCH","DELETE"};
namespace mime {enum {txt};struct Mime {const char* mimeType;};Mime mimeTable[]={{"text/plain"}};}
const char Content_Type[]="Content-Type",filename[]="filename";
constexpr size_t HTTP_RAW_BUFLEN=1436,HTTP_UPLOAD_BUFLEN=1436;
constexpr int HTTP_MAX_POST_WAIT=5000,WEBSERVER_MAX_POST_ARGS=32;
enum {RAW_START,RAW_WRITE,RAW_END,RAW_ABORTED,UPLOAD_FILE_START,UPLOAD_FILE_WRITE,UPLOAD_FILE_END,UPLOAD_FILE_ABORTED};
struct HTTPRaw {int status{};size_t totalSize{},currentSize{};uint8_t buf[HTTP_RAW_BUFLEN];};
struct HTTPUpload {int status{};String name,filename,type;size_t totalSize{},currentSize{};uint8_t buf[HTTP_UPLOAD_BUFLEN];};
struct RequestArgument {String key,value;RequestArgument*next=nullptr;};
struct WebServer;
struct RequestHandler {
  unsigned selected{},rawStarts{},rawEnds{},rawAborts{},uploadStarts{},uploadEnds{},uploadAborts{};
  bool rawEnabled=true;
  std::string body;
  RequestHandler*next(){return nullptr;}
  bool canHandle(WebServer&,HTTPMethod,const String&){++selected;return true;}
  bool canRaw(WebServer&,const String&){return rawEnabled;}
  bool canUpload(WebServer&,const String&){return true;}
  void raw(WebServer&,const String&,HTTPRaw& r){
    if(r.status==RAW_START){++rawStarts;body.clear();}
    if(r.status==RAW_WRITE)body.append(reinterpret_cast<char*>(r.buf),r.currentSize);
    if(r.status==RAW_END)++rawEnds;
    if(r.status==RAW_ABORTED)++rawAborts;
  }
  void upload(WebServer&,const String&,HTTPUpload& r){
    if(r.status==UPLOAD_FILE_START){++uploadStarts;body.clear();}
    if(r.status==UPLOAD_FILE_WRITE)body.append(reinterpret_cast<char*>(r.buf),r.currentSize);
    if(r.status==UPLOAD_FILE_END)++uploadEnds;
    if(r.status==UPLOAD_FILE_ABORTED)++uploadAborts;
  }
};
struct WebServer {
  explicit WebServer(int){}
  virtual ~WebServer(){delete[] _currentArgs;delete[] _postArgs;}
  virtual void close(){}
  void stop(){close();}
  virtual size_t _currentClientWrite(const char*,size_t n){return n;}
  virtual size_t _currentClientWrite_P(PGM_P,size_t n){return n;}
  Server _server;NetworkClient _currentClient;
  int _currentStatus=HC_NONE,_contentLength=0,_responseCode=0;
  std::unique_ptr<HTTPRaw> _currentRaw;
  std::unique_ptr<HTTPUpload> _currentUpload;
  std::unique_ptr<Chain> _chain;
  RequestHandler handler;
  RequestHandler *_firstHandler=&handler,*_currentHandler=nullptr;
  RequestArgument *_currentHeaders=nullptr,*_currentArgs=nullptr,*_postArgs=nullptr;
  int _currentArgCount=0,_postArgsLen=0,_currentVersion=0;
  bool _collectAllHeaders=false,_chunked=false;
  uint32_t _clientContentLength=0;
  HTTPMethod _currentMethod=HTTP_ANY;
  String _currentUri,_hostHeader;
  unsigned dispatched=0;
  void collectAllHeaders(){}
  void _collectHeader(const char*,const char*){}
  void _parseArguments(const String&){delete[] _currentArgs;_currentArgs=new RequestArgument[32];_currentArgCount=0;}
  bool _parseRequest(NetworkClient&);
  bool _parseForm(NetworkClient&,const String&,uint32_t);
  bool _parseFormUploadAborted();
  int _uploadReadByte(NetworkClient&);
  void _uploadWriteByte(uint8_t);
  bool hasArg(const char*){return false;}
  String arg(const char*){return {};}
  void _clearResponseHeaders(){}
  bool _handleRequest(){++dispatched;return true;}
};
