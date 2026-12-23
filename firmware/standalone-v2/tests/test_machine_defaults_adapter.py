#!/usr/bin/env python3
"""Exercise actual Arduino recipe adapter with host core; guard boot restore order."""
from pathlib import Path
import subprocess,tempfile
root=Path(__file__).resolve().parents[1]
s=(root/'examples/CoffeeRoastStandalone/CoffeeRoastStandalone.ino').read_text()
start=s.index('bool loadControllerRecipeWithMachineCalibration(')
end=s.index('\nbool encodeCalibrationRecord',start)
fn=s[start:end]
setup=s[s.index('void setup()'):]
assert setup.index('restoreCalibrationRecord()') < setup.index('restorePersistedRecipe()')
assert 'defaultMachineCalibration(kDefaultFanControlMode).fan.anchorFanPercent' in s
cpp='''#include "coffeeroast/calibration.hpp"
#include <cassert>
using CalibrationPersistenceRecord=coffeeroast::PersistentBatchFanCalibration;
coffeeroast::PidConfig activeControllerPid{};
struct Capture {coffeeroast::Recipe captured{}; coffeeroast::RecipeError loadRecipe(const coffeeroast::Recipe& r) {captured=r;return coffeeroast::RecipeError::None;}} controller;
'''+fn+'''
int main(){
 coffeeroast::Recipe legacy{};legacy.pid.kp=99;legacy.pid.futureMs=25000;
 assert(loadControllerRecipeWithMachineCalibration(legacy,{}));
 assert(controller.captured.pid.kp==1.F && controller.captured.pid.ki==.15F && controller.captured.pid.futureMs==10000);
 assert(legacy.pid.kp==99 && legacy.pid.futureMs==25000);
 auto saved=coffeeroast::defaultMachineCalibration(coffeeroast::FanControlMode::PwmOpenLoop);
 saved.report.suggestedPid.kp=2.5F;saved.report.suggestedPid.futureMs=17000;
 coffeeroast::PidConfig applied{};
 assert(loadControllerRecipeWithMachineCalibration(legacy,saved,&applied));
 assert(controller.captured.pid.kp==2.5F && applied.futureMs==17000);
}
'''
with tempfile.TemporaryDirectory() as tmp:
 p=Path(tmp);(p/'test.cpp').write_text(cpp)
 subprocess.run(['g++','-std=c++17','-I'+str(root/'src'),str(p/'test.cpp'),str(root/'src/calibration.cpp'),str(root/'src/core.cpp'),str(root/'src/fan_limit.cpp'),str(root/'src/temperature_correction.cpp'),'-o',str(p/'test')],check=True)
 subprocess.run([str(p/'test')],check=True)
print('PASS actual recipe adapter: machine defaults, saved PID, applied readback, immutable recipe; hot-boot restore order')
