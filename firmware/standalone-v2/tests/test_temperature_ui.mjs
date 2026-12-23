import fs from 'node:fs';
import assert from 'node:assert/strict';
import {writeMachineConfiguration,configMatches} from '../../../CoffeeRoast V2/src/temperature-config.js';
const source=fs.readFileSync(new URL('../web/device-ui.html',import.meta.url),'utf8');
const elements=new Map();
const $=id=>{if(!elements.has(id))elements.set(id,{value:'1.000',disabled:false,textContent:'',style:{setProperty(){}},addEventListener(type,fn){this[type]=fn}});return elements.get(id)};
let state={temperatureFactor:1,rawTemperatureC:190,temperatureC:190,valid:true,pending:false,failed:false};
let writes=0,reads=0,fail=false,leaseCalls=0;const messages=[];
const ui={state:{state:'READY',fault:'NONE'},sensorConfig:state};
const funcs=source.split('\n').find(line=>line.startsWith('function formatSetting('))+'\n'+source.slice(source.indexOf('function parsedTemperatureFactor'),source.indexOf('async function pollDiagnostic'));
const api=new Function('ui','$','document','request','toast','ensureLease','crypto','setTimeout',funcs+';return {parsedTemperatureFactor,renderTemperaturePreview,readTemperatureConfig,saveTemperatureCorrection}')(
ui,$,{activeElement:null},async (url,options={})=>{assert.equal(url,'/api/v1/sensor/config');if(options.method==='PUT'){writes++;assert.equal(options.headers['X-Temperature-Factor-Milli'],'1100');assert(options.headers['X-Control-Lease']);state={...state,temperatureFactor:1.1,temperatureC:207,pending:true};return {json:async()=>({accepted:true})}}reads++;state={...state,pending:false,failed:fail};return {json:async()=>structuredClone(state)}},(text,error)=>messages.push({text,error}),async()=>{leaseCalls++;return'lease'}, {randomUUID:()=> 'request-id'},fn=>{fn()});
for(const text of ['1.1','1,1','1.100',' 1,100 ','1.5','1','0.5','0,75'])assert(Number.isFinite(api.parsedTemperatureFactor(text)));
for(const text of ['','NaN','Infinity','0','0.499','1.501','1.1001','1,1,1','1x','2'])assert(Number.isNaN(api.parsedTemperatureFactor(text)));
$('#temperatureFactor').value='1,100';api.renderTemperaturePreview();assert($('#temperaturePreview').textContent.includes('190 °C → 207 °C'));ui.sensorConfig.rawTemperatureC=25;api.renderTemperaturePreview();assert($('#temperaturePreview').textContent.startsWith('190 °C → 207 °C'));ui.sensorConfig.rawTemperatureC=null;api.renderTemperaturePreview();assert($('#temperaturePreview').textContent.startsWith('190 °C → 207 °C'));assert.equal(writes,0,'typing is not persistence');
$('#resetTemperatureFactor').click();assert.equal($('#temperatureFactor').value,'1');assert.equal(writes,0,'reset requires explicit save');
$('#temperatureFactor').value='1.100';await api.saveTemperatureCorrection();assert.equal(writes,1);assert(reads>0);assert.equal(leaseCalls,1);assert(messages.some(m=>m.text.includes('dauerhaft')));assert(!ui.temperatureSaving);
ui.state.state='ROASTING';api.renderTemperaturePreview();assert($('#saveTemperatureFactor').disabled);ui.state.state='READY';
fail=true;await api.saveTemperatureCorrection();assert(messages.at(-1).error);fail=false;
// Binary export fields freeze the saved corrected sample and expose format explicitly.
const line=name=>source.slice(source.indexOf(name),source.indexOf('\n',source.indexOf(name)));
const decode=new Function('bytes',line('const LOG_FRAME_TYPES=')+'\n'+line('function recipeCrc32(')+'\n'+line('function decodeRoastLogFrames(')+'\nreturn decodeRoastLogFrames(bytes)');
const crc=new Function('bytes',line('function recipeCrc32(')+';return recipeCrc32(bytes,92)');
for(const version of [1,2,3,4,5]){const bytes=new Uint8Array(96);bytes.set([67,82,76,71,version,0,2]);const view=new DataView(bytes.buffer);view.setInt32(32,207000,true);view.setInt32(36,210000,true);view.setUint32(92,crc(bytes),true);const saved=bytes.slice(),frames=decode(bytes);assert.equal(frames[0].temperatureC,207);assert.equal(frames[0].targetC,210);assert.equal(frames[0].temperatureScale,version===5?'corrected-v1':'legacy-raw');ui.sensorConfig.temperatureFactor=1.5;assert.deepEqual(decode(bytes),frames);assert.deepEqual(bytes,saved)}
// Portal/backups: old backup missing factor keeps it; factor-only never rewrites PID.
let config={fanControlMode:'pwm-open-loop',pidKp:2,temperatureFactor:1};const commands=[];
const request=async(command,kind)=>{commands.push(command);if(command==='config read')return{kind,revision:1,values:{...config},temperatureConfigValid:true,temperaturePending:false};if(command.startsWith('config temperature ')){config.temperatureFactor=Number(command.slice(19));return{accepted:true}}if(command.startsWith('config write ')){Object.assign(config,JSON.parse(command.slice(13)));return{ok:true}}throw Error(command)};
await writeMachineConfiguration(request,{...config,temperatureFactor:1.1},{sleep:async()=>{}});assert.equal(config.temperatureFactor,1.1);assert(!commands.some(c=>c.startsWith('config write ')));
commands.length=0;await writeMachineConfiguration(request,{fanControlMode:'pwm-open-loop',pidKp:3},{sleep:async()=>{}});assert.equal(config.temperatureFactor,1.1);assert(!commands.some(c=>c.startsWith('config temperature ')));assert(configMatches(config,{pidKp:3}));
await assert.rejects(writeMachineConfiguration(request,{temperatureFactor:NaN}));
const failedRequest=async(command)=>command==='config read'?{values:{temperatureFactor:1},temperatureConfigValid:true,temperaturePending:false,temperatureFailed:commands.includes('failed')}:(commands.push('failed'),{accepted:true});
await assert.rejects(writeMachineConfiguration(failedRequest,{temperatureFactor:1.2},{sleep:async()=>{}}),/dauerhaft/);
const timedOut=async(command)=>command==='config read'?{values:{temperatureFactor:1},temperatureConfigValid:true,temperaturePending:true}:{accepted:true};
await assert.rejects(writeMachineConfiguration(timedOut,{temperatureFactor:1.2},{sleep:async()=>{}}),/Timeout/);
console.log('PASS: System input/comma/preview/reset/save/readback/failure, format1–5 frozen values, backup parity, no PID write for factor-only, old backup, failed persistence, timeout');
