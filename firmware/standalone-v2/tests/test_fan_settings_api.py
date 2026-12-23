#!/usr/bin/env python3
"""Offline execution of actual API grammar, replay predicate and fan-only merge.

The HTTP server and queue are I/O doubles; extracted production statements and
real calibration codecs are compiled and executed under ASan/UBSan.
"""
from pathlib import Path
import re
import subprocess
import tempfile
ROOT = Path(__file__).resolve().parents[1]
api = (ROOT/'examples/CoffeeRoastStandalone/LocalNetworkApi.cpp').read_text()
ino = (ROOT/'examples/CoffeeRoastStandalone/CoffeeRoastStandalone.ino').read_text()

def function(text, signature):
    match = re.search(re.escape(signature)+r'[^;{]*\{', text)
    assert match, signature
    return text[match.start():text.index('\n}', match.end())+2]

raw = api[api.index('  const bool fanSettingsSave ='):api.index('  bool duplicate = false;', api.index('  const bool fanSettingsSave ='))]
validation = api[api.index('    if (normalCoolingFanSave) {'):api.index('    } else if (action == CalibrationApiAction::SetBatchMass)', api.index('    if (normalCoolingFanSave) {'))]+'\n    }\n'
identity = api[api.index('    duplicate = entry.action == action &&'):api.index('    conflict = !duplicate;', api.index('    duplicate = entry.action == action &&'))]
start = ino.index('  } else if (request.action == CalibrationApiAction::FanSettingsSave) {')
merge = ino[ino.index('\n', start)+1:ino.index('  } else if ((request.action == CalibrationApiAction::Start', start)]
cpp = r'''
#include "coffeeroast/calibration.hpp"
#include "coffeeroast/fan_limit.hpp"
#include <array>
#include <string>
#include <map>
#include <cassert>
#include <cstring>
#include <iostream>
using String=std::string;
using CalibrationPersistenceRecord=coffeeroast::PersistentBatchFanCalibration;
enum class CalibrationApiAction {FanLimitSave,FanSettingsSave,NormalCoolingFanSave,TemperatureSave,Save};
struct Server {std::map<std::string,std::string> headers;bool hasHeader(const char*n){return headers.count(n);}String header(const char*n){return headers[n];}}server_;
struct Confirmations {CalibrationPersistenceRecord manualCalibration{};coffeeroast::FanControlMode fanControlMode{};std::uint32_t expectedPidVersion=0,expectedFanLimitRevision=0,expectedNormalCoolingFanRevision=0;std::uint16_t fanLimitCentipercent=0,normalCoolingFanCentipercent=0;} confirmations;
int error=0;void sendJson(int e,const char*){error=e;}
std::array<char,192> parsedPayload{};
''' + function(api,'bool parseDecimal(').replace('const String&','const std::string&').replace('value.isEmpty()','value.empty()')+r'''
void parse(CalibrationApiAction action){error=0;confirmations={};
'''+raw+validation+r'''
 parsedPayload=fanPayload;
}
struct Entry {CalibrationApiAction action;std::array<char,192> fanPayload;bool profileCalibration=false,profileFanPresent=false;std::uint32_t profileBeanMassG=0,profileFanCentipercent=0,temperatureFactorMilli=1000;};
bool same(const Entry&entry,CalibrationApiAction action,const std::array<char,192>&fanPayload){
 bool duplicate=false,sameOptionalPid=true,profileStart=false,profileFanPresent=false;
 std::uint32_t profileBeanMassG=0,profileFanCentipercent=0,temperatureFactorMilli=1000;
'''+identity+r'''
 return duplicate;
}
CalibrationPersistenceRecord storedCalibration=coffeeroast::defaultMachineCalibration(coffeeroast::FanControlMode::PwmOpenLoop),captured{};
coffeeroast::FanControlMode capturedMode{};
struct {std::uint32_t version=7;}calibrationPersistentState;
coffeeroast::FanLimit confirmedFanLimit{6000,1};
bool cold=true,queueOK=true,calibrationPersistenceFailed=false;
unsigned writes=0;
bool fanMutationAllowed(){return cold;}
float configuredFanCeilingPercent(){return coffeeroast::fanLimitPercent(confirmedFanLimit);}
bool validCalibrationRecord(const CalibrationPersistenceRecord&r){return coffeeroast::validPersistentBatchFanCalibration(r);}
bool queueCalibrationPersistenceRecord(const CalibrationPersistenceRecord&r,coffeeroast::FanControlMode mode){if(!queueOK)return false;captured=r;capturedMode=mode;++writes;return true;}
struct {Confirmations confirmations;}request;
struct {coffeeroast::CalibrationError error;}response;
void executeMerge(){
'''+merge+r'''
}
int main(){
 using A=CalibrationApiAction;
 auto limit=[](){server_.headers={{"X-Fan-Limit-Centipercent","6000"},{"X-Fan-Limit-Revision","1"},{"X-Fan-Limit-Confirm","1"}};};
 limit();parse(A::FanLimitSave);assert(!error&&confirmations.fanLimitCentipercent==6000&&confirmations.expectedFanLimitRevision==1);
 Entry prior{A::FanLimitSave,parsedPayload};assert(same(prior,A::FanLimitSave,parsedPayload));assert(!same(prior,A::FanSettingsSave,parsedPayload));
 server_.headers["X-Fan-Limit-Centipercent"]="7000";parse(A::FanLimitSave);assert(!error&&!same(prior,A::FanLimitSave,parsedPayload));
 for(const char* value:{"500","5555","10000"}){limit();server_.headers["X-Fan-Limit-Centipercent"]=value;parse(A::FanLimitSave);assert(!error);}
 for(const char* value:{"0","499","10001","6000.0","-6000","6000x","NaN","","429496729600000000000000000000000000"}){limit();server_.headers["X-Fan-Limit-Centipercent"]=value;parse(A::FanLimitSave);assert(error==422);}
 for(const char* value:{"true","0",""," 1"}){limit();server_.headers["X-Fan-Limit-Confirm"]=value;parse(A::FanLimitSave);assert(error==422);}
 for(const char* value:{"0","1","4294967295"}){limit();server_.headers["X-Fan-Limit-Revision"]=value;parse(A::FanLimitSave);assert(!error);}
 for(const char* value:{"-1","4294967296","1x",""}){limit();server_.headers["X-Fan-Limit-Revision"]=value;parse(A::FanLimitSave);assert(error==422);}
 for(const char* key:{"X-Fan-Limit-Centipercent","X-Fan-Limit-Revision","X-Fan-Limit-Confirm"}){limit();server_.headers.erase(key);parse(A::FanLimitSave);assert(error==422);}
 auto fan=[](){server_.headers={{"X-Bean-Mass-Grams","110"},{"X-Calibration-Fan-Centipercent","3575"},{"X-Minimum-Fan-Centipercent","500"},{"X-Fallback-Fan-Centipercent","3500"},{"X-Fan-Control-Mode","esc-servo-pwm-open-loop"},{"X-Expected-Pid-Version","7"}};};
 fan();parse(A::FanSettingsSave);assert(!error&&confirmations.manualCalibration.fan.anchorBeanMassG==110&&confirmations.manualCalibration.fan.anchorFanPercent==35.75F&&confirmations.expectedPidVersion==7);
 Entry fanPrior{A::FanSettingsSave,parsedPayload};assert(same(fanPrior,A::FanSettingsSave,parsedPayload));
 for(const char* key:{"X-Bean-Mass-Grams","X-Calibration-Fan-Centipercent","X-Minimum-Fan-Centipercent","X-Fallback-Fan-Centipercent","X-Fan-Control-Mode","X-Expected-Pid-Version"}){fan();server_.headers.erase(key);parse(A::FanSettingsSave);assert(error==422);}
 for(const char* key:{"X-Calibration-Kp-Micro","X-Calibration-Ki-Micro","X-Calibration-Kd-Micro","X-Calibration-Derivative-Filter-Micro","X-Calibration-Integral-Min-Micro","X-Calibration-Integral-Max-Micro","X-Calibration-Future-Ms","X-Temperature-Factor-Milli"}){fan();server_.headers[key]="1";parse(A::FanSettingsSave);assert(error==422);}
 for(const char* value:{"89","151","110g"}){fan();server_.headers["X-Bean-Mass-Grams"]=value;parse(A::FanSettingsSave);assert(error==422);}
 fan();server_.headers["X-Expected-Pid-Version"]="8";parse(A::FanSettingsSave);assert(!error&&!same(fanPrior,A::FanSettingsSave,parsedPayload));
 storedCalibration.report.suggestedPid.kp=2.75F;storedCalibration.report.suggestedPid.ki=0.015F;
 const auto old=storedCalibration;
 fan();parse(A::FanSettingsSave);request.confirmations=confirmations;executeMerge();assert(response.error==coffeeroast::CalibrationError::None&&writes==1);
 auto expected=old;expected.fan=confirmations.manualCalibration.fan;
 coffeeroast::PersistentBatchFanCalibrationRecord a{},b{};
 assert(coffeeroast::encodePersistentBatchFanCalibration(expected,a)&&coffeeroast::encodePersistentBatchFanCalibration(captured,b)&&a==b);
 assert(capturedMode==coffeeroast::FanControlMode::EscServoPwmOpenLoop&&confirmedFanLimit.centipercent==6000);
 assert(storedCalibration.report.suggestedPid.ki==0.015F&&storedCalibration.fan.anchorBeanMassG==old.fan.anchorBeanMassG);
 request.confirmations.expectedPidVersion=6;executeMerge();assert(writes==1&&response.error==coffeeroast::CalibrationError::InvalidConfig);request.confirmations.expectedPidVersion=7;
 cold=false;executeMerge();assert(writes==1);cold=true;
 request.confirmations.manualCalibration.fan={true,100,70,65,70};executeMerge();assert(writes==1);request.confirmations.manualCalibration.fan=confirmations.manualCalibration.fan;
 queueOK=false;executeMerge();assert(writes==1&&response.error==coffeeroast::CalibrationError::ControllerBusy);
 std::cout<<"PASS production fan API: strict grammar/intent/bounds, payload replay conflicts, current-record merge, PID/report preservation, version/minimum/cold/queue gates\n";
}
'''
with tempfile.TemporaryDirectory(prefix='coffeeroast-fan-api-') as directory:
    d=Path(directory);(d/'test.cpp').write_text(cpp)
    subprocess.run(['g++','-std=c++17','-Wall','-Wextra','-fsanitize=address,undefined','-fno-omit-frame-pointer','-I'+str(ROOT/'src'),str(d/'test.cpp'),str(ROOT/'src/core.cpp'),str(ROOT/'src/calibration.cpp'),str(ROOT/'src/fan_limit.cpp'),'-o',str(d/'test')],check=True)
    subprocess.run([str(d/'test')],check=True)
