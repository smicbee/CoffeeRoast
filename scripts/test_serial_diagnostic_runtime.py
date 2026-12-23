"""Exercise actual USB diagnostic serializer with non-reading host/bridge busy."""
import json,subprocess,tempfile,re
from pathlib import Path
root=Path(__file__).resolve().parents[1]
s=(root/'firmware/standalone-v2/examples/CoffeeRoastStandalone/CoffeeRoastStandalone.ino').read_text()
a=s.index('void printHttpDiagnostics()');b=s.index('\nbool handleSerialConfiguration',a);body=s[a:b]
fields=list(dict.fromkeys(re.findall(r'diagnostic\.(\w+)',body)))
pre=r"""
#include <cstdint>
#include <cstddef>
#include <cstdio>
#include <string>
#include <iostream>
#include <cassert>
#include "TcpDiagnosticsJson.h"
#include "TcpAdmissionJson.h"
TcpAdmissionSnapshot copyTcpAdmission(){return {};}
TcpDiagnosticsSnapshot copyTcpDiagnostics(){return {};}
std::uint32_t millis(){return 123;}
struct Diagnostic {FIELDS};
struct Api {Diagnostic httpDiagnostics(){return {};}} networkApi;
struct Bridge {bool active=false;bool busy(){return active;}} serialHttpBridge;
struct SerialFake {
 int room=1024;int writes=0;std::string data;
 bool enqueueLine(const char* p,std::size_t){auto n=std::string(p).size()+2;if(n>static_cast<std::size_t>(room))return false;room-=n;data=std::string(p)+"\r\n";++writes;return true;}
} serialOutput;
""".replace('FIELDS',';'.join(('std::uint32_t lifecycleReasons[10]={' + ','.join(['4294967295U']*10) + '}') if x == 'lifecycleReasons' else 'std::uint32_t '+x+'=4294967295U' for x in fields)+';')
post=r"""
int main(){
 printHttpDiagnostics();assert(serialOutput.writes==1);std::cout<<serialOutput.data;
 for(int i=0;i<100;++i){printHttpDiagnostics();} assert(serialOutput.writes==1);
 serialOutput.room=0;printHttpDiagnostics();assert(serialOutput.writes==1);
 serialOutput.room=1024;serialHttpBridge.active=true;printHttpDiagnostics();assert(serialOutput.writes==1);
 printTcpDiagnostics();assert(serialOutput.writes==1);
 printTcpAdmission();assert(serialOutput.writes==1);
 serialHttpBridge.active=false;serialOutput.room=0;printTcpDiagnostics();assert(serialOutput.writes==1);
 serialOutput.room=1024;printTcpDiagnostics();assert(serialOutput.writes==2);
 assert(serialOutput.data.find("tcp.diagnostics")!=std::string::npos);
}
"""
with tempfile.TemporaryDirectory(prefix='coffeeroast-diag-') as d:
 p=Path(d);(p/'t.cpp').write_text(pre+body+post)
 subprocess.run(['c++','-std=c++17','-Wall','-Wextra','-fsanitize=address,undefined','-I',str(root/'firmware/standalone-v2/examples/CoffeeRoastStandalone'),str(p/'t.cpp'),'-o',str(p/'t')],check=True)
 row=json.loads(subprocess.check_output([str(p/'t')],timeout=5,text=True))
 assert row['kind']=='http.diagnostics' and all(x in row for x in fields)
 assert row['lifecycleReasons'] == [4294967295]*10
print('PASS production diagnostic: complete bounded worst-case JSON, no writes under backpressure, bridge TX exclusion')
