// Behavioral checks against the production normal-cooling helpers in both shipped surfaces.
const fs=require('node:fs'),vm=require('node:vm'),assert=require('node:assert/strict'),path=require('node:path');
const embedded=fs.readFileSync(path.join(__dirname,'../web/device-ui.html'),'utf8');
const publicUi=fs.readFileSync(path.join(__dirname,'../../../CoffeeRoast V2/roaster-ui.js'),'utf8');
const names=['normalCoolingCap','normalCoolingReadback'];
for(const source of [embedded,publicUi]){
  for(const name of names){assert.match(source,new RegExp(`(?:function|async function) ${name}\\(`),`${name} shipped`)}
}
function run(source){
  const nodes=new Map();
  function $(selector){if(!nodes.has(selector))nodes.set(selector,{value:'',valueAsNumber:NaN,disabled:false,textContent:'',title:'',style:{},classList:{toggle(){}},checkValidity(){return true},checked:false});return nodes.get(selector)}
  const ui={fanLimit:{supported:true,configured:true,limitCentipercent:5000},normalCoolingDirty:false,normalCoolingSaving:false,state:{state:'READY',fault:'NONE'},paired:true,lastStateAt:Date.now(),manualDisconnect:false,networkFailures:0};
  const context=vm.createContext({ui,$,Date,Number,NaN});
  for(const name of ['normalCoolingCap','normalCoolingReadback']){
    const line=source.split('\n').find(x=>x.startsWith(`function ${name}(`));assert(line,name);vm.runInContext(line,context)
  }
  return {context,$,ui};
}
for(const source of [embedded,publicUi]){
  const {context,$,ui}=run(source);
  assert.equal(vm.runInContext('normalCoolingCap()',context),50);
  ui.fanLimit.configured=false;assert(Number.isNaN(vm.runInContext('normalCoolingCap()',context)),'no cap blocks setting');
  ui.fanLimit.configured=true;ui.fanLimit.limitCentipercent=900;assert(Number.isNaN(vm.runInContext('normalCoolingCap()',context)),'cap below 10 blocks setting');
  ui.fanLimit.limitCentipercent=5000;
  assert.equal(vm.runInContext('normalCoolingReadback({supported:true,configured:true,pending:true,failed:false,recordInvalid:false,requestedPercent:20,revision:1},2000,0)',context),false,'queued receipt is not success');
  assert.equal(vm.runInContext('normalCoolingReadback({supported:true,configured:true,pending:false,failed:true,recordInvalid:false,requestedPercent:20,revision:1},2000,0)',context),false,'failed readback is not success');
  assert.equal(vm.runInContext('normalCoolingReadback({supported:true,configured:true,pending:false,failed:false,recordInvalid:true,requestedPercent:20,revision:1},2000,0)',context),false,'invalid record is not success');
  assert.equal(vm.runInContext('normalCoolingReadback({supported:true,configured:true,pending:false,failed:false,recordInvalid:false,requestedPercent:20,effectivePercent:20,revision:1},2000,0)',context),true);
  assert.equal(vm.runInContext('normalCoolingReadback({supported:true,configured:true,pending:false,failed:false,recordInvalid:false,requestedPercent:30,effectivePercent:20,revision:1},3000,0)',context),true,'stored requested and cap-limited effective are distinct');
}
assert.match(publicUi,/'X-Normal-Cooling-Fan-Centipercent'/);
assert.match(publicUi,/'X-Normal-Cooling-Fan-Revision'/);
assert.match(publicUi,/'X-Normal-Cooling-Fan-Confirm'/);
assert.match(publicUi,/readNormalCoolingFan\(\)/);
assert.match(embedded,/readNormalCoolingFan\(\)/);
console.log('PASS normal cooling UI: parity, 10% floor, cap gating, draft/readback semantics, queued/failed/invalid rejection, headers');
