#include "coffeeroast/temperature_correction.hpp"
#include "coffeeroast/core.hpp"
#include <cassert>
#include <cmath>
#include <limits>
#include <iostream>
#include <cstring>
#include <vector>
using namespace coffeeroast;
int main() {
  for (float raw : {-20.F, -0.F, 0.F, 20.F, 100.F, 190.F, 450.F})
    assert(correctTemperature(raw, 1000) == raw);
  for (unsigned f=500; f<=1500; ++f) {
    assert(correctTemperature(20, f) == 20);
    assert(correctTemperature(10, f) < 20);
    assert(correctTemperature(100, f) < correctTemperature(190, f));
  }
  assert(std::abs(correctTemperature(100,1100)-108)<0.0001);
  assert(std::abs(correctTemperature(190,1100)-207)<0.0001);
  assert(std::isnan(correctTemperature(NAN,1000)));
  assert(std::isnan(correctTemperature(INFINITY,1000)));
  assert(std::isnan(correctTemperature(100,499)));
  assert(std::isnan(correctTemperature(100,1501)));
  assert(std::isnan(correctTemperature(std::numeric_limits<float>::max(),1500)));
  TemperatureCorrectionRecord bytes{};
  assert(encodeTemperatureCorrection(1100,bytes));
  unsigned factor=0;
  assert(decodeTemperatureCorrection(bytes.data(),bytes.size(),factor)&&factor==1100);
  assert(!decodeTemperatureCorrection(bytes.data(),bytes.size()-1,factor));
  for (unsigned i=0;i<bytes.size();++i) { auto corrupt=bytes;corrupt[i]^=1;assert(!decodeTemperatureCorrection(corrupt.data(),corrupt.size(),factor)); }
  assert(!encodeTemperatureCorrection(0,bytes));
  assert(!encodeTemperatureCorrection(1501,bytes));
  assert(parseTemperatureFactor("1.100",factor)&&factor==1100);
  assert(parseTemperatureFactor("1.5",factor)&&factor==1500);
  assert(parseTemperatureFactor("0.5", factor) && factor == 500);
  assert(parseTemperatureFactor("0.500", factor) && factor == 500);
  for (auto s : {"", "nan", "inf", "1,1", "1.1001", "1.1junk", "0", "0.499", "1.501", "-1", "2"}) assert(!parseTemperatureFactor(s,factor));
  // Raw range/freshness remain authoritative; correction adds protection.
  auto sensor=[](float raw,unsigned f=1000) {return SensorFrame{correctTemperature(raw,f),true,100.F,true,0U,raw,true};};
  for (auto sample : {sensor(NAN),sensor(INFINITY),sensor(-21),sensor(451)}) {
    StandaloneController c; c.boot(0,sample); assert(c.snapshot().fault==FaultCode::SensorInvalid && !c.snapshot().heaterOn);
  }
  {StandaloneController c;auto s=sensor(20);s.temperatureAgeMs=1501;c.boot(0,s);assert(c.snapshot().fault==FaultCode::SensorStale);}
  for (auto sample : {sensor(250),sensor(251),sensor(240,1100)}) {
    StandaloneController c;c.boot(0,sample);assert(c.snapshot().fault==FaultCode::OverTemperature && !c.snapshot().heaterOn);
  }
  {StandaloneController c;auto s=sensor(251);s.temperatureC=200;c.boot(0,s);assert(c.snapshot().fault==FaultCode::OverTemperature);}
  {StandaloneController c;c.boot(0,sensor(59,1100));assert(c.snapshot().state==RoastState::Cooling);c.tick(10000,sensor(55,1100));assert(c.snapshot().state==RoastState::Cooling);c.tick(20001,sensor(55,1100));assert(c.snapshot().state==RoastState::Completed);}
  Recipe recipe{};recipe.revision=1;std::strcpy(recipe.name.data(),"unchanged");recipe.pointCount=2;
  recipe.points[0]={0,100.F,100.F};recipe.points[1]={60000,150.F,100.F};recipe.pid.kp=1.F;recipe.pid.ki=0;recipe.pid.kd=0;
  std::array<std::uint8_t,kRecipeRecordCapacity> before{},after{};std::size_t n=0,m=0;
  assert(encodeRecipeRecord(recipe,before,n));
  float demands[2]{};
  for (unsigned index=0;index<2;++index) {
    ControllerConfig config{};config.absoluteFanLimitPercent=100.F;config.allowOpenLoopHeating=true;config.thermalControl.feedForwardEnabled=false;
    StandaloneController c(config);unsigned f=index?1100:1000;
    c.boot(0,sensor(20,f));assert(c.loadRecipe(recipe)==RecipeError::None);assert(c.start(1));
    c.tick(100,sensor(80,f));c.tick(700,sensor(80,f));auto output=c.tick(800,sensor(80,f));
    assert(output.temperatureC==correctTemperature(80,f));demands[index]=output.heaterDemandPercent;
    assert(c.stop(900));assert(!c.snapshot().heaterOn && c.snapshot().heaterDemandPercent==0);
    assert(encodeRecipeRecord(recipe,after,m));assert(n==m && before==after);
  }
  assert(demands[0]>demands[1]);
  // Both envelopes retain exact temperatures, not a factor or a display filter.
  RoastLogFrame start{};start.runId=1;start.recipeRevision=1;start.state=RoastState::Preheat;start.sensorOk=true;
  std::strcpy(start.firmwareVersion.data(),"test224");std::strcpy(start.recipeId.data(),"unchanged");
  start.temperatureMilliC=207000;
  std::array<std::uint8_t,kRoastLogFrameSize> oldBytes{},newBytes{},roundtrip{};
  assert(encodeRoastLogFrame(start,oldBytes));assert(oldBytes[4]==2);
  start.temperatureCorrected=true;assert(encodeRoastLogFrame(start,newBytes));assert(newBytes[4]==5);
  RoastLogFrame decoded{};assert(decodeRoastLogFrame(newBytes.data(),newBytes.size(),decoded));
  assert(decoded.temperatureCorrected && decoded.temperatureMilliC==207000 && std::strcmp(decoded.recipeId.data(),"unchanged")==0);
  (void)correctTemperature(190,1500);assert(encodeRoastLogFrame(decoded,roundtrip));assert(roundtrip==newBytes);
  assert(decodeRoastLogFrame(oldBytes.data(),oldBytes.size(),decoded));assert(!decoded.temperatureCorrected && decoded.temperatureMilliC==207000);
  std::vector<std::uint8_t> journal(newBytes.begin(),newBytes.end());
  RoastLogFrame sample{};sample.temperatureCorrected=true;sample.type=RoastLogRecordType::Sample;sample.runId=1;sample.recipeRevision=1;sample.sequence=1;sample.state=RoastState::Roasting;sample.sensorOk=true;sample.temperatureMilliC=207000;sample.targetMilliC=210000;
  assert(encodeRoastLogFrame(sample,roundtrip));journal.insert(journal.end(),roundtrip.begin(),roundtrip.end());
  auto scan=scanRoastLogJournal(journal.data(),journal.size());assert(scan.valid&&scan.temperatureCorrected&&scan.frameCount==2);
  journal.push_back(0);assert(scanRoastLogJournal(journal.data(),journal.size()).issue==RoastLogScanIssue::PartialTail);journal.pop_back();
  sample.temperatureCorrected=false;assert(encodeRoastLogFrame(sample,roundtrip));std::copy(roundtrip.begin(),roundtrip.end(),journal.begin()+kRoastLogFrameSize);
  assert(scanRoastLogJournal(journal.data(),journal.size()).issue==RoastLogScanIssue::InvariantViolation);
  sample.temperatureCorrected=true;sample.type=RoastLogRecordType::Finish;sample.state=RoastState::Completed;sample.endReason=RoastLogEndReason::UserStopped;
  assert(encodeRoastLogFrame(sample,roundtrip));std::copy(roundtrip.begin(),roundtrip.end(),journal.begin()+kRoastLogFrameSize);
  scan=scanRoastLogJournal(journal.data(),journal.size());assert(scan.valid&&scan.finished&&scan.temperatureCorrected);
  journal[100]^=1;assert(scanRoastLogJournal(journal.data(),journal.size()).issue==RoastLogScanIssue::CorruptFrame);
  std::cout << "temperature correction math/codec/parser/safety/PID/immutable recipes/journal v5 passed\n";
}
