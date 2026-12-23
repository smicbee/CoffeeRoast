#!/usr/bin/env python3
"""Offline runtime tests of production adapter functions; no device I/O.

Compile the actual actuator, admission and NVS-worker bodies against recording
GPIO/Preferences/queue doubles. This is not physical PWM, NVS or HIL acceptance.
"""
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
SKETCH = ROOT / 'examples/CoffeeRoastStandalone/CoffeeRoastStandalone.ino'
API = ROOT / 'examples/CoffeeRoastStandalone/LocalNetworkApi.cpp'


def function(text, signature):
    match = re.search(re.escape(signature) + r'[^;{]*\{', text)
    assert match, signature
    return text[match.start():text.index('\n}', match.end()) + 2]


def structure(text, name):
    start = text.index('struct ' + name + ' {')
    return text[start:text.index('\n};', start) + 3]


class AdapterTests(unittest.TestCase):
    def test_real_runtime_functions_with_fault_injected_io(self):
        source = SKETCH.read_text()
        worker = function(source, 'void calibrationPersistenceTaskEntry(')
        consumer = function(source, 'void processCalibrationPersistenceResults(')
        # Preserve the actual queue loop and complete fan-result branch. Unrelated
        # sensor/legacy-calibration result paths are outside this focused harness.
        cut = consumer.index('\n    calibrationPersistencePending = false;', consumer.index('if (result.fanLimitOnly)'))
        consumer = consumer[:cut] + '\n    throw std::logic_error("unexpected non-fan result");\n  }\n}\n'
        functions = [function(source, name) for name in [
            'float clampPercent(', 'void writeHeaterOutput(', 'void forceSafePins(', 'float configuredFanCeilingPercent(', 'void writeEscPercent(', 'void updateFan(',
            'bool fanMutationAllowed(', 'bool queueNormalCoolingFanPersistence(', 'bool queueFanLimitPersistence(', 'bool persistFanLimitLocked(', 'bool persistNormalCoolingFanLocked(', 'bool restoreNormalCoolingFanPreferenceLocked(', 'void invalidateFanLimitAfterWorkerFailure',
            'bool otaBootSelfTestHealthy(']]
        constants = '\n'.join(re.findall(r'^constexpr (?:float|std::uint\w+) k(?:PwmFanRampPercentPerSecond|EscFanRampPercentPerSecond|EscPwmFrequencyHz|EscPwmResolutionBits|EscMinimumPulseUs|EscMaximumPulseUs) = .*;', source, re.M))
        prefix = r'''
#include "coffeeroast/core.hpp"
#include "coffeeroast/fan_limit.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <deque>
#include <iostream>
#include <vector>
#include <stdexcept>
using namespace coffeeroast;
unsigned checks=0,failures=0;
#define CHECK(x) do {++checks;if(!(x)){std::cerr<<__LINE__<<": " #x "\n";++failures;}} while(false)
FanLimit confirmedFanLimit{6000U,1U};
float fanAppliedPercent=0.F,fanRampedPercent=0.F,fanOutputDemandPercent=0.F;
float heaterOutputDemandPercent=0.F;
bool heaterOutputOn=false;
const char* heaterOutputOwner="protection";
float rawTemperatureC=25.F,temperatureC=25.F;
FanControlMode fanControlMode=FanControlMode::PwmOpenLoop;
constexpr int kEscSignalPin=1,kPwmFanPin=2,kHeaterPin=3,LOW=0,HIGH=1;
bool escPwmAttached=true;int lastHeater=0;unsigned publications=0;
void digitalWrite(int pin,int value){if(pin==kHeaterPin)lastHeater=value;}
void publishFanState(){++publications;} // network snapshot sink; core/record assertions remain real
unsigned lastPwm=0,lastEsc=0;
void analogWrite(int pin, unsigned value){CHECK(pin==kPwmFanPin);lastPwm=value;}
void ledcWrite(int pin, unsigned value){CHECK(pin==kEscSignalPin);lastEsc=value;}
ControllerConfig controllerConfig(){ControllerConfig c{};c.absoluteFanLimitPercent=60.F;return c;}
StandaloneController controller(controllerConfig());
struct CalibrationPersistentState {int unrelatedTestPayload=0;};
struct {struct {float minimumFanPercent=5.F;} fan;} storedCalibration;
bool recipeStorageReady=true,temperatureConfigValid=true,sensorValid=true;
bool calibrationActive=false,recipeBusy=false,escActive=false;
struct {bool active()const{return calibrationActive;}} calibrationRunner;
bool currentSensorOk(std::uint32_t){return sensorValid;}
constexpr int WL_CONNECTED=3;
bool stationConnected=true,listenerReady=true;
struct {int status()const{return stationConnected?WL_CONNECTED:0;}} WiFi;
struct {bool running()const{return listenerReady;}} networkApi;
struct StorageStatus {bool mounted=true,writeHealthy=true,recoveryOk=true,criticalPending=false,active=false;};
StorageStatus storageStatus;
struct {StorageStatus status()const{return storageStatus;}} roastLogStore;
void* otaBootTaskHandle=reinterpret_cast<void*>(4);
bool recipeMutationBusy(){return recipeBusy;}
bool escDebugIsActive(){return escActive;}
std::uint32_t millis(){return 1U;}
bool fanPreviewActive=false,activeRunContextValid=false,profileCalibrationSessionActive=false,profileCalibrationStartPending=false;
bool runStartPersistencePending=false,runClearPersistencePending=false,interruptedRecoveryPersistencePending=false;
bool calibrationPersistencePending=false,fanLimitPersistencePending=false,fanLimitPersistenceFailed=false;
bool normalCoolingFanPersistencePending=false,normalCoolingFanPersistenceFailed=false,normalCoolingFanRecordInvalid=false,normalCoolingFanRecordPresent=false;
NormalCoolingFan confirmedNormalCoolingFan{6000U,1U};
bool temperatureWritePending=false,pairingPersistencePending=false,wifiPersistencePending=false,wifiCandidatePending=false,wifiCandidateStartPending=false,wifiScanPending=false;
bool mqttPersistencePending=false,recoveryApStartPending=false,recoveryApStopPending=false,recoveryCandidateStartPending=false,recoveryWifiTransitionPending=false,otaActive=false,otaRebootPending=false;
void* calibrationPersistenceRequestQueue=reinterpret_cast<void*>(1);
void* calibrationPersistenceResultQueue=reinterpret_cast<void*>(2);
void* calibrationPersistenceTaskHandle=reinterpret_cast<void*>(3);
constexpr int pdTRUE=1,portMAX_DELAY=9999;
constexpr unsigned kWorkerResultSendTimeoutMs=10,kCalibrationWorkerFailure=1;
unsigned pdMS_TO_TICKS(unsigned value){return value;}
unsigned deliveryFailures=0,unrelatedWrites=0;
void latchWorkerDeliveryFailure(unsigned){++deliveryFailures;}
bool locked=true;
bool lockPreferences(){return locked;}
void unlockPreferences(){}
bool persistTemperatureCorrectionLocked(unsigned){++unrelatedWrites;return false;}
bool persistCalibrationStateLocked(const CalibrationPersistentState&){++unrelatedWrites;return false;}
constexpr const char* kFanLimitPreferenceKey="fan_limit";
constexpr const char* kNormalCoolingFanPreferenceKey="cool_fan";
struct FakePreferences {
 std::vector<std::uint8_t> bytes;
 unsigned failedWrites=0;bool corruptRead=false,shortRead=false,failRemove=false;
 bool isKey(const char*)const{return !bytes.empty();}
 bool remove(const char*){if(failRemove)return false;bytes.clear();return true;}
 std::size_t getBytesLength(const char*)const{return bytes.size();}
 std::size_t putBytes(const char*,const void* p,std::size_t size){
   if(failedWrites){--failedWrites;bytes.assign(size/2,0xEE);return size/2;}
   const auto* b=static_cast<const std::uint8_t*>(p);bytes.assign(b,b+size);return size;
 }
 std::size_t getBytes(const char*,void* p,std::size_t size){
   auto n=std::min(size,bytes.size());if(shortRead&&n)--n;std::memcpy(p,bytes.data(),n);
   if(corruptRead&&n)static_cast<std::uint8_t*>(p)[0]^=1U;return n;
 }
} preferences;
'''
        queue = r'''
std::deque<CalibrationPersistenceRequest> requests;
std::deque<CalibrationPersistenceResult> results;
bool queueAdmit=true,resultQueueAdmit=true;
struct EmptyQueue {};
int xQueueSend(void* queue,const CalibrationPersistenceRequest* value,unsigned){CHECK(queue==calibrationPersistenceRequestQueue);if(!queueAdmit)return 0;requests.push_back(*value);return pdTRUE;}
int xQueueSend(void* queue,const CalibrationPersistenceResult* value,unsigned){CHECK(queue==calibrationPersistenceResultQueue);if(!resultQueueAdmit)return 0;results.push_back(*value);return pdTRUE;}
int xQueueReceive(void* queue,CalibrationPersistenceRequest* value,int){CHECK(queue==calibrationPersistenceRequestQueue);if(requests.empty())throw EmptyQueue{};*value=requests.front();requests.pop_front();return pdTRUE;}
int xQueueReceive(void* queue,CalibrationPersistenceResult* value,unsigned){CHECK(queue==calibrationPersistenceResultQueue);if(results.empty())return 0;*value=results.front();results.pop_front();return pdTRUE;}
'''
        tests = r'''
void runWorker(){try{calibrationPersistenceTaskEntry(nullptr);}catch(const EmptyQueue&){};}
void testNormalCoolingTransactions(){
 for(bool prior:{false,true}) for(bool rejectApply:{false,true}){
  requests.clear();results.clear();preferences.bytes.clear();locked=queueAdmit=true;sensorValid=true;
  confirmedFanLimit={6000U,1U};
  confirmedNormalCoolingFan=prior?NormalCoolingFan{3000U,1U}:NormalCoolingFan{};
  normalCoolingFanRecordPresent=prior;normalCoolingFanRecordInvalid=false;
  calibrationPersistencePending=normalCoolingFanPersistencePending=fanLimitPersistencePending=false;
  normalCoolingFanPersistenceFailed=false;fanRampedPercent=fanAppliedPercent=0.F;
  controller=StandaloneController(controllerConfig());controller.boot(0U,{25.F,true,0.F,false,0U});
  if(prior)CHECK(persistNormalCoolingFanLocked(confirmedNormalCoolingFan));
  const auto oldBytes=preferences.bytes;
  CHECK(queueNormalCoolingFanPersistence(4000U,prior?1U:0U));
  CHECK(requests.front().previousNormalCoolingFanPresent==prior);
  CHECK(!fanMutationAllowed());CHECK(fanMutationAllowed(true));
  runWorker();CHECK(results.front().success);
  sensorValid=!rejectApply;processCalibrationPersistenceResults();sensorValid=true;
  if(rejectApply){
   CHECK(requests.size()==1U&&requests.front().normalCoolingFanRollback);
   runWorker();processCalibrationPersistenceResults();
   CHECK(preferences.bytes==oldBytes);
   CHECK(normalCoolingFanRecordPresent==prior&&!normalCoolingFanRecordInvalid);
   CHECK(normalCoolingFanPersistenceFailed);
   CHECK(confirmedNormalCoolingFan.centipercent==(prior?3000U:0U));
  }else{
   CHECK(requests.empty()&&confirmedNormalCoolingFan.centipercent==4000U);
   CHECK(normalCoolingFanRecordPresent&&!normalCoolingFanPersistenceFailed);
  }
  CHECK(!calibrationPersistencePending&&!normalCoolingFanPersistencePending);
 }
 normalCoolingFanRecordInvalid=true;CHECK(!queueNormalCoolingFanPersistence(4000U,confirmedNormalCoolingFan.revision));normalCoolingFanRecordInvalid=false;
}
void testOutputs(){
 for(const auto mode:{FanControlMode::PwmOpenLoop,FanControlMode::EscServoPwmOpenLoop}){
  fanControlMode=mode;
  for(const auto cap:{500U,3333U,6000U,9999U,10000U}){
   confirmedFanLimit={static_cast<std::uint16_t>(cap),1U};fanRampedPercent=100.F;
   for(unsigned i=0;i<100;++i){
    updateFan(i<50?200.F:0.F,1U);
    CHECK(fanAppliedPercent<=fanLimitPercent(confirmedFanLimit));
    if(mode==FanControlMode::PwmOpenLoop)CHECK(lastPwm*10000ULL<=cap*255ULL);
    else CHECK(lastEsc*20000ULL*10000U<=(1000ULL*10000U+1000ULL*cap)*((1U<<kEscPwmResolutionBits)-1U));
   }
   fanRampedPercent=0.F;for(unsigned i=0;i<100;++i)updateFan(30.F,1U);
   CHECK(fanAppliedPercent>0.F); // fractional slew cannot be discarded each tick
   confirmedFanLimit={};updateFan(100.F,1U);CHECK(fanAppliedPercent==0.F);
   CHECK(fanRampedPercent==0.F);
  }
 }
}
void testAdmission(){
 controller.boot(0U,{25.F,true,0.F,false,0U});fanAppliedPercent=fanRampedPercent=0.F;
 confirmedFanLimit={6000U,1U};CHECK(fanMutationAllowed());
 CHECK(!queueFanLimitPersistence(6000U,0U));CHECK(!queueFanLimitPersistence(499U,1U));
 bool* blockers[]={&fanPreviewActive,&activeRunContextValid,&profileCalibrationSessionActive,&profileCalibrationStartPending,
  &runStartPersistencePending,&runClearPersistencePending,&interruptedRecoveryPersistencePending,
  &calibrationPersistencePending,&temperatureWritePending,&pairingPersistencePending,&wifiPersistencePending,&wifiCandidatePending,
  &wifiCandidateStartPending,&wifiScanPending,&mqttPersistencePending,&recoveryApStartPending,&recoveryApStopPending,
  &recoveryCandidateStartPending,&recoveryWifiTransitionPending,&otaActive,&otaRebootPending,&calibrationActive,&recipeBusy,&escActive};
 for(auto* flag:blockers){*flag=true;CHECK(!fanMutationAllowed());*flag=false;}
 rawTemperatureC=60.F;CHECK(!fanMutationAllowed());rawTemperatureC=25.F;
 sensorValid=false;CHECK(!fanMutationAllowed());sensorValid=true;
 fanRampedPercent=0.01F;CHECK(!fanMutationAllowed());fanRampedPercent=0.F;
 storedCalibration.fan.minimumFanPercent=70.F;CHECK(!queueFanLimitPersistence(6000U,1U));storedCalibration.fan.minimumFanPercent=5.F;
 queueAdmit=false;CHECK(!queueFanLimitPersistence(5000U,1U));CHECK(!fanLimitPersistencePending);queueAdmit=true;
 CHECK(queueFanLimitPersistence(5000U,1U));CHECK(fanLimitPersistencePending&&calibrationPersistencePending);
 CHECK(confirmedFanLimit.centipercent==6000U);CHECK(requests.size()==1U);
 CHECK(!queueFanLimitPersistence(7000U,1U));
 runWorker();CHECK(results.size()==1U);CHECK(results.back().success&&results.back().storageValid);
 CHECK(confirmedFanLimit.centipercent==6000U); // worker does not activate controller state
 CHECK(unrelatedWrites==0U);results.clear();
 calibrationPersistencePending=fanLimitPersistencePending=false;
 confirmedFanLimit.revision=0xFFFFFFFFU;CHECK(!queueFanLimitPersistence(6000U,0xFFFFFFFFU));
}
void testStorage(){
 const FanLimit old{6000U,10U},next{5000U,11U};
 auto request=[&](){CalibrationPersistenceRequest r{};r.fanLimitOnly=true;r.fanLimit=next;r.previousFanLimit=old;requests.push_back(r);};
 CHECK(persistFanLimitLocked(old));const auto oldBytes=preferences.bytes;
 preferences.failedWrites=1U;request();runWorker();CHECK(!results.back().success&&results.back().storageValid);CHECK(preferences.bytes==oldBytes);results.clear();
 preferences.failedWrites=2U;request();runWorker();CHECK(!results.back().success&&!results.back().storageValid);results.clear();
 CHECK(persistFanLimitLocked(old));preferences.corruptRead=true;CHECK(!persistFanLimitLocked(next));preferences.corruptRead=false;
 preferences.shortRead=true;CHECK(!persistFanLimitLocked(next));preferences.shortRead=false;
 locked=false;request();runWorker();CHECK(!results.back().success&&!results.back().storageValid);results.clear();locked=true;
 CHECK(persistFanLimitLocked({}));CHECK(preferences.bytes.empty());
 CHECK(persistFanLimitLocked(old));preferences.failRemove=true;CHECK(!persistFanLimitLocked({}));preferences.failRemove=false;
 CalibrationPersistenceRequest rollback{};rollback.fanLimitOnly=true;rollback.fanLimitRollback=true;rollback.fanLimit=old;rollback.previousFanLimit=old;
 requests.push_back(rollback);runWorker();CHECK(results.back().success&&results.back().fanLimitRollback);CHECK(preferences.bytes==oldBytes);
 CHECK(unrelatedWrites==0U&&deliveryFailures==0U);
}
void testLockFailureOwner(){
 const FanLimit old{6000U,10U},next{5000U,11U};
 for(bool rollback:{false,true}){
  results.clear();requests.clear();locked=true;queueAdmit=true;sensorValid=true;
  controller=StandaloneController(controllerConfig());controller.boot(0U,{25.F,true,0.F,false,0U});
  confirmedFanLimit=old;fanRampedPercent=fanAppliedPercent=0.F;
  calibrationPersistencePending=fanLimitPersistencePending=false;fanLimitPersistenceFailed=false;
  CHECK(persistFanLimitLocked(old));CHECK(queueFanLimitPersistence(next.centipercent,old.revision));
  if(rollback){
   runWorker();CHECK(results.front().success);sensorValid=false;
   processCalibrationPersistenceResults(); // verified candidate cannot be applied; queues real rollback
   CHECK(requests.size()==1U&&requests.front().fanLimitRollback);
   CHECK(fanLimitPersistencePending);sensorValid=true;
  }
  locked=false;runWorker();CHECK(results.size()==1U);
  CHECK(!results.front().success&&!results.front().storageValid);
  CHECK(results.front().fanLimitRollback==rollback);
  // An adverse pre-existing pin state must be disabled immediately by the owner.
  lastHeater=1;lastPwm=120;lastEsc=200;fanRampedPercent=fanAppliedPercent=40.F;
  processCalibrationPersistenceResults();
  CHECK(results.empty()&&!calibrationPersistencePending&&!fanLimitPersistencePending);
  CHECK(fanLimitPersistenceFailed&&!validFanLimit(confirmedFanLimit));
  CHECK(!controller.fanLimitConfigured());
  CHECK(controller.snapshot().fault==FaultCode::AdapterFailure);
  CHECK(fanAppliedPercent==0.F&&fanRampedPercent==0.F);
  CHECK(lastHeater==0&&lastPwm==0&&lastEsc==0);
  locked=true;
 }
 CHECK(publications>=2U);
}
void testLostWorkerResult(){
 const FanLimit old{6000U,1U};
 results.clear();requests.clear();locked=true;queueAdmit=resultQueueAdmit=true;sensorValid=true;
 controller=StandaloneController(controllerConfig());controller.boot(0U,{25.F,true,0.F,false,0U});
 confirmedFanLimit=old;fanRampedPercent=fanAppliedPercent=0.F;
 calibrationPersistencePending=fanLimitPersistencePending=false;fanLimitPersistenceFailed=false;
 // Failure of unrelated calibration work must not erase a confirmed machine limit.
 const auto unchangedPublications=publications;
 invalidateFanLimitAfterWorkerFailure();
 CHECK(confirmedFanLimit.centipercent==6000U&&controller.fanLimitConfigured());
 CHECK(!fanLimitPersistenceFailed&&publications==unchangedPublications);
 CHECK(persistFanLimitLocked(old));
 CHECK(queueFanLimitPersistence(5000U,old.revision));
 const auto failedDeliveriesBefore=deliveryFailures;
 resultQueueAdmit=false;runWorker();resultQueueAdmit=true;
 CHECK(requests.empty()&&results.empty()&&deliveryFailures==failedDeliveriesBefore+1U);
 FanLimitRecord expected{};CHECK(encodeFanLimitRecord({5000U,2U},expected));
 CHECK(preferences.bytes==std::vector<std::uint8_t>(expected.begin(),expected.end()));
 CHECK(confirmedFanLimit.centipercent==6000U&&fanLimitPersistencePending);
 lastHeater=1;lastPwm=120;lastEsc=200;fanRampedPercent=fanAppliedPercent=40.F;
 const auto publicationsBefore=publications;
 invalidateFanLimitAfterWorkerFailure();
 CHECK(!fanLimitPersistencePending&&fanLimitPersistenceFailed);
 CHECK(!validFanLimit(confirmedFanLimit)&&configuredFanCeilingPercent()==0.F);
 CHECK(!controller.fanLimitConfigured());
 CHECK(controller.snapshot().fanDemandPercent==0.F&&!controller.snapshot().heaterOn);
 CHECK(lastHeater==0&&lastPwm==0&&lastEsc==0);
 CHECK(fanAppliedPercent==0.F&&fanRampedPercent==0.F);
 CHECK(publications==publicationsBefore+1U);
 updateFan(100.F,1000U);CHECK(fanAppliedPercent==0.F);
}
void testOtaBootSelfTest(){
 sensorValid=stationConnected=listenerReady=true;storageStatus={};
 for(const auto mode:{FanControlMode::PwmOpenLoop,FanControlMode::EscServoPwmOpenLoop}){
  fanControlMode=mode;
  for(const FanLimit limit:{FanLimit{},FanLimit{6000U,0U},FanLimit{500U,1U},FanLimit{3333U,1U},FanLimit{6000U,1U},FanLimit{10000U,1U}}){
   confirmedFanLimit=limit;
   auto config=controllerConfig();config.absoluteFanLimitPercent=fanLimitPercent(limit);
   controller=StandaloneController(config);controller.boot(0U,{25.F,true,0.F,false,0U});
   fanRampedPercent=fanAppliedPercent=0.F;
   updateFan(100.F,1'000'000U); // execute actual final-output gate and quantization
   const float applied=fanAppliedPercent,ceiling=configuredFanCeilingPercent();
   CHECK(applied>=0.F&&applied<=ceiling);
   CHECK(otaBootSelfTestHealthy(1U)); // first migration must accept safe zero
   CHECK(controller.fanLimitConfigured()==validFanLimit(limit));
   CHECK(!controller.snapshot().heaterOn&&controller.snapshot().heaterDemandPercent==0.F);
   fanAppliedPercent=ceiling+0.01F;CHECK(!otaBootSelfTestHealthy(1U));
   fanAppliedPercent=std::max(0.F,ceiling-1.F)-0.01F;CHECK(!otaBootSelfTestHealthy(1U));
   fanAppliedPercent=NAN;CHECK(!otaBootSelfTestHealthy(1U));fanAppliedPercent=applied;
   for(bool* flag:{&storageStatus.mounted,&storageStatus.writeHealthy,&storageStatus.recoveryOk,&sensorValid,&stationConnected,&listenerReady}){
    *flag=false;CHECK(!otaBootSelfTestHealthy(1U));*flag=true;
   }
   for(bool* flag:{&storageStatus.criticalPending,&storageStatus.active}){
    *flag=true;CHECK(!otaBootSelfTestHealthy(1U));*flag=false;
   }
   otaBootTaskHandle=nullptr;CHECK(!otaBootSelfTestHealthy(1U));otaBootTaskHandle=reinterpret_cast<void*>(4);
   controller.emergencyFault(FaultCode::AdapterFailure);CHECK(!otaBootSelfTestHealthy(1U));
   controller=StandaloneController(config);controller.boot(0U,{90.F,true,0.F,false,0U});
   CHECK(!otaBootSelfTestHealthy(1U)); // hot recovery is not an idle boot pass
  }
 }
}
int main(){testNormalCoolingTransactions();testOutputs();testAdmission();testStorage();testLockFailureOwner();testLostWorkerResult();testOtaBootSelfTest();std::cout<<"adapter runtime: "<<checks<<" checks, "<<failures<<" failures\n";return failures?1:0;}
'''
        cpp = prefix + constants + '\n' + structure(source,'CalibrationPersistenceRequest') + '\n' + structure(source,'CalibrationPersistenceResult') + queue + '\n'.join(functions) + worker + consumer + tests
        with tempfile.TemporaryDirectory(prefix='coffeeroast-fan-adapter-') as temporary:
            path = Path(temporary)
            (path/'test.cpp').write_text(cpp)
            build = subprocess.run(['g++','-std=c++17','-Wall','-Wextra','-fsanitize=address,undefined','-fno-omit-frame-pointer',
                '-I'+str(ROOT/'src'),str(ROOT/'src/core.cpp'),str(ROOT/'src/fan_limit.cpp'),str(path/'test.cpp'),'-o',str(path/'test')],capture_output=True,text=True)
            self.assertEqual(build.returncode,0,build.stdout+build.stderr)
            result = subprocess.run([str(path/'test')],capture_output=True,text=True)
            print(result.stdout.strip())
            self.assertEqual(result.returncode,0,result.stdout+result.stderr)

    def test_routes_share_deadline_bound_main_loop_and_replay(self):
        api = API.read_text(); source=SKETCH.read_text()
        self.assertIn('invalidateFanLimitAfterWorkerFailure();',function(source,'bool processWorkerDeliveryFailures('))
        self.assertIn('sendCalibrationAction(CalibrationApiAction::FanLimitSave)',function(api,'void LocalNetworkApi::handleFanLimit('))
        self.assertNotIn('ReadHandler',function(api,'void LocalNetworkApi::sendFanLimit('))
        handler=function(api,'void LocalNetworkApi::sendCalibrationAction(')
        self.assertLess(handler.index('entry.fanPayload == fanPayload'),handler.index('readLeaseToken'))
        self.assertIn('cacheEntry.fanPayload = fanPayload',handler)
        self.assertIn('FAN_SAVE_MUST_NOT_INCLUDE_PID_OR_SENSOR_SETTINGS',handler)
        owner=function(source,'void processCalibrationRequests(')
        self.assertLess(owner.index('expired'),owner.index('queueFanLimitPersistence('))
        self.assertLess(owner.index('validateQueuedControl'),owner.index('queueFanLimitPersistence('))
        self.assertIn('CalibrationPersistenceRecord record = storedCalibration',owner)
        self.assertIn('record.fan = incoming',owner)
        self.assertIn('expectedPidVersion != calibrationPersistentState.version',owner)
        self.assertNotIn('putBytes',owner)
        self.assertIn('X-Normal-Cooling-Fan-Centipercent', api)
        self.assertIn('X-Normal-Cooling-Fan-Revision', api)
        self.assertIn('X-Normal-Cooling-Fan-Confirm', api)
        normal_route = function(api, 'void LocalNetworkApi::handleNormalCoolingFan(')
        self.assertIn('NormalCoolingFanSave', normal_route)
        self.assertIn('normalCoolingFanOnly', source)
        self.assertIn('previousNormalCoolingFanPresent', source)
        self.assertIn('restoreNormalCoolingFanPreferenceLocked', source)
        self.assertNotIn('reconstructControllerForBoot();\n      publishFanState();', function(source, 'void processCalibrationPersistenceResults('))
        self.assertIn('recordInvalid', api)

        results=function(source,'void processCalibrationPersistenceResults(')
        self.assertIn('fanMutationAllowed(true)',results)
        self.assertIn('rollback.fanLimitRollback = true',results)
        self.assertIn('controller.invalidateAbsoluteFanLimit()',results)
        self.assertNotIn('putBytes',results)

    def test_heater_pulse_production_adapter_contract(self):
        """Regression checks against the shipped adapter, not a parallel model."""
        source = SKETCH.read_text(); api = API.read_text()
        owner = function(source, 'void processCalibrationRequests(')
        output_owner = function(source, 'bool calibrationOwnsOutputs(')
        handler = function(api, 'void LocalNetworkApi::sendCalibrationAction(')
        self.assertIn('calibrationRunner.requiresCooling()', output_owner)
        self.assertIn('!calibrationRunner.requiresCooling()', owner)
        self.assertIn('!calibrationPersistencePending', owner)
        self.assertIn('legacyCalibrationReportProtected', owner)
        self.assertIn('isCalibrationPersistenceEligible(request.confirmations.mode)', owner)
        self.assertIn('fanPercent == 100U && heaterPercent == 5U && bounded && durationSeconds == 5U', handler)
        self.assertIn('fanPercent * 100U <= maximumFanCentipercent', handler)
        self.assertIn('INVALID_HEATER_PULSE_HEADERS', handler)
        self.assertIn('confirmations.mode = coffeeroast::CalibrationMode::ThermalStep', handler)
        self.assertIn('heaterPercent != 30U || durationSeconds != 45U', handler)

    def test_boot_and_direct_writers(self):
        source=SKETCH.read_text()
        setup=function(source,'void setup(')
        self.assertLess(setup.index('restoreFanLimit()'),setup.index('controller.boot('))
        self.assertLess(setup.index('restoreFanLimit()'),setup.index('reconstructControllerForBoot()'))
        self.assertLess(setup.index('reconstructControllerForBoot()'),setup.index('controller.boot('))
        self.assertNotIn('controller = coffeeroast::StandaloneController',setup)
        self.assertIn('__attribute__((noinline)) void reconstructControllerForBoot()',source)
        self.assertIn('controller = coffeeroast::StandaloneController(controllerConfig());',function(source,'void reconstructControllerForBoot('))
        self.assertIn('config.absoluteFanLimitPercent = coffeeroast::fanLimitPercent(confirmedFanLimit)',function(source,'coffeeroast::ControllerConfig controllerConfig('))
        self.assertIn('return false;',function(source,'bool escIdentificationAllowed('))
        self.assertNotIn('digitalWrite',function(source,'coffeeroast::EscProbeResult runEscArmBootloaderProbe('))
        self.assertNotIn('digitalWrite',function(source,'void escDebugTaskEntry('))
        self.assertNotIn('digitalWrite(kEscSignalPin, HIGH)',source)
        self.assertIn('controller.fanLimitConfigured()',function(source,'void applyOutput('))
        self.assertIn('controller.fanLimitConfigured()',function(source,'void applyCalibrationOutput('))
        self.assertIn('fanRampedPercent',function(source,'bool configureFanOutputMode('))


if __name__ == '__main__':
    unittest.main(verbosity=2)
