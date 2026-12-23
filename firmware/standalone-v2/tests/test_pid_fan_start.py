#!/usr/bin/env python3
"""Compile actual API parser/cache predicate and transactional-start source with bounded I/O doubles."""
from pathlib import Path
import subprocess,sys,tempfile,re
src=Path(sys.argv[1]);sketch=(src/'examples/CoffeeRoastStandalone/CoffeeRoastStandalone.ino').read_text();api=(src/'examples/CoffeeRoastStandalone/LocalNetworkApi.cpp').read_text()
def function(text,marker):
 start=text.rindex(marker);a=text.index('{',start);depth=1;i=a+1
 while depth:
  depth+=(text[i]=='{')-(text[i]=='}');i+=1
 return text[start:i]
begin=function(sketch,'bool beginLoggedRun(')
parser=api[api.index('  const bool profileStart ='):api.index('  bool duplicate = false;',api.index('  const bool profileStart ='))]
identity=api[api.index('    duplicate = entry.action == action &&'):api.index('    conflict = !duplicate;',api.index('    duplicate = entry.action == action &&'))]
select=sketch[sketch.index('  profileCalibrationPendingMassG = confirmations.beanMassG;'):sketch.index('  profileCalibrationPendingRecipeId = confirmations.activeRecipeId;')]
profile=function(sketch,'bool beginProfileCalibrationRun(')
assert 'confirmations.fanPercent > configuredFanCeilingPercent()' in profile and '!coffeeroast::validBatchMassG(confirmations.beanMassG)' in profile
assert profile.index('profileCalibrationPendingFanPercent =')<profile.index('profileCalibrationStartPending = true;')<profile.index('beginLoggedRun(')
assert 'profileCalibrationStartPending ? profileCalibrationPendingMassG : selectedBatchMassG' in sketch
assert '"X-Calibration-Fan-Centipercent"' in api[api.index('const char* collectedHeaders'):api.index('server_.collectHeaders')]
headers=api[api.index('const char* collectedHeaders'):api.index('server_.collectHeaders')]
names=re.findall(r'"(X-[^\"]+)"',headers)
assert len(names)==len(set(names)), 'duplicate collected HTTP header'
code=r'''
#include <cassert>
#include <array>
#include <cstring>
#include <cmath>
#include <cstdint>
#include <string>
#include <map>
#include <algorithm>
#include <limits>
#include "coffeeroast/calibration.hpp"
using std::uint32_t;
using String=std::string;
enum class CalibrationApiAction {Start,Save,TemperatureSave,PreviewStart,FanSettingsSave,FanLimitSave,NormalCoolingFanSave};
struct Server {std::map<std::string,std::string> headers;bool hasHeader(const char* n){return headers.count(n);}std::string header(const char*n){return headers[n];}} server_;
''' + function(api,'bool parseDecimal(').replace('const String&','const std::string&').replace('value.isEmpty()', 'value.empty()') + r'''
int lastError=0;void sendJson(int status,const char*){lastError=status;}
uint32_t parsedFan=0,parsedMass=0;bool parsedPresent=false;
void parseRequest(CalibrationApiAction action,bool machineCalibrationAlias){
''' + parser + r'''
parsedFan=profileFanCentipercent;parsedMass=profileBeanMassG;parsedPresent=profileFanPresent;
}
struct Entry {std::array<char,192> fanPayload{};CalibrationApiAction action{CalibrationApiAction::Start};bool profileCalibration=true,profileFanPresent=true;uint32_t profileBeanMassG=150,profileFanCentipercent=10000,temperatureFactorMilli=1000;};
bool same(const Entry&entry,uint32_t profileBeanMassG,uint32_t profileFanCentipercent,bool profileFanPresent=true,bool profileStart=true){
 std::array<char,192> fanPayload{};
 bool duplicate=false,sameOptionalPid=true;uint32_t temperatureFactorMilli=1000;auto action=CalibrationApiAction::Start;
''' + identity + r'''
 return duplicate;
}
bool fanLimitPersistencePending=false;float currentCeiling=100;
float configuredFanCeilingPercent(){return currentCeiling;}
bool temperatureConfigValid=true,temperatureWritePending=false,recoveryApStartPending=false,recoveryCandidateStartPending=false,recoveryWifiTransitionPending=false,wifiTestPending=false,wifiCandidateStartPending=false,wifiScanPending=false,pairingPersistencePending=false,wifiPersistencePending=false,calibrationPersistencePending=false,runStartPersistencePending=false,runClearPersistencePending=false,activeRunContextValid=false,runFinishQueued=false,profileCalibrationStartPending=false;
bool recoveryApAllowsControl(bool){return true;}bool recipeMutationBusy(){return false;}
int queueStorage=1;int* runPersistenceRequestQueue=&queueStorage;int* runPersistenceTaskHandle=&queueStorage;
struct Calibration {coffeeroast::BatchFanCalibration fan{true,100,30,5,30};} storedCalibration;
bool validCalibrationRecord(const Calibration&){return true;}
struct Controller {float base=0,coolingMassFactor=1;bool accept=true;bool setNormalCoolingFanBatchMass(uint16_t m,uint16_t ref){if(!accept||!m||!ref)return false;coolingMassFactor=float(m)/ref;return true;}bool fanLimitConfigured(){return currentCeiling>=5;}bool setBatchBaseFanPercent(float f){base=f;return accept;}}controller;
uint16_t selectedBatchMassG=100,profileCalibrationPendingMassG=0;
float profileCalibrationPendingFanPercent=0;
enum class RunPersistenceAction {PersistStart};
struct RunPersistenceRequest {RunPersistenceAction action;uint32_t requestId;int context;};
uint32_t pendingRunStartRequestId=0;uint32_t allocateRunPersistenceRequestId(){return 7;}
bool contextOk=true,queueOk=true;constexpr int pdTRUE=1;
bool createActiveRunContext(uint32_t,int&){return contextOk;}
int xQueueSend(int*,RunPersistenceRequest*,uint32_t){return queueOk?pdTRUE:0;}
''' + begin + r'''
struct Confirmations{uint16_t beanMassG=150;bool profileFanPresent=true;float fanPercent=100;};
void select(const Confirmations&confirmations){
''' + select + r'''
}
int main(){
 Entry e;assert(same(e,150,10000));assert(!same(e,100,10000));assert(!same(e,150,7500));assert(!same(e,150,10000,false));assert(!same(e,150,10000,true,false));
 for(const char* f:{"500","3000","7500","10000"}){server_.headers={{"X-Bean-Mass-Grams","150"},{"X-Calibration-Fan-Centipercent",f}};lastError=0;parseRequest(CalibrationApiAction::Start,true);assert(!lastError&&parsedMass==150&&parsedPresent);}
 for(const char* f:{"499","10001","-1","NaN","","7500x","999999999999999999999999999"}){server_.headers={{"X-Bean-Mass-Grams","150"},{"X-Calibration-Fan-Centipercent",f}};lastError=0;parseRequest(CalibrationApiAction::Start,true);assert(lastError==400);}
 for(const char* m:{"89","151","150g",""}){server_.headers={{"X-Bean-Mass-Grams",m},{"X-Calibration-Fan-Centipercent","10000"}};lastError=0;parseRequest(CalibrationApiAction::Start,true);assert(lastError==400);}
 server_.headers={{"X-Bean-Mass-Grams","150"}};lastError=0;parseRequest(CalibrationApiAction::Start,true);assert(!lastError&&!parsedPresent);
 for(float fan:{30.f,45.f,75.f,100.f}){select({150,true,fan});profileCalibrationStartPending=true;runStartPersistencePending=false;assert(beginLoggedRun(10,true));assert(controller.base==fan);assert(profileCalibrationPendingMassG==150);assert(selectedBatchMassG==100&&storedCalibration.fan.anchorFanPercent==30);}
 select({150,false,0});assert(profileCalibrationPendingFanPercent==45);
 profileCalibrationStartPending=false;runStartPersistencePending=false;assert(beginLoggedRun(20,true));assert(controller.base==30); // next ordinary roast restores baseline
 runStartPersistencePending=false;calibrationPersistencePending=true;assert(!beginLoggedRun(20,true));calibrationPersistencePending=false;
 queueOk=false;assert(!beginLoggedRun(20,true)&&!runStartPersistencePending);queueOk=true;
 controller.accept=false;assert(!beginLoggedRun(20,true)&&!runStartPersistencePending);controller.accept=true;
 fanLimitPersistencePending=true;assert(!beginLoggedRun(20,true));fanLimitPersistencePending=false;
 currentCeiling=0;assert(!beginLoggedRun(20,true));currentCeiling=5;storedCalibration.fan.minimumFanPercent=10;assert(!beginLoggedRun(20,true));
}
'''
with tempfile.TemporaryDirectory(prefix='pid-fan-test-') as temp:
 p=Path(temp);(p/'test.cpp').write_text(code)
 subprocess.run(['g++','-std=c++17','-fsanitize=address,undefined','-fno-omit-frame-pointer','-I',str(src/'src'),str(p/'test.cpp'),str(src/'src/calibration.cpp'),str(src/'src/core.cpp'),str(src/'src/fan_limit.cpp'),'-o',str(p/'test')],check=True)
 subprocess.run([str(p/'test')],check=True)
print('PASS production API selection/cache predicate and transactional start: 100%, 150g, malformed/over-limit, absent-header compatibility, pending writes, queue failure, ordinary-start restoration')
