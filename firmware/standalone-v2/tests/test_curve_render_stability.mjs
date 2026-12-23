import fs from 'node:fs';
import assert from 'node:assert/strict';
import path from 'node:path';
const root=path.resolve(path.dirname(new URL(import.meta.url).pathname),'../../..');
const html=fs.readFileSync(process.env.COFFEEROAST_UI_SOURCE||path.join(root,'firmware/standalone-v2/web/device-ui.html'),'utf8');
const between=(a,b)=>html.slice(html.indexOf(a),html.indexOf(b,html.indexOf(a)));
const funcs=between('function actualDisplaySegments','\nasync function loadAutoStop')+between('function pchipSlopes','\nfunction linearFan')+between('function drawChart','\nwindow.addEventListener')+between('async function loadRecipeSparklinePoints','\nasync function renderRecipeSparkline');
const ctx={strokes:[],ops:[],clearRect(){this.strokes=[]},beginPath(){this.ops=[]},moveTo(x,y){this.ops.push(['M',x,y])},lineTo(x,y){this.ops.push(['L',x,y])},stroke(){this.strokes.push({color:this.strokeStyle,ops:this.ops.slice()})},fillText(){},measureText(){return{width:30}}};
const canvas={width:320,height:180,getContext:()=>ctx};
const ui={localWeb:true,selectedId:'a',history:[],recipes:[],curve:{recipeId:'',points:[]}};
const requests=[],errors=[];
const api=new Function('ui','request','toast','$','recipeMeta','chartHistory','fmtTime','devicePixelRatio','sparklineCache','sparklineInflight',funcs+';return {actualDisplaySegments,interpolatedDisplaySegments,loadRecipeCurve,canonicalRecipeCurve,invalidateTargetCurve,drawChart,loadRecipeSparklinePoints};')(ui,(_url,options)=>new Promise((resolve,reject)=>requests.push({id:options.headers['X-Recipe-Id'],resolve:data=>resolve({json:async()=>data}),reject})),e=>errors.push(e),()=>canvas,()=>({durationMs:10000,previewPoints:[[0,20],[5000,190],[10000,200]]}),()=>ui.history,String,1,new Map(),new Map());
const stroke=color=>ctx.strokes.find(s=>s.color===color)?.ops;
const data={durationMs:10000,points:[[0,20],[5000,100],[10000,200]]};
// Deduplicate concurrent loads and never display the coarse preview in between.
const p1=api.loadRecipeCurve(),p2=api.loadRecipeCurve();assert.equal(requests.length,1);assert.equal(ui.curve.recipeId,'');requests[0].resolve(data);await Promise.all([p1,p2]);
const target=JSON.stringify(stroke('#c4c9bd'));const geometry=ui.curve.segments;
for(let n=0;n<8;n++){const p=api.loadRecipeCurve();api.drawChart();assert.equal(JSON.stringify(stroke('#c4c9bd')),target);await p;assert.equal(ui.curve.segments,geometry)}
assert.equal(requests.length,1,'refresh must reuse canonical source/cache');
// A -> B -> A with B completing late must retain A. A failures must not toast on B.
ui.selectedId='b';const b=api.loadRecipeCurve();ui.selectedId='a';await api.loadRecipeCurve();requests[1].resolve({...data,points:[[0,90],[10000,120]]});await b;assert.equal(ui.curve.recipeId,'a');assert.equal(JSON.stringify(stroke('#c4c9bd')),target);
ui.selectedId='error';const failed=api.loadRecipeCurve();ui.selectedId='a';await api.loadRecipeCurve();requests.at(-1).reject(new Error('stale'));await failed;assert.deepEqual(errors,[]);
// Invalidate during a same-ID request; the obsolete completion cannot poison cache/UI.
ui.selectedId='c';const old=api.loadRecipeCurve(),obsolete=requests.at(-1);api.invalidateTargetCurve('c');const fresh=api.loadRecipeCurve(),latest=requests.at(-1);latest.resolve(data);await fresh;obsolete.resolve({...data,points:[[0,5],[10000,5]]});await old;assert.deepEqual(ui.curve.points,data.points);
ui.recipes=[{id:'c',revision:2}];const revised=api.loadRecipeCurve();assert.equal(requests.length,6);requests.at(-1).resolve({...data,points:[[0,30],[10000,190]]});await revised;assert.equal(ui.curve.points[0][1],30);
// Custom sparkline and live target share the same in-flight API request.
ui.selectedId='c';await api.loadRecipeSparklinePoints('c');assert.equal(requests.length,6);
const sample=(t,v,runId='r')=>({processElapsedMs:t,temperatureC:v,state:'ROASTING',runId});
const smooth=points=>api.actualDisplaySegments(points);
const at=(segments,t)=>segments.flat().find(p=>p.timeMs===t)?.value;
const one=[sample(0,0),sample(1500,100)],split=[sample(0,0),sample(500,100),sample(1500,100)];
assert(Math.abs(at(smooth(one),1500)-at(smooth(split),1500))<1e-10,'time, not sample count, controls smoothing');
for(const points of [[sample(0,20),sample(31000,200)],[sample(10,20),sample(10,200)],[sample(10,20),sample(0,200)],[sample(0,20),sample(1000,200,'new')],[sample(0,20),sample(500,null),sample(1000,200)]]){const s=smooth(points);assert.equal(s.length,2);assert.equal(s.at(-1)[0].value,200,'gap/reset seeds from actual value')}
assert.deepEqual(smooth([]),[]);
// Real archived roast, including process clock reconstruction through cooling.
const artifact=path.join(root,'artifacts/roast-40b9daff-analysis.json');
const frames=JSON.parse(fs.readFileSync(artifact,'utf8')).runs['40b9daffb01f50ae'];
const samples=frames.filter(f=>f.type==='SAMPLE');const origin=samples.find(f=>f.state==='ROASTING');
ui.history=samples.map(f=>({...f,runId:'40b9daffb01f50ae',processElapsedMs:Math.max(0,f.deviceTimeMs-(origin.deviceTimeMs-origin.elapsedMs))})).filter(f=>f.processElapsedMs>0);
const untouched=JSON.stringify(ui.history),segments=smooth(ui.history),actual=ui.history.map(f=>f.temperatureC),filtered=ui.history.map(f=>at(segments,f.processElapsedMs));
const roughness=values=>values.slice(2).reduce((sum,v,i)=>sum+Math.abs(v-2*values[i+1]+values[i]),0);
assert(roughness(filtered)<roughness(actual)*.75,'archived noise must measurably decline');
const maxDeviation=Math.max(...actual.map((v,i)=>Math.abs(v-filtered[i])));assert(maxDeviation<5,'gentle display filter on recorded roast');
for(const width of [320,390,1200]){canvas.width=width;api.drawChart();const path=stroke('#ff9568');assert(path.length>100);for(const [,x,y] of path)assert(Number.isFinite(x)&&Number.isFinite(y)&&x>=46&&x<=width-12&&y>=14&&y<=150);const middle=ui.history[100],op=path.find(([,x])=>Math.abs(x-(46+middle.processElapsedMs/Math.max(10000,ui.history.at(-1).processElapsedMs)*(width-58)))<1e-7);assert(op);assert(Math.abs(op[2]-(14+136*(1-filtered[100]/250)))<1e-7,'actual production Canvas consumes filtered values');}
assert.equal(JSON.stringify(ui.history),untouched,'raw telemetry/control fields remain identical');
// Start/reset does not retain a filter accumulator; duplicate terminal clock is cut.
ui.history=[sample(0,30,'next'),sample(1000,31,'next')];api.drawChart();assert.equal(stroke('#ff9568')[0][2],14+136*(1-30/250));
ui.history=[];api.drawChart();assert.equal(stroke('#ff9568'),undefined);
ui.history=[sample(0,20),{...sample(1000,40),state:'COMPLETED'},{...sample(1000,200),state:'COMPLETED'}];api.drawChart();assert(stroke('#ff9568').every(([,x,y])=>y>120),'later terminal samples excluded');
console.log(JSON.stringify({result:'PASS',archiveFrames:frames.length,renderedSamples:actual.length,rawRoughness:roughness(actual),displayRoughness:roughness(filtered),maxDeviationC:maxDeviation,viewports:[320,390,1200],requests:requests.length,cases:'canonical cache, polling, deduplication, A/B/A race, stale failure, invalidation race, revision, time-based smoothing, gaps, duplicate/backward/run reset, immutable archive, production Canvas, terminal/start/reset'},null,2));
