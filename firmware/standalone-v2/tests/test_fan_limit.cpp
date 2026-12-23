#include "coffeeroast/core.hpp"
#include "coffeeroast/fan_limit.hpp"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <limits>
#include <random>

using namespace coffeeroast;
namespace {
unsigned failures = 0U;
std::uint64_t checks = 0U;
#define CHECK(x) do { ++checks; if (!(x)) { if (failures < 30U) std::cerr << __LINE__ << ": " #x "\n"; ++failures; } } while (false)
Recipe recipe(float factorPercent = 100.F) {
  Recipe r{}; r.pointCount = 2U;
  r.points[0] = {0U, 25.F, factorPercent};
  r.points[1] = {10000U, 150.F, factorPercent};
  return r;
}
SensorFrame cold(float fan = 0.F) { return {25.F, true, fan, false, 0U}; }
ControllerConfig configured(float limit = 60.F, float base = 80.F) {
  ControllerConfig c{};
  c.absoluteFanLimitPercent = limit; c.batchBaseFanPercent = base;
  c.allowOpenLoopHeating = true;
  return c;
}
std::uint32_t crc(const std::uint8_t* p, std::size_t size) {
  std::uint32_t value = 0xFFFFFFFFU;
  for (std::size_t i=0; i<size; ++i) {
    value ^= p[i];
    for (unsigned j=0;j<8;++j) value=(value>>1U)^((value&1U)?0xEDB88320U:0U);
  }
  return ~value;
}
void reseal(FanLimitRecord& b) {
  const auto value = crc(b.data(), b.size()-4U);
  for(unsigned i=0;i<4;++i) b[12U+i]=static_cast<std::uint8_t>(value>>(8U*i));
}
void resealNormal(NormalCoolingFanRecord& b) {
  const auto value = crc(b.data(), b.size()-4U);
  for(unsigned i=0;i<4;++i) b[12U+i]=static_cast<std::uint8_t>(value>>(8U*i));
}
void codec() {
  CHECK(!validFanLimit({}));
  for (const auto value : {0U, 499U, 10001U, 65535U}) {
    FanLimitRecord b{};
    CHECK(!encodeFanLimitRecord({static_cast<std::uint16_t>(value), 1U}, b));
  }
  for (const auto value : {500U, 3333U, 6000U, 10000U}) {
    for (const auto rev : {1U, 71U, 0xFFFFFFFFU}) {
      FanLimit limit{static_cast<std::uint16_t>(value), rev}; FanLimitRecord b{};
      CHECK(encodeFanLimitRecord(limit, b));
      FanLimit decoded{}; CHECK(decodeFanLimitRecord(b.data(), b.size(), decoded));
      CHECK(decoded.centipercent == limit.centipercent && decoded.revision == rev);
      for (std::size_t size=0;size<b.size();++size) {
        decoded=limit; CHECK(!decodeFanLimitRecord(b.data(), size, decoded));
        CHECK(!validFanLimit(decoded));
      }
      CHECK(!decodeFanLimitRecord(nullptr, b.size(), decoded));
      CHECK(!decodeFanLimitRecord(b.data(), b.size()+1U, decoded));
      for (std::size_t bit=0;bit<b.size()*8U;++bit) {
        auto broken=b; broken[bit/8U]^=static_cast<std::uint8_t>(1U<<(bit%8U));
        decoded=limit; CHECK(!decodeFanLimitRecord(broken.data(), broken.size(), decoded));
        CHECK(!validFanLimit(decoded));
      }
      for (const auto offset : {4U,5U}) {
        auto broken=b; broken[offset]=2U; reseal(broken);
        CHECK(!decodeFanLimitRecord(broken.data(), broken.size(), decoded));
      }
      auto broken=b; std::fill(broken.begin()+8,broken.begin()+12,0U); reseal(broken);
      CHECK(!decodeFanLimitRecord(broken.data(),broken.size(),decoded));
      broken=b; broken[6]=0; broken[7]=0; reseal(broken);
      CHECK(!decodeFanLimitRecord(broken.data(),broken.size(),decoded));
    }
  }
}
void normalCoolingCodec() {
  CHECK(!validNormalCoolingFan({}));
  for (const auto value : {0U, 999U, 10001U, 65535U}) {
    NormalCoolingFanRecord bytes{};
    CHECK(!encodeNormalCoolingFanRecord({static_cast<std::uint16_t>(value), 1U}, bytes));
  }
  for (const auto value : {1000U, 3333U, 10000U}) {
    for (const auto revision : {1U, 77U, 0xFFFFFFFFU}) {
      const NormalCoolingFan expected{static_cast<std::uint16_t>(value), revision};
      NormalCoolingFanRecord bytes{};
      CHECK(encodeNormalCoolingFanRecord(expected, bytes));
      CHECK(bytes.size() == 16U && bytes[0] == 'C' && bytes[1] == 'R' && bytes[2] == 'N' && bytes[3] == 'F');
      CHECK(bytes[4] == 1U && bytes[5] == 0U);
      NormalCoolingFan decoded{};
      CHECK(decodeNormalCoolingFanRecord(bytes.data(), bytes.size(), decoded));
      CHECK(decoded.centipercent == expected.centipercent && decoded.revision == expected.revision);
      for (std::size_t size = 0U; size < bytes.size(); ++size) CHECK(!decodeNormalCoolingFanRecord(bytes.data(), size, decoded));
      for (std::size_t bit = 0U; bit < bytes.size() * 8U; ++bit) {
        auto broken = bytes;
        broken[bit / 8U] ^= static_cast<std::uint8_t>(1U << (bit % 8U));
        CHECK(!decodeNormalCoolingFanRecord(broken.data(), broken.size(), decoded));
      }
      auto reserved = bytes;
      reserved[5] = 1U;
      resealNormal(reserved);
      CHECK(!decodeNormalCoolingFanRecord(reserved.data(), reserved.size(), decoded));
    }
  }
}
void normalCoolingMassScaling() {
  for (const auto mass : {25U,50U,100U,140U,300U,500U}) {
    auto config = configured(60.F,80.F);config.normalCoolingFanPercent=30.F;
    StandaloneController c(config);c.boot(0U,cold());
    CHECK(!c.setNormalCoolingFanBatchMass(0U,100U));
    CHECK(!c.setNormalCoolingFanBatchMass(100U,0U));
    CHECK(c.setNormalCoolingFanBatchMass(mass,100U));
    const float expected=std::min(60.F,std::max(10.F,30.F*mass/100.F));
    CHECK(std::fabs(c.normalCoolingFanPercent()-expected)<0.001F);
    CHECK(c.loadRecipe(recipe())==RecipeError::None);CHECK(c.start(1U));
    CHECK(!c.setNormalCoolingFanBatchMass(100U,100U));
    c.tick(100U,cold(60.F));CHECK(c.stop(700U));
    CHECK(std::fabs(c.snapshot().fanDemandPercent-expected)<0.001F);
    c.tick(800U,{80.F,true,60.F,false,0U});CHECK(std::fabs(c.snapshot().fanDemandPercent-expected)<0.001F);
    CHECK(!c.setNormalCoolingFanBatchMass(200U,100U));
    c.emergencyFault(FaultCode::AdapterFailure);CHECK(c.snapshot().fanDemandPercent==60.F);
  }
  auto config=configured(20.F,80.F);config.normalCoolingFanPercent=30.F;
  StandaloneController capped(config);capped.boot(0U,cold());
  CHECK(capped.normalCoolingFanConfigured());CHECK(capped.normalCoolingFanPercent()==20.F);
  auto legacy=configured(60.F,40.F);StandaloneController old(legacy);old.boot(0U,cold());
  CHECK(old.setNormalCoolingFanBatchMass(50U,100U));CHECK(old.normalCoolingFanPercent()==40.F);
}
void normalCoolingBehavior() {
  auto config = configured(60.F, 80.F);
  config.normalCoolingFanPercent = 20.F;
  StandaloneController controller(config);
  controller.boot(0U, cold());
  CHECK(controller.loadRecipe(recipe()) == RecipeError::None);
  CHECK(controller.start(1U));
  controller.tick(100U, cold(60.F));
  controller.tick(600U, cold(60.F));
  CHECK(controller.stop(700U));
  CHECK(controller.snapshot().state == RoastState::Cooling);
  CHECK(controller.snapshot().fanDemandPercent == 20.F);
  controller.emergencyFault(FaultCode::AdapterFailure);
  CHECK(controller.snapshot().fanDemandPercent == 60.F);
  StandaloneController interrupted(config);
  interrupted.boot(0U, cold());
  interrupted.markInterrupted();
  CHECK(interrupted.snapshot().fanDemandPercent == 60.F);
}

void quantization() {
  const float nan=std::numeric_limits<float>::quiet_NaN();
  const float inf=std::numeric_limits<float>::infinity();
  CHECK(fanPwmDuty(100.F,{})==0U);
  CHECK(fanEscDuty(100.F,{},1000U,2000U,20000U,65535U)==3276U);
  for (unsigned value=500U;value<=10000U;++value) {
    const FanLimit limit{static_cast<std::uint16_t>(value),1U};
    const float cap=fanLimitPercent(limit);
    for (const float demand : {nan,inf,-inf,-1.F,0.F,5.F,30.F,100.F,1000.F,
                               std::nextafter(cap,0.F),cap,std::nextafter(cap,inf)}) {
      const auto pwm=fanPwmDuty(demand,limit);
      const auto esc=fanEscDuty(demand,limit,1000U,2000U,20000U,65535U);
      CHECK(static_cast<std::uint64_t>(pwm)*10000U<=static_cast<std::uint64_t>(value)*255U);
      const auto bound=(1000ULL*10000U+1000ULL*value)*65535U;
      CHECK(static_cast<std::uint64_t>(esc)*20000U*10000U<=bound);
      if (!std::isfinite(demand) || demand<=0.F) { CHECK(pwm==0U); CHECK(esc==3276U); }
    }
    CHECK(fanPwmDuty(1000.F,limit)==value*255U/10000U);
  }
  for (const float bad : {nan,inf,-1.F,0.F,4.99F,100.01F}) CHECK(clampFanOutput(100.F,bad)==0.F);
  CHECK(fanEscDuty(100.F,{6000U,1U},1000U,2000U,0U,65535U)==0U);
  CHECK(fanEscDuty(100.F,{6000U,1U},2000U,1000U,20000U,65535U)==0U);
}
void unconfigured() {
  for (const float invalid : {0.F,-1.F,4.99F,100.01F,std::numeric_limits<float>::quiet_NaN()}) {
    auto config=configured(invalid);
    StandaloneController c(config); c.boot(0U,cold());
    CHECK(!c.fanLimitConfigured()); CHECK(c.loadRecipe(recipe())==RecipeError::None);
    CHECK(!c.start(1U)); CHECK(!c.snapshot().heaterOn);
    StandaloneController hot(config); hot.boot(0U,{100.F,true,0.F,false,0U});
    CHECK(hot.snapshot().state==RoastState::Cooling); CHECK(hot.snapshot().fanDemandPercent==0.F);
    hot.emergencyFault(FaultCode::AdapterFailure); CHECK(hot.snapshot().fanDemandPercent==0.F);
  }
  StandaloneController firstBoot; firstBoot.boot(0U,cold());
  CHECK(firstBoot.setAbsoluteFanLimitPercent(60.F)); CHECK(firstBoot.fanLimitConfigured());
  CHECK(!firstBoot.setAbsoluteFanLimitPercent(101.F)); CHECK(firstBoot.absoluteFanLimitPercent()==60.F);
  CHECK(!firstBoot.setMinimumHeatingFanPercent(61.F));
  CHECK(!firstBoot.setFanSpeedSettings(61.F,80.F));
  auto conflict=configured(20.F); conflict.minimumHeatingFanPercent=30.F;
  StandaloneController blocked(conflict); blocked.boot(0U,cold()); blocked.loadRecipe(recipe());
  CHECK(!blocked.start(1U)); CHECK(!blocked.setAbsoluteFanLimitPercent(29.F));
  CHECK(blocked.setAbsoluteFanLimitPercent(30.F));
}
void factorAndProvenance() {
  for (const float factor : {50.F,100.F}) {
    StandaloneController c(configured()); c.boot(0U,cold()); c.loadRecipe(recipe(factor));
    CHECK(c.start(1U)); const auto snapshot=c.snapshot();
    CHECK(snapshot.fanRequestedPercent==80.F*factor/100.F);
    CHECK(snapshot.fanDemandPercent==std::min(60.F,80.F*factor/100.F));
    CHECK(snapshot.recipeFanFactor==factor/100.F);
    CHECK(snapshot.fanLimitActive==(factor==100.F));
    CHECK(!c.setAbsoluteFanLimitPercent(100.F));
    CHECK(c.absoluteFanLimitPercent()==60.F);
  }
  StandaloneController example(configured(60.F,45.F)); example.boot(0U,cold());
  example.loadRecipe(recipe(80.F)); CHECK(example.start(1U));
  CHECK(example.snapshot().fanDemandPercent==36.F);
  CHECK(example.snapshot().fanRequestedPercent==36.F);
  CHECK(example.setBatchBaseFanPercent(80.F));
  CHECK(example.snapshot().fanRequestedPercent==64.F);
  CHECK(example.snapshot().fanDemandPercent==60.F);
  CHECK(example.absoluteFanLimitPercent()==60.F);
}
void states() {
  auto config=configured();
  StandaloneController c(config); c.boot(0U,cold()); c.loadRecipe(recipe()); CHECK(c.start(1U));
  CHECK(c.tick(100U,cold(60.F)).fanDemandPercent==60.F);
  CHECK(c.tick(600U,cold(60.F)).state==RoastState::Roasting);
  CHECK(c.pause(1000U)); CHECK(c.snapshot().fanDemandPercent==60.F && !c.snapshot().heaterOn);
  CHECK(c.resume(1100U,cold(60.F))); CHECK(c.stop(1200U));
  CHECK(c.snapshot().state==RoastState::Cooling && c.snapshot().fanDemandPercent==60.F);
  CHECK(!c.setAbsoluteFanLimitPercent(100.F));
  c.emergencyFault(FaultCode::SensorStale);
  CHECK(c.snapshot().fanDemandPercent==60.F && !c.snapshot().heaterOn);
  c.invalidateAbsoluteFanLimit(); CHECK(c.snapshot().fanDemandPercent==0.F && !c.snapshot().heaterOn);
  StandaloneController interrupted(config); interrupted.boot(0U,cold()); interrupted.markInterrupted();
  CHECK(interrupted.snapshot().fanDemandPercent==60.F && !interrupted.snapshot().heaterOn);
  StandaloneController hot(config); hot.boot(0U,{100.F,true,0.F,false,0U});
  CHECK(hot.snapshot().fanDemandPercent==60.F);
  CHECK(hot.loadRecipe(recipe())==RecipeError::None); CHECK(hot.snapshot().fanDemandPercent==60.F);
  StandaloneController active(config); active.boot(0U,cold()); active.loadRecipe(recipe()); active.start(1U);
  active.tick(100U,cold(60.F)); active.tick(600U,cold(60.F)); active.invalidateAbsoluteFanLimit();
  CHECK(active.snapshot().state==RoastState::Fault && !active.snapshot().heaterOn);
  CHECK(active.snapshot().heaterDemandPercent==0.F && active.snapshot().fanDemandPercent==0.F);
}
void effectiveFeedforward() {
  OutputSnapshot outputs[2]{};
  for (unsigned i=0;i<2;++i) {
    auto config=configured(60.F,i?60.F:80.F);
    config.thermalControl.feedForwardEnabled=true;
    config.thermalControl.baseHeaterPercent=15.F;
    config.thermalControl.heaterPercentPerFanPercent=0.25F;
    config.thermalControl.fanReferencePercent=30.F;
    StandaloneController c(config); c.boot(0U,cold()); c.loadRecipe(recipe()); c.start(1U);
    c.tick(100U,cold(60.F)); outputs[i]=c.tick(600U,cold(60.F));
    CHECK(outputs[i].state==RoastState::Roasting);
  }
  CHECK(outputs[0].feedForwardPercent==outputs[1].feedForwardPercent);
  CHECK(outputs[0].feedForwardPercent>0.F);
  CHECK(outputs[0].fanRequestedPercent==80.F && outputs[1].fanRequestedPercent==60.F);
}
void sequences() {
  std::mt19937 rng(234U);
  for (const float cap : {5.F,30.F,60.F,100.F}) {
    StandaloneController c(configured(cap)); c.boot(0U,cold()); c.loadRecipe(recipe());
    std::uint32_t now=0xFFFFF000U;
    for (unsigned i=0;i<2000;++i) {
      now+=100U;
      const auto event=rng()%8U;
      auto sensor=cold(cap);
      if (event==0U) c.start(now);
      else if (event==1U) c.stop(now);
      else if (event==2U) c.pause(now);
      else if (event==3U) c.resume(now,sensor);
      else if (event==4U) sensor.temperatureC=100.F;
      else if (event==5U) {sensor.temperatureValid=false;}
      else if (event==6U) c.resetFault(now,cold());
      else c.acknowledgeCompleted();
      const auto out=c.tick(now,sensor);
      CHECK(std::isfinite(out.fanDemandPercent) && out.fanDemandPercent>=0.F && out.fanDemandPercent<=cap);
      CHECK(!out.heaterOn || (out.state==RoastState::Roasting && out.fault==FaultCode::None && sensor.temperatureValid));
    }
  }
}
}
int main() {
  codec(); normalCoolingCodec(); normalCoolingMassScaling(); normalCoolingBehavior(); quantization(); unconfigured(); factorAndProvenance(); states(); effectiveFeedforward(); sequences();
  std::cout << "fan limit: " << checks << " assertions, " << failures << " failures\n";
  return failures?1:0;
}
