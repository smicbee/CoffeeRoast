#!/usr/bin/env python3
"""Run the production sensor/output/API path with recording I/O, never hardware.

The initial version reproduced Core234's false-zero heat/frozen-temperature
failure before implementation; its RED evidence is in the diagnostic ticket.
"""
from pathlib import Path
import json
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


class OutputTelemetryTests(unittest.TestCase):
    def test_production_diagnostic_output_and_publishers(self):
        sketch, api = SKETCH.read_text(), API.read_text()
        constants = '\n'.join(re.findall(
            r'^constexpr (?:float|std::uint\w+) k(?:PwmFanRampPercentPerSecond|EscFanRampPercentPerSecond|EscPwmFrequencyHz|EscPwmResolutionBits|EscMinimumPulseUs|EscMaximumPulseUs) = .*;', sketch, re.M))
        functions = ['float clampPercent(', 'coffeeroast::SensorFrame sensors(',
                     'bool currentSensorOk(', 'float configuredFanCeilingPercent(']
        functions += ['void writeHeaterOutput(', 'coffeeroast::OutputSnapshot liveOutputSnapshot(']
        functions += ['void writeEscPercent(', 'void updateFan(', 'void forceSafePins(',
                      'void applyOutput(', 'void applyCalibrationOutput(']
        bodies = '\n'.join(function(sketch, name) for name in functions)
        method = function(api, 'void LocalNetworkApi::updateSnapshot(')
        declaration = method[:method.index('{')].replace('LocalNetworkApi::', '') + ';'
        json_start = api.index('template <std::size_t Capacity>\nclass FixedJsonBufferT')
        json_end = api.index('int permille(', json_start)
        json_builder = api[json_start:json_end]
        mqtt_text = (ROOT / 'examples/CoffeeRoastStandalone/MqttBridge.h').read_text()
        mqtt_start = mqtt_text.index('struct MqttTelemetry {')
        mqtt_type = mqtt_text[mqtt_start:mqtt_text.index('\n};', mqtt_start) + 3]
        prefix = r'''
#include "coffeeroast/core.hpp"
#include "coffeeroast/runtime_snapshot.hpp"
#include "coffeeroast/calibration.hpp"
#include "coffeeroast/fan_limit.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <iostream>
#include <limits>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <sstream>
#include <iomanip>
using namespace coffeeroast;
unsigned checks=0, failures=0;
#define CHECK(x) do {++checks;if(!(x)){std::cerr<<__LINE__<<": " #x "\n";++failures;}} while(false)
constexpr int MALLOC_CAP_SPIRAM=1,MALLOC_CAP_8BIT=2;
void* heap_caps_malloc(std::size_t n,int){return std::malloc(n);}
void heap_caps_free(void* p){std::free(p);}
JSON_BUILDER
#define portENTER_CRITICAL(x) do {} while(false)
#define portEXIT_CRITICAL(x) do {} while(false)
constexpr int LOW=0, HIGH=1, kHeaterPin=3, kPwmFanPin=2, kEscSignalPin=1;
bool kOpenLoopHeatingAllowed=true, escActive=false, escPwmAttached=false;
bool escDebugIsActive(){return escActive;}
int heaterPin=0;
void digitalWrite(int pin,int value){if(pin==kHeaterPin)heaterPin=value;}
void analogWrite(int,unsigned){}
void ledcWrite(int,unsigned){}
std::uint32_t now=10000,lastTemperatureMs=10000;
std::uint32_t millis(){return now;}
float temperatureC=25.F,rawTemperatureC=25.F,fanAppliedPercent=0.F,fanRampedPercent=0.F;
float fanOutputDemandPercent=0.F,heaterOutputDemandPercent=0.F;
bool heaterOutputOn=false;
const char* heaterOutputOwner="protection";
FanControlMode fanControlMode=FanControlMode::PwmOpenLoop;
FanLimit confirmedFanLimit{10000U,1U};
ControllerConfig controllerConfig(){ControllerConfig c{};c.absoluteFanLimitPercent=100.F;return c;}
StandaloneController controller(controllerConfig());
CalibrationRunner calibrationRunner;
HeaterWindow calibrationHeaterWindow;
struct {struct {float minimumFanPercent=5.F;} fan;} storedCalibration;
int permille(float v){return static_cast<int>(std::lround(v*10.F));}
struct LocalNetworkApi {
 struct Snapshot {
  OutputSnapshot output{};
  const char* outputOwner="protection";
  float fanAppliedPercent=0.F;
  bool hasRecipe=false;
  std::uint32_t recipeRevision=0,recipeDurationMs=0;
  std::size_t recipePointCount=0;
  std::array<char,40> activeRecipeId{};
  PairingClientRegistry pairingClients{};
  std::uint64_t activeRunId=0;
  struct {bool configured=true;} fanLimit;
  float fanRequestedPercent=100.F,fanEffectivePercent=0.F,fanRecipeFactor=1.F;
  const char* fanSource="diagnostic";
  unsigned activeBatchMassG=100;float activeBatchFanPercent=100.F;
 } snapshot_;
 struct Storage {
  bool active=false,writeHealthy=true,criticalPending=false;unsigned droppedSamples=0;
  const Storage& status()const{return *this;}
 } roastLogStore_;
 const Snapshot& snapshotCopyForHttp(){return snapshot_;}
 const char* label="STATE";
 void sendJson(int code,const char* json){CHECK(code==200);std::cout<<label<<" "<<json<<"\n";}
 void sendState();
 void sendLiveTelemetry();
 void updateMqttStatus(int,bool,bool,bool){}
 struct Socket {
  bool sendTXT(std::uint8_t,char* p,std::size_t n){std::cout<<"WS "<<std::string(p,n)<<"\n";return true;}
  void disconnect(std::uint8_t){}
 } webSocketServer_;
 std::array<bool,2> webSocketClients_{{true,false}};
 bool telemetrySamplingStarted_=false,latestTelemetryPending_=false;
 std::uint32_t lastTelemetrySampleMs_=0;
 TelemetryHistory telemetryHistory_;
 TelemetrySample latestTelemetry_;
 void sampleTelemetry(std::uint32_t);
 DECLARATION
};
LocalNetworkApi networkApi;
constexpr int WL_CONNECTED=1;
struct {int status(){return WL_CONNECTED;}int RSSI(){return -42;}
 std::string SSID(){return "test";}
 struct IP {std::string toString(){return "127.0.0.1";}};
 IP localIP(){return {};}
} WiFi;
struct SerialSink {
 std::ostringstream text;
 template<class T> void print(T v){text<<v;}
 void print(float v,int precision){text<<std::fixed<<std::setprecision(precision)<<v;}
 void println(const char* v){text<<v;std::cout<<"USB "<<text.str()<<"\n";text.str("");}
} serialOutput;
void appendWifiStatusFields(){}
bool recipeLoaded=false,otaActive=false;
std::array<char,65> runtimeBootId{{'t','e','s','t'}};
std::array<char,25> activeRecipeId{};
Recipe activeRecipe;
RuntimeSnapshotStore runtimeSnapshotStore;
MQTT_TYPE
struct MqttBridge {MqttTelemetry latest{},telemetry_{};
 std::array<char,96> stateTopic_{};
 bool enabled(){return true;}bool connected(){return true;}
 void update(const MqttTelemetry& t){latest=telemetry_=t;}
 void publishTelemetry();
 bool enqueue(const char*,const char* json,bool){std::cout<<"MQTT "<<json<<"\n";return true;}
} mqttBridge;
bool activeRunContextValid=true,runFinishQueued=false,pendingSafetyEvent=false;
bool controlEndPending=false,interruptedRunRecovery=false,activeRunClearPending=false;
bool runClearPersistencePending=false;
RoastLogEndReason pendingRunEndReason=RoastLogEndReason::None,pendingControlEndReason=RoastLogEndReason::None;
std::uint32_t lastRoastLogSampleMs=0;
constexpr std::uint32_t kRoastLogSamplePeriodMs=1000U;
bool finishLoggedRun(std::uint32_t,RoastLogEndReason,bool){return true;}
bool enqueueControlEndForActiveRun(std::uint32_t,RoastLogEndReason){return true;}
bool requestActiveRunClear(){return true;}
struct {OutputSnapshot last{};
 bool enqueueSample(std::uint32_t,const OutputSnapshot& s,float,bool){last=s;return true;}
 struct Status{bool active=true,criticalPending=false,recoveryFinalized=false;};
 Status status(){return {};}
} roastLogStore;
std::uint32_t lastMqttTelemetryMs=0,mqttTelemetrySequence=0;
int mqttConfig=0;bool mqttPersistencePending=false;
'''.replace('DECLARATION', declaration).replace('JSON_BUILDER', json_builder).replace('MQTT_TYPE', mqtt_type)
        publish_call = ('api.updateSnapshot(controller, liveOutputSnapshot(now), heaterOutputOwner, '
                        'fanAppliedPercent, clients, "recipe");')
        tests = r'''
int main(){
 controller.boot(now,sensors(now));
 CHECK(runtimeSnapshotStore.resetBootId(runtimeBootId.data()));
 const auto parked=controller.snapshot();
 auto& api=networkApi;PairingClientRegistry clients;
 auto publish=[&](){PUBLISH;api.sampleTelemetry(now);};
 CalibrationControl heat{};heat.phase=CalibrationPhase::Heating;
 heat.heaterDemandPercent=5.F;heat.fanDemandPercent=100.F;
 bool sawOn=false,sawOff=false;
 // Actual HeaterWindow pulse-density modulation at 5%, not phase-derived ON.
 for(unsigned step=0;step<60;++step){
  now+=50;lastTemperatureMs=now;temperatureC=30.F+step*0.125F;rawTemperatureC=temperatureC;
  applyCalibrationOutput(heat,now,step==0?60000U:50U);publish();
  CHECK(api.snapshot_.output.temperatureC==temperatureC);
  CHECK(api.snapshot_.output.heaterDemandPercent==5.F);
  CHECK(api.snapshot_.output.heaterOn==(heaterPin==HIGH));
  CHECK(api.snapshot_.output.fanDemandPercent==100.F);
  CHECK(api.snapshot_.output.state==parked.state);
  {
   api.sendState();printStatus();updateMqttTelemetry(now);publishRuntimeSnapshot(now);
   mqttBridge.publishTelemetry();
   RuntimeSnapshot runtime{};CHECK(runtimeSnapshotStore.read(runtime));
   CHECK(runtime.temperatureC==temperatureC);CHECK(runtime.heaterDemandPercent==5.F);
   CHECK(runtime.heaterOn==(heaterPin==HIGH));
   CHECK(mqttBridge.latest.heaterPermille==50U);
   api.sendLiveTelemetry();
  }
  if(heaterPin)sawOn=true;else sawOff=true;
 }
 CHECK(sawOn&&sawOff);
 CHECK(api.latestTelemetry_.heaterPermille==50U);
 CHECK(api.latestTelemetry_.fanDemandPermille==1000U);
 CHECK(api.latestTelemetry_.temperatureC!=parked.temperatureC);
 CHECK(controller.snapshot().temperatureC==parked.temperatureC); // no extra control tick
 // A blocked gate is still an explicit request, never proof of physical power.
 kOpenLoopHeatingAllowed=false;now+=500;lastTemperatureMs=now;
 applyCalibrationOutput(heat,now,50);publish();
 CHECK(heaterPin==LOW);CHECK(!api.snapshot_.output.heaterOn);
 CHECK(api.snapshot_.output.heaterDemandPercent==5.F);
 kOpenLoopHeatingAllowed=true;
 fanRampedPercent=fanAppliedPercent=0.F;
 applyCalibrationOutput(heat,now,0);publish();
 CHECK(heaterPin==LOW);CHECK(!api.snapshot_.output.heaterOn);
 confirmedFanLimit={};controller.invalidateAbsoluteFanLimit();
 applyCalibrationOutput(heat,now,60000);publish();
 CHECK(heaterPin==LOW);CHECK(fanAppliedPercent==0.F);
 confirmedFanLimit={10000U,1U};controller=StandaloneController(controllerConfig());
 controller.boot(now,sensors(now));
 // Invalid/old data must not be exported as the controller's cached valid value.
 rawTemperatureC=NAN;now+=500;applyCalibrationOutput(heat,now,50);publish();
 CHECK(heaterPin==LOW);CHECK(std::isnan(api.snapshot_.output.temperatureC));
 CHECK(!api.latestTelemetry_.sensorOk);
 lastMqttTelemetryMs=now-1000U;updateMqttTelemetry(now);mqttBridge.publishTelemetry();
 api.label="INVALID";api.sendState();api.label="STATE";
 rawTemperatureC=temperatureC=42.F;lastTemperatureMs=now-1501U;
 applyCalibrationOutput(heat,now,50);publish();
 CHECK(heaterPin==LOW);CHECK(std::isnan(api.snapshot_.output.temperatureC));
 api.label="INVALID";api.sendState();api.label="STATE";
 // Freshness across millis rollover.
 now=40U;lastTemperatureMs=UINT32_MAX-100U;
 applyCalibrationOutput(heat,now,60000);publish();
 CHECK(api.snapshot_.output.temperatureC==42.F);
 // Cooling/abort output, fan-only, debug, and hard safe pins clear heat.
 for(auto phase:{CalibrationPhase::Cooling,CalibrationPhase::Aborted,CalibrationPhase::Failed}){
  heat.phase=phase;heat.heaterDemandPercent=0.F;
  applyCalibrationOutput(heat,now,50);publish();
  CHECK(!api.snapshot_.output.heaterOn);CHECK(api.snapshot_.output.heaterDemandPercent==0.F);
  CHECK(api.snapshot_.output.fanDemandPercent==100.F);
 }
 heat.phase=CalibrationPhase::Heating;heat.heaterDemandPercent=5.F;
 escActive=true;applyCalibrationOutput(heat,now,50);publish();
 CHECK(!api.snapshot_.output.heaterOn);CHECK(api.snapshot_.output.heaterDemandPercent==0.F);
 escActive=false;forceSafePins();publish();
 CHECK(heaterPin==LOW);CHECK(api.snapshot_.output.heaterDemandPercent==0.F);
 CHECK(api.snapshot_.output.fanDemandPercent==0.F);CHECK(fanAppliedPercent==0.F);
 api.label="SAFE";api.sendState();api.label="STATE";
 // Normal controller output still carries its request, with post-gate pin state.
 OutputSnapshot roast{};roast.state=RoastState::Roasting;
 roast.heaterDemandPercent=25.F;roast.heaterOn=true;roast.fanDemandPercent=60.F;
 applyOutput(roast,60000U);publish();
 CHECK(api.snapshot_.output.heaterDemandPercent==25.F);CHECK(api.snapshot_.output.heaterOn);
 roast.fault=FaultCode::AdapterFailure;applyOutput(roast,0);publish();
 CHECK(!api.snapshot_.output.heaterOn);CHECK(heaterPin==LOW);
 lastRoastLogSampleMs=now-kRoastLogSamplePeriodMs;
 processRoastLogging(now,RoastState::Roasting,roast);
 CHECK(roastLogStore.last.heaterDemandPercent==25.F);
 CHECK(!roastLogStore.last.heaterOn); // blocked GPIO must not become a true log flag
 // Real runner lifecycle, including independent deadline and terminal ownership.
 for(auto mode:{CalibrationMode::FanOnly,CalibrationMode::ThermalStep}){
  for(unsigned stopCase=0;stopCase<3;++stopCase){
   calibrationRunner=CalibrationRunner();
   CalibrationPreflight pre{true,true,true,true,true,true,25.F};
   CalibrationConfig config{};config.maximumFanPercent=100.F;
   CalibrationPlan plan{};plan.fanPercent=100.F;plan.heaterPercent=5.F;plan.heatingMs=30000U;
   now+=1000;lastTemperatureMs=now;rawTemperatureC=temperatureC=25.F;
   CHECK(calibrationRunner.start(now,pre,config,plan,mode)==CalibrationError::None);
   const auto start=now;
   bool heatingSeen=false;
   for(unsigned step=0;step<900;++step){
    now+=50;lastTemperatureMs=now;calibrationRunner.supervise(now);
    auto control=calibrationRunner.tick(now,temperatureC,true,fanAppliedPercent);
    applyCalibrationOutput(control,now,step==0?60000U:50U);publish();
    CHECK(api.snapshot_.output.heaterOn==(heaterPin==HIGH));
    CHECK(api.snapshot_.output.heaterDemandPercent==control.heaterDemandPercent);
    if(mode==CalibrationMode::FanOnly)CHECK(heaterPin==LOW);
    if(control.phase==CalibrationPhase::Heating){
     heatingSeen=true;
     if(stopCase==0){calibrationRunner.abort();break;}
     if(stopCase==1){now+=15001U;lastTemperatureMs=now;break;}
    }
    if(control.phase==CalibrationPhase::Cooling || !calibrationRunner.active())break;
   }
   CHECK(mode==CalibrationMode::FanOnly || heatingSeen);
   auto terminal=calibrationRunner.tick(now,temperatureC,true,fanAppliedPercent);
   applyCalibrationOutput(terminal,now,50);publish();
   CHECK(!api.snapshot_.output.heaterOn);CHECK(api.snapshot_.output.heaterDemandPercent==0.F);
   if(mode==CalibrationMode::ThermalStep && stopCase==1)
    CHECK(calibrationRunner.error()==CalibrationError::SupervisionLost);
   if(mode==CalibrationMode::ThermalStep && stopCase==2)
    CHECK(now-start<=45000U); // runner stopped heat on its own bounded deadline
  }
 }
 std::cout<<checks<<" checks, "<<failures<<" failures\n";
 return failures?1:0;
}
'''.replace('PUBLISH', publish_call)
        with tempfile.TemporaryDirectory(prefix='coffeeroast-output-telemetry-') as tmp:
            path = Path(tmp)
            extra = '\n'.join(function(api, name) for name in [
                'void LocalNetworkApi::sendState(', 'void LocalNetworkApi::sendLiveTelemetry('])
            extra += '\n'.join(function(sketch, name) for name in [
                'bool calibrationOwnsOutputs(', 'bool isActiveRunState(', 'void printStatus(',
                'void updateMqttTelemetry(', 'void publishRuntimeSnapshot(', 'void processRoastLogging('])
            mqtt_cpp = (ROOT / 'examples/CoffeeRoastStandalone/MqttBridge.cpp').read_text()
            extra += function(mqtt_cpp, 'void MqttBridge::publishTelemetry(')
            (path / 'test.cpp').write_text(prefix + constants + bodies + method +
                                          function(api, 'void LocalNetworkApi::sampleTelemetry(') + extra + tests)
            subprocess.run(['c++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
                            '-fsanitize=address,undefined', '-fno-omit-frame-pointer',
                            '-I' + str(ROOT / 'src'), str(path / 'test.cpp'),
                            *[str(ROOT / 'src' / f) for f in ['core.cpp', 'calibration.cpp', 'fan_limit.cpp', 'runtime_snapshot.cpp']],
                            '-o', str(path / 'test')], check=True, timeout=120)
            run = subprocess.run([str(path / 'test')], capture_output=True, text=True, timeout=15)
            self.assertEqual(run.returncode, 0, run.stderr + run.stdout[-1000:])
            rows = [line.split(' ', 1) for line in run.stdout.splitlines() if line.startswith(('STATE ', 'USB ', 'WS ', 'MQTT ', 'INVALID ', 'SAFE '))]
            for source, payload in rows:
                data = json.loads(payload, parse_constant=lambda v: self.fail('Invalid JSON constant: ' + v))
                if source == 'MQTT':
                    self.assertIsInstance(data['heaterOn'], bool)
                    self.assertLess(len(payload), 448)
                    if not data['sensorOk']:
                        self.assertIsNone(data['temperatureC'])
                        self.assertFalse(data['heaterOn'])
                        continue
                if source == 'INVALID':
                    self.assertIsNone(data['temperatureC'])
                    self.assertFalse(data['heaterOn'])
                    continue
                if source == 'SAFE':
                    self.assertEqual(data['heaterPermille'], 0)
                    self.assertFalse(data['heaterOn'])
                    self.assertEqual(data['fanDemandPermille'], 0)
                    self.assertEqual(data['outputOwner'], 'protection')
                    continue
                if source == 'WS':
                    data = data['sample']
                self.assertGreaterEqual(data['temperatureC'], 30.0)
                demand = data['heaterDemandPercent'] * 10 if source == 'USB' else data['heaterPermille']
                self.assertEqual(demand, 50)
                if source == 'STATE':
                    self.assertEqual(data['outputOwner'], 'diagnostic')
                    self.assertEqual(data['fanDemandPermille'], 1000)
                    self.assertLess(len(payload), 1024)  # ordinary state envelope, not a worst-case proof
            self.assertEqual(sum(source == 'MQTT' for source, _ in rows), 61)
            self.assertEqual(sum(source == 'STATE' for source, _ in rows), 60)
            self.assertEqual(sum(source == 'USB' for source, _ in rows), 60)
            self.assertGreater(sum(source == 'WS' for source, _ in rows), 0)
            print(run.stdout.splitlines()[-1])

    def test_all_heater_writes_and_publishers_are_bound_to_live_output(self):
        sketch, api = SKETCH.read_text(), API.read_text()
        # No unobserved heater writer, and no publication site can pass the parked output.
        writer = function(sketch, 'void writeHeaterOutput(')
        self.assertEqual(len(re.findall(r'digitalWrite\(kHeaterPin', sketch)), 1)
        self.assertIn('digitalWrite(kHeaterPin, on ? HIGH : LOW)', writer)
        for args in re.findall(r'networkApi\.updateSnapshot\((.*?);', sketch, re.S):
            self.assertIn('liveOutputSnapshot(millis()), heaterOutputOwner', args)
        for name in ['void printStatus(', 'void updateMqttTelemetry(', 'void publishRuntimeSnapshot(']:
            self.assertIn('liveOutputSnapshot(', function(sketch, name))
        self.assertNotIn('controller.snapshot()', function(api, 'void LocalNetworkApi::updateSnapshot('))
        snapshot = function(sketch, 'coffeeroast::OutputSnapshot liveOutputSnapshot(')
        self.assertNotIn('controller.tick(', snapshot)
        self.assertNotIn('calibrationRunner.phase(', snapshot)
        self.assertIn('currentSensorOk(nowMs)', snapshot)
        self.assertIn('liveOutputSnapshot(nowMs)', function(sketch, 'void processRoastLogging('))
        normal = sketch[sketch.index('recordProfileCalibrationSample(nowMs, output);'):]
        self.assertLess(normal.index('applyOutput(output, deltaMs);'), normal.index('processRoastLogging('))


if __name__ == '__main__':
    unittest.main(verbosity=2)
