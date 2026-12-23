import fs from 'node:fs';
import assert from 'node:assert/strict';
for(const path of [new URL('../web/device-ui.html',import.meta.url),new URL('../../../CoffeeRoast V2/roaster-ui.js',import.meta.url)]){
 const source=fs.readFileSync(path,'utf8');
 const line=name=>source.slice(source.indexOf(name),source.indexOf('\n',source.indexOf(name)));
 const ui={history:[],activeRunId:'run',journalRunId:'',logGeneration:0,curve:{recipeId:'r',durationMs:10000,points:[]},selectedId:'r'};
 const frames=[{type:'START',deviceTimeMs:9360},...Array.from({length:8},(_,i)=>({type:'SAMPLE',deviceTimeMs:11000+i*1000,elapsedMs:360+i*1000,temperatureC:50,state:'ROASTING'}))];
 ui.history=Array.from({length:8},(_,i)=>({runId:'run',deviceTimeMs:11500+i*1000,processElapsedMs:1500+i*1000,elapsedMs:860+i*1000,temperatureC:50,state:'ROASTING'}));
 async function fetchLogFrames(){return frames;}
 function retainHistory(s){return s;}
 function toast(s){throw Error(s);}
 let drawn=[];
 const ctx={clearRect(){},beginPath(){drawn=[];},moveTo(x,y){drawn.push([x,y]);},lineTo(x,y){drawn.push([x,y]);},stroke(){if(this.strokeStyle==='#ff9568')this.orange=drawn.slice();},fillText(){},measureText(){return {width:10}}};
 const canvas={width:1000,height:400,getContext(){return ctx;}};
 function $(){return canvas;} const devicePixelRatio=1;
 function recipeMeta(){return {durationMs:10000};} function fmtTime(){return '';}
 const chartHistory=eval('('+line('function chartHistory()')+')');
 const pchipSlopes=source.includes('function pchipSlopes')?eval('('+line('function pchipSlopes')+')'):null;
 const pchipTarget=source.includes('function pchipTarget')?eval('('+line('function pchipTarget')+')'):null;
 const interpolatedDisplaySegments=source.includes('function interpolatedDisplaySegments')?eval('('+line('function interpolatedDisplaySegments')+')'):null;
 const drawInterpolatedDisplayPath=source.includes('function drawInterpolatedDisplayPath')?eval('('+line('function drawInterpolatedDisplayPath')+')'):null;
 const actualDisplaySegments=source.includes('function actualDisplaySegments')?eval('('+source.slice(source.indexOf('function actualDisplaySegments'),source.indexOf('\nfunction interpolatedDisplaySegments'))+')'):null;
 const drawChart=eval('('+line('function drawChart()')+')');
 const rehydrateJournal=eval('('+line('async function rehydrateJournal')+')');
 await rehydrateJournal('run');
 assert.equal(ui.history.length,16);
 assert.equal(ui.history[0].processElapsedMs,1000);
 assert.ok(ctx.orange.length>=16,'all journal AND live points must be actually rendered, with optional interpolated samples');
 for(const sample of ui.history){const x=46+sample.processElapsedMs/10000*942;assert.ok(ctx.orange.some(point=>Math.abs(point[0]-x)<1e-7),'every original process timestamp reaches Canvas');}
 assert.ok(ctx.orange[0][0]<150,'orange curve begins near process start, not recent live tail');
 for(let i=1;i<ctx.orange.length;i++)assert.ok(ctx.orange[i][0]>=ctx.orange[i-1][0]);
 const reasonNames=['NONE','RECIPE_COMPLETED','USER_STOPPED','FAULT','INTERRUPTED','PAUSE_TIMEOUT','AUTO_STOPPED'];
 const decode=new Function('bytes',line('const LOG_FRAME_TYPES=')+'\n'+line('function recipeCrc32(')+'\n'+line('function decodeRoastLogFrames(')+'\nreturn decodeRoastLogFrames(bytes)');
 const crc=eval('('+line('function recipeCrc32(')+')');
 for(let i=0;i<reasonNames.length;i++){const bytes=new Uint8Array(96);bytes.set([67,82,76,71]);bytes[4]=2;bytes[6]=4;bytes[48]=i;new DataView(bytes.buffer).setUint32(92,crc(bytes,92),true);assert.equal(decode(bytes)[0].endReason,reasonNames[i]);}
 console.log(path.pathname, 'mixed journal/live rendered start-to-end; all terminal reasons decoded');
}
