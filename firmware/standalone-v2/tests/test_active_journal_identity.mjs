import assert from 'node:assert/strict';
import fs from 'node:fs';
const root=new URL('../',import.meta.url);
const sketch=fs.readFileSync(new URL('examples/CoffeeRoastStandalone/CoffeeRoastStandalone.ino',root),'utf8');
const api=fs.readFileSync(new URL('examples/CoffeeRoastStandalone/LocalNetworkApi.cpp',root),'utf8');
const normal=sketch.slice(sketch.indexOf('  rtcLoopPhase = 32U;'));
assert.ok(normal.indexOf('updateActiveRunContext(')>=0 && normal.indexOf('updateActiveRunContext(')<normal.indexOf('updateSnapshot('));
assert.ok(api.includes('"%016llx"'));
assert.ok(!api.includes('\\"activeRunId\\":%llu'));
assert.ok(!api.includes('\\"runId\\":%llu'));
for(const p of [new URL('../../../CoffeeRoast V2/roaster-ui.js',import.meta.url),new URL('../web/device-ui.html',import.meta.url)]){
 const s=fs.readFileSync(p,'utf8');
 const journal=s.slice(s.indexOf('async function rehydrateJournal'),s.indexOf('\nasync function rehydrateLatestJournal'));
 const latest=s.slice(s.indexOf('async function rehydrateLatestJournal'),s.indexOf('\nfunction updateState'));
 const ui={state:{activeRunId:'fedcba9876543210'},history:[{runId:'fedcba9876543210',seq:9000,deviceTimeMs:600000,elapsedMs:500000}],activeRunId:'fedcba9876543210',afterSeq:9000,logGeneration:0};
 const requestJson=async path=>{assert.equal(path,'/api/v1/state');return {activeRunId:'fedcba9876543210'}};
 const fetchLogFrames=async id=>{assert.equal(id,'fedcba9876543210');return [{type:'SAMPLE',seq:9000,deviceTimeMs:100000,elapsedMs:0},{type:'SAMPLE',seq:9001,deviceTimeMs:101000,elapsedMs:1000}]};
 const drawChart=()=>{},toast=message=>{throw Error(message)};const retainHistory=(samples,limit)=>samples.length<=limit?samples:[samples[0],...samples.slice(-(limit-1))];
 const rehydrateJournal=eval('('+journal+')');
 await eval('('+latest+')')();
 assert.equal(ui.history.length,3);assert.equal(ui.history[0].elapsedMs,0);assert.equal(ui.history.at(-1).seq,9000);assert.equal(ui.afterSeq,9000,'journal sequence must not alter telemetry cursor');
 assert.ok(!s.includes('splice(0,ui.history.length-720)'),'history must thin the whole span, not drop the start');
}
console.log('PASS normal-loop run identity, hex IDs, active journal selection, independent sequence domains, history merge');
