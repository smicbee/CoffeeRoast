// Production functions with a minimal DOM and transport fixture; no device I/O.
const fs=require('node:fs'),vm=require('node:vm'),assert=require('node:assert/strict'),path=require('node:path');
const source=fs.readFileSync(path.join(__dirname,'../web/device-ui.html'),'utf8');
const nodes=new Map();
function $(id){if(!nodes.has(id))nodes.set(id,{value:'100',valueAsNumber:30,style:{},classList:{toggle(){}},setCustomValidity(){}});return nodes.get(id)}
const ui={state:{state:'READY',fault:'NONE',batchMassG:120,fanRequestedCentipercent:2500},paired:true,lastStateAt:Date.now(),calibrationRecord:{persistence:{beanMassG:100,startFanPercent:30,saved:true}},fanLimit:{supported:true,configured:false,mutationAllowed:true}};
let response;
const context=vm.createContext({ui,$,Date,Number,Error,authHeaders:x=>x,deviceFetch:async()=>response});
for(const name of ['formatSetting','fanStatusFresh','fanAccessibleMaximum','fanPercentForMass','renderFanSettingsControls','deviceFailureMessage','request']){
 const line=source.split('\n').find(x=>x.startsWith('function '+name+'(')||x.startsWith('async function '+name+'('));assert(line,name);vm.runInContext(line,context);
}
function render(){vm.runInContext('renderFanSettingsControls()',context)}
render();assert.equal($('#referenceFanPreviewBtn').disabled,true);assert.equal($('#saveFanReference').disabled,true);assert.match($('#fanReferenceStatus').textContent,/Lüfterobergrenze noch nicht eingerichtet/);
ui.fanLimit.configured=true;ui.fanLimit.limitCentipercent=5000;render();assert.equal($('#referenceFanPreviewBtn').disabled,false);assert.equal($('#saveFanReference').disabled,false);assert.equal($('#referenceFanPreviewBtn').title,'');
ui.fanReferenceDirty=true;$('#calibrationMass').value='160';$('#calibrationMass').valueAsNumber=160;$('#calibrationFan').valueAsNumber=35;render();assert.match($('#fanReferenceLabel').textContent,/100 g/);assert.match($('#fanReferenceMassReason').textContent,/90-150 g/);assert.match($('#fanReferenceStatus').textContent,/noch nicht gespeichert/);assert.match($('#fanReferenceStatus').textContent,/30 % bei 100 g/);assert.match($('#fanReferenceCalculation').textContent,/36/);assert.match($('#fanReferenceWish').textContent,/25 % bei 120 g entsprechen 20\.83 % bei gespeicherten 100 g/);
$('#calibrationFan').valueAsNumber=60;render();assert.match($('#saveFanReference').title,/Obergrenze von 50/);assert.equal($('#calibrationFan').valueAsNumber,60);
$('#calibrationFan').valueAsNumber=35;ui.lastStateAt=0;render();assert.match($('#fanReferenceStatus').textContent,/Frischer Gerätestatus fehlt/);
ui.fanPreviewActive=true;render();assert.equal($('#referenceFanPreviewBtn').disabled,false,'stop must remain available with stale data');assert.match($('#referenceFanPreviewBtn').textContent,/stoppen/);
ui.fanPreviewActive=false;ui.lastStateAt=Date.now();ui.wifiBusy=true;render();assert.match($('#referenceFanPreviewBtn').title,/WLAN/);
ui.wifiBusy=false;ui.fanLimit.mutationAllowed=false;render();assert.match($('#saveFanReference').title,/ausgeschalteten/);
ui.fanLimit.supported=false;render();assert.match($('#saveFanReference').title,/nicht unterstützt/);
ui.fanLimit.supported=null;render();assert.match($('#fanReferenceStatus').textContent,/nicht verfügbar/);
assert.match(vm.runInContext("deviceFailureMessage({accepted:false,state:'READY'},409)",context),/keinen genaueren Ablehnungsgrund/);
assert.match(vm.runInContext("deviceFailureMessage({error:'FAN_LIMIT_SETUP_REQUIRED'},409)",context),/FAN_LIMIT_SETUP_REQUIRED/);
assert.equal(vm.runInContext("deviceFailureMessage({error:'UNRECOGNIZED_REASON'},409)",context),'UNRECOGNIZED_REASON');
(async()=>{response={status:409,ok:false,json:async()=>({error:'FAN_LIMIT_SETUP_REQUIRED'})};await assert.rejects(()=>vm.runInContext("request('/fixture')",context),e=>e.status===409&&/Lüfterobergrenze fehlt/.test(e.message));response={status:409,ok:false,json:async()=>({accepted:false,state:'READY'})};await assert.rejects(()=>vm.runInContext("request('/fixture')",context),/READY.*keinen genaueren/);console.log('PASS fan setup feedback: missing/unknown/legacy limit, stale state, draft/saved separation, bounds, stop, WLAN, permission, HTTP reason/fallback');})().catch(e=>{console.error(e);process.exitCode=1});
