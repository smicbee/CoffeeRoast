#!/usr/bin/env python3
"""Execute production NVS helpers/worker with a fault-injecting host adapter."""
from pathlib import Path
import subprocess
import tempfile
ROOT = Path(__file__).resolve().parents[1]
source = (ROOT/'examples/CoffeeRoastStandalone/CoffeeRoastStandalone.ino').read_text()
def function(signature):
    start=source.index(signature)
    opening=source.index('{',start)
    depth=1; pos=opening+1
    while depth:
        depth += (source[pos]=='{')-(source[pos]=='}'); pos+=1
    return source[start:pos]
helpers='\n'.join(function(s) for s in ['void restoreTemperatureCorrection()','bool persistTemperatureCorrectionLocked(unsigned factor)','bool restoreNormalCoolingFan()','bool persistNormalCoolingFanLocked(const coffeeroast::NormalCoolingFan& fan)','bool restoreNormalCoolingFanPreferenceLocked(const coffeeroast::NormalCoolingFan& fan,','void calibrationPersistenceTaskEntry(void*)','bool queueTemperatureCorrection(unsigned factor)'])
harness=r'''
#include "coffeeroast/temperature_correction.hpp"
#include "coffeeroast/fan_limit.hpp"
#include "coffeeroast/core.hpp"
#include <cassert>
#include <vector>
#include <algorithm>
#include <cstring>
#include <iostream>
#include <stdexcept>
using namespace coffeeroast;
constexpr const char* kTemperaturePreferenceKey="temperature";
constexpr const char* kNormalCoolingFanPreferenceKey="cool_fan";
struct FakePreferences {
 std::vector<unsigned char> bytes;
 int failWrites=0; bool corruptRead=false;
 bool isKey(const char*) {return !bytes.empty();}
 size_t getBytesLength(const char*) {return bytes.size();}
 size_t putBytes(const char*,const void* p,size_t n) {if(failWrites>0){--failWrites;return 0;} const auto* b=(const unsigned char*)p;bytes.assign(b,b+n);return n;}
 size_t getBytes(const char*,void* p,size_t n) {n=std::min(n,bytes.size());memcpy(p,bytes.data(),n);if(corruptRead&&n)((unsigned char*)p)[0]^=1;return n;}
 bool remove(const char*) {bytes.clear(); return true;}
} preferences;
unsigned temperatureFactorMilli=1000;
NormalCoolingFan confirmedNormalCoolingFan{};
bool normalCoolingFanRecordInvalid=false,normalCoolingFanRecordPresent=false;
bool temperatureConfigValid=true,temperatureCalibrationStale=false,recipeStorageReady=true,lockAvailable=true;
bool lockPreferences(){return lockAvailable;}
void unlockPreferences(){}
struct State{};
struct CalibrationPersistenceRequest {bool fanLimitOnly=false,normalCoolingFanOnly=false,normalCoolingFanRollback=false;NormalCoolingFan normalCoolingFan{},previousNormalCoolingFan{};bool previousNormalCoolingFanPresent=false;bool fanLimitRollback=false;FanLimit fanLimit{},previousFanLimit{};bool sensorOnly=true;unsigned temperatureFactorMilli=1100,previousTemperatureFactorMilli=1000;bool previousTemperatureValid=true;State candidate,rollback;};
struct CalibrationPersistenceResult {bool fanLimitOnly=false,normalCoolingFanOnly=false,normalCoolingFanRollback=false;NormalCoolingFan normalCoolingFan{},previousNormalCoolingFan{};bool previousNormalCoolingFanPresent=false;bool fanLimitRollback=false;FanLimit fanLimit{},previousFanLimit{};bool sensorOnly=false;unsigned temperatureFactorMilli=1000;State state;bool success=false,storageValid=false;};
CalibrationPersistenceRequest input;
CalibrationPersistenceResult output;
bool delivered=false, consumed=false;
void* calibrationPersistenceRequestQueue=(void*)1;void* calibrationPersistenceResultQueue=(void*)2;void* calibrationPersistenceTaskHandle=(void*)3;
constexpr int portMAX_DELAY=0,pdTRUE=1,kWorkerResultSendTimeoutMs=1,kCalibrationWorkerFailure=1;
int pdMS_TO_TICKS(int n){return n;}
int xQueueReceive(void*,CalibrationPersistenceRequest* p,int){if(consumed)throw std::runtime_error("stop");*p=input;consumed=true;return pdTRUE;}
int xQueueSend(void*,CalibrationPersistenceResult* p,int){output=*p;delivered=true;return pdTRUE;}
void latchWorkerDeliveryFailure(int){assert(false);}
bool persistCalibrationStateLocked(const State&){assert(false);return false;}
bool persistFanLimitLocked(const FanLimit&){assert(false);return false;}
int xQueueSend(void*,CalibrationPersistenceRequest* p,int){input=*p;return pdTRUE;}
struct Controller{OutputSnapshot value{};OutputSnapshot snapshot(){return value;}}controller;
struct Runner{bool running=false;bool active(){return running;}}calibrationRunner;
bool activeRunContextValid=false,calibrationPersistencePending=false,profileCalibrationSessionActive=false,profileCalibrationStartPending=false,wifiScanPending=false,wifiCandidatePending=false,mqttPersistencePending=false,otaActive=false,otaRebootPending=false,temperatureWritePending=false,temperatureWriteFailed=false;
bool configAllowed=true,sensorOk=true;
float rawTemperatureC=20,temperatureC=20,fanAppliedPercent=0;
bool controllerAllowsConfigWrite(){return configAllowed;}
bool currentSensorOk(unsigned){return sensorOk;}
unsigned millis(){return 0;}
ControllerConfig controllerConfig(){return {};}

'''
tests=r'''
void run(){delivered=false;consumed=false;try{calibrationPersistenceTaskEntry(nullptr);}catch(const std::runtime_error&){}assert(delivered);}
int main(){
 restoreTemperatureCorrection();assert(temperatureConfigValid&&temperatureFactorMilli==1000);
 assert(persistTemperatureCorrectionLocked(1100));restoreTemperatureCorrection();assert(temperatureConfigValid&&temperatureFactorMilli==1100&&temperatureCalibrationStale);
 assert(persistTemperatureCorrectionLocked(500));restoreTemperatureCorrection();assert(temperatureConfigValid&&temperatureFactorMilli==500);
 assert(persistTemperatureCorrectionLocked(1100));
 const auto good=preferences.bytes;
 preferences.bytes[4]=9;restoreTemperatureCorrection();assert(!temperatureConfigValid&&temperatureFactorMilli==1000);
 preferences.bytes=good;preferences.bytes.resize(8);restoreTemperatureCorrection();assert(!temperatureConfigValid);
 preferences.bytes=good;preferences.corruptRead=true;restoreTemperatureCorrection();assert(!temperatureConfigValid);preferences.corruptRead=false;
 assert(persistTemperatureCorrectionLocked(1000));
 input.temperatureFactorMilli=1200;run();assert(output.success&&output.storageValid&&output.sensorOnly);restoreTemperatureCorrection();assert(temperatureFactorMilli==1200);
 input.previousTemperatureFactorMilli=1200;input.temperatureFactorMilli=1300;preferences.failWrites=1;run();assert(!output.success&&output.storageValid);restoreTemperatureCorrection();assert(temperatureFactorMilli==1200);
 preferences.corruptRead=true;run();assert(!output.success&&!output.storageValid);preferences.corruptRead=false;
 preferences.failWrites=2;run();assert(!output.success&&!output.storageValid);
 lockAvailable=false;run();assert(output.sensorOnly&&!output.success&&!output.storageValid);lockAvailable=true;
 assert(persistTemperatureCorrectionLocked(1400));restoreTemperatureCorrection();assert(temperatureConfigValid&&temperatureFactorMilli==1400);
 // Execute the exact control-side queue gate, independently of browser gating.
 controller.value.state=RoastState::Ready;assert(queueTemperatureCorrection(1100));assert(temperatureWritePending&&calibrationPersistencePending);assert(!queueTemperatureCorrection(1200));calibrationPersistencePending=false;temperatureWritePending=false;
 for(bool* gate:{&activeRunContextValid,&calibrationPersistencePending,&profileCalibrationSessionActive,&profileCalibrationStartPending,&wifiScanPending,&wifiCandidatePending,&mqttPersistencePending,&otaActive,&otaRebootPending,&calibrationRunner.running}){*gate=true;assert(!queueTemperatureCorrection(1100));*gate=false;}
 for(auto state:{RoastState::Preheat,RoastState::Roasting,RoastState::Paused,RoastState::Cooling,RoastState::Interrupted,RoastState::Fault,RoastState::Completed}){controller.value.state=state;assert(!queueTemperatureCorrection(1100));}controller.value.state=RoastState::Ready;
 rawTemperatureC=61;assert(!queueTemperatureCorrection(1100));rawTemperatureC=20;temperatureC=61;assert(!queueTemperatureCorrection(1100));temperatureC=20;
 sensorOk=false;assert(!queueTemperatureCorrection(1100));sensorOk=true;fanAppliedPercent=1;assert(!queueTemperatureCorrection(1100));fanAppliedPercent=0;
 controller.value.heaterOn=true;assert(!queueTemperatureCorrection(1100));controller.value.heaterOn=false;
 assert(!queueTemperatureCorrection(499)&&!queueTemperatureCorrection(1501));
 // Exercise the production normal-cooling record helpers, including readback and rollback.
 preferences.bytes.clear();
 const NormalCoolingFan previous{6000U, 1U};
 const NormalCoolingFan candidate{7000U, 2U};
 assert(persistNormalCoolingFanLocked(previous));
 confirmedNormalCoolingFan = {};
 assert(restoreNormalCoolingFan());
 assert(confirmedNormalCoolingFan.centipercent == 6000U && confirmedNormalCoolingFan.revision == 1U);
 assert(persistNormalCoolingFanLocked(candidate));
 assert(restoreNormalCoolingFanPreferenceLocked(previous, true));
 assert(restoreNormalCoolingFan());
 assert(confirmedNormalCoolingFan.centipercent == 6000U && confirmedNormalCoolingFan.revision == 1U);
 preferences.corruptRead=true; assert(!restoreNormalCoolingFan()); preferences.corruptRead=false;
 preferences.bytes.clear();
 assert(restoreNormalCoolingFanPreferenceLocked(previous, false));
 assert(!preferences.isKey(kNormalCoolingFanPreferenceKey));
 std::cout<<"production NVS restore/write/readback/rollback/worker failures passed\\n";
}
'''
with tempfile.TemporaryDirectory() as directory:
    p=Path(directory); (p/'test.cpp').write_text(harness+helpers+tests)
    subprocess.run(['g++','-std=c++17','-Wall','-Wextra','-I'+str(ROOT/'src'),str(p/'test.cpp'),str(ROOT/'src/temperature_correction.cpp'),str(ROOT/'src/fan_limit.cpp'),'-o',str(p/'test')],check=True)
    subprocess.run([str(p/'test')],check=True)
# Boundary checks complement runtime worker tests; they are not hardware proof.
assert source.count('thermocouple.readCelsius()')==2
assert source.count('temperatureC = coffeeroast::correctTemperature(rawTemperatureC, temperatureFactorMilli);')==3
assert source.index('restoreTemperatureCorrection();',source.index('void setup()'))<source.index('controller.boot(',source.index('void setup()'))
queue=function('bool queueTemperatureCorrection(unsigned factor)')
for guard in ['controllerAllowsConfigWrite()', 'currentSensorOk(millis())','coolingCompleteC','calibrationRunner.active()','activeRunContextValid','calibrationPersistencePending','otaActive','fanAppliedPercent != 0.F','profileCalibrationStartPending']:
    assert guard in queue, guard
assert 'preferences.' not in queue
assert 'if (!temperatureConfigValid || temperatureWritePending) return false;' in function('bool beginLoggedRun(')
network=(ROOT/'examples/CoffeeRoastStandalone/LocalNetworkApi.cpp').read_text()
assert 'entry.temperatureFactorMilli == temperatureFactorMilli' in network
assert 'CalibrationApiAction::TemperatureSave' in network
assert 'authenticatedClientHeader(clientId)' in network
assert 'X-Temperature-Factor-Milli' in network
for f in ['src/coffeeroast/core.hpp','src/core.cpp','web/builtin-recipes.json']:
    text=(ROOT/f).read_text()
    assert 'temperatureFactor' not in text, f
print('sensor acquisition/config ownership/API-source boundaries passed')
