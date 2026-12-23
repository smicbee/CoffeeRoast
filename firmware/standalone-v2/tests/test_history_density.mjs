import fs from 'node:fs';import vm from 'node:vm';import assert from 'node:assert/strict';
const paths=process.argv.slice(2);assert(paths.length);
// Braces in parameter defaults precede the body, so extract these named helpers by next declaration instead.
function decl(source,name){const begin=source.indexOf('function '+name+'(');const start=source.slice(begin-6,begin)==='async '?begin-6:begin;const tail=source.slice(start);const end=tail.slice(1).search(/\n(?:async )?function /);assert(end>=0,name);return tail.slice(0,end+1);}
const samples=Array.from({length:36001},(_,i)=>({type:'SAMPLE',state:'ROASTING',temperatureScale:'corrected-v1',runId:'run-a',deviceTimeMs:100000+i*1000,processElapsedMs:i*1000,elapsedMs:i*1000,temperatureC:i===6500?499:i===1300?-10:100+30*Math.sin(i/100),seq:i}));
for(const path of paths){
 const src=fs.readFileSync(path,'utf8'),context=vm.createContext({AbortController,console});
 vm.runInContext(decl(src,'retainHistory'),context);
 const keep=context.retainHistory;let retained=[];
 for(const sample of samples){retained.push(sample);if(retained.length>720)retained=keep(retained,720);}
 assert(retained.length<=720);assert.equal(retained[0].deviceTimeMs,samples[0].deviceTimeMs);assert.equal(retained.at(-1).deviceTimeMs,samples.at(-1).deviceTimeMs);
 for(let minute=0;minute<600;minute+=10)assert(retained.some(s=>s.processElapsedMs>=minute*60000&&s.processElapsedMs<=(minute+10)*60000),'missing interval '+minute);
 assert(retained.some(s=>s.temperatureC===499));assert(retained.some(s=>s.temperatureC===-10));
 assert.deepEqual(Array.from(retained.slice(-120),s=>s.deviceTimeMs),samples.slice(-120).map(s=>s.deviceTimeMs));
 assert(retained.slice(1).every(s=>s.displayGapMs===1000||s.displayGapMs===undefined));assert(samples.every(s=>!('displayGapMs' in s)));
 // Density reduction must not look like lost telemetry to the renderer.
 context.interpolatedDisplaySegments=points=>[points];vm.runInContext(decl(src,'actualDisplaySegments'),context);
 assert.equal(context.actualDisplaySegments(retained).length,1);
 const gapped=samples.map(s=>({...s,deviceTimeMs:s.deviceTimeMs+(s.seq>18000?60000:0),processElapsedMs:s.processElapsedMs+(s.seq>18000?60000:0)}));
 assert(context.actualDisplaySegments(keep(gapped,720)).length>=2,'real outage hidden');
 // Reload pulls the entire journal, merges newer live samples, never imports journal seq into telemetry cursor.
 let resolve;context.fetchLogFrames=()=>new Promise(r=>resolve=r);context.toast=()=>{};context.drawChart=()=>{};
 context.ui={state:{temperatureScale:'corrected-v1'},activeRunId:'run-a',history:[],logGeneration:0,afterSeq:987654};
 vm.runInContext(decl(src,'rehydrateJournal'),context);
 const loading=context.rehydrateJournal('run-a');
 context.ui.history=[{...samples.at(-1),deviceTimeMs:samples.at(-1).deviceTimeMs+1000,processElapsedMs:samples.at(-1).processElapsedMs+1000,seq:987654}];
 resolve([{type:'START',deviceTimeMs:samples[0].deviceTimeMs},...samples]);await loading;
 assert.equal(context.ui.history[0].processElapsedMs,0);assert.equal(context.ui.history.at(-1).processElapsedMs,36001000);assert.equal(context.ui.afterSeq,987654);assert(context.ui.history.length<=720);
 assert(context.ui.history.filter(s=>s.journalSeq!==undefined).every(s=>s.seq===undefined));
 // Telemetry catch-up after journal restore must not duplicate timestamps or append out of order.
 context.ui.history=retained.map(s=>({...s,journalSeq:s.seq,seq:undefined}));context.ui.journalRunId='run-a';context.ui.activeRunId='run-a';context.ui.activeView='live';context.ui.historyFrozen=false;context.ui.state={activeRunId:'run-a'};
 const newest={...samples.at(-1),seq:123999,deviceTimeMs:samples.at(-1).deviceTimeMs+1000,processElapsedMs:samples.at(-1).processElapsedMs+1000};
 context.fetch=context.deviceFetch=async()=>({json:async()=>({samples:[...samples.slice(-120).map((s,i)=>({...s,seq:123000+i})),newest],nextAfterSeq:123999,more:false})});
 context.setTimeout=()=>0;context.clearTimeout=()=>{};context.logTransferActive=()=>false;
 vm.runInContext(decl(src,'activeTelemetryRunChanged'),context);vm.runInContext(decl(src,'pollTelemetry'),context);await context.pollTelemetry();
 const times=Array.from(context.ui.history,s=>s.deviceTimeMs);assert.equal(new Set(times).size,times.length);assert(times.every((t,i)=>i===0||t>times[i-1]));assert.equal(times[0],samples[0].deviceTimeMs);assert.equal(times.at(-1),newest.deviceTimeMs);assert.equal(context.ui.afterSeq,123999);
 // A late previous-run journal must not replace a new roast.
 context.ui.journalRunId='';const stale=context.rehydrateJournal('run-a');context.ui.activeRunId='run-b';context.ui.history=[{runId:'run-b'}];resolve(samples);await stale;assert.equal(context.ui.history[0].runId,'run-b');
 assert(!src.includes('splice(0,ui.history.length-720)'));
 console.log('PASS',path,': 10h full span; bounded density/extrema/recent tail; true gaps; reload+concurrent live merge; distinct sequence domains; stale-run rejection');
}
