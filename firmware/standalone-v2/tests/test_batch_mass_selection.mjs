import assert from 'node:assert/strict';
import fs from 'node:fs';
import vm from 'node:vm';
for (const path of ['firmware/standalone-v2/web/device-ui.html','CoffeeRoast V2/roaster-ui.js']) {
 const source=fs.readFileSync(new URL('../../../'+path,import.meta.url),'utf8');
 const lines=source.split('\n').filter(l=>/^function (batchMassLocked|renderLiveBatch|queueLiveBatchMass)\(/.test(l)).join('\n');
 const nodes={'#liveMass':{value:'100'},'#liveMassValue':{},'#liveMassStatus':{}};
 let timer,fail=false;const sent=[];
 const ctx={ui:{state:{state:'READY',batchMassG:100}},$:id=>nodes[id],clearTimeout:()=>{},setTimeout:fn=>{timer=fn;return 1},updateControls:()=>{},crypto:{randomUUID:()=> 'id'},ensureLease:async()=> 'lease',request:async(path,options)=>{if(options?.method==='PUT'){if(fail)throw Error('offline');sent.push(options.headers['X-Bean-Mass-Grams']);return {}}return {json:async()=>({state:'READY',batchMassG:Number(sent.at(-1))})}}};
 vm.createContext(ctx);vm.runInContext(lines,ctx);
 for (const state of ['READY','IDLE','COOLING','COMPLETED']) {ctx.ui.state.state=state;ctx.renderLiveBatch();assert.equal(nodes['#liveMass'].disabled,false,path+': '+state)}
 for (const state of ['PREHEAT','ROASTING','PAUSED']) {ctx.ui.state.state=state;ctx.renderLiveBatch();assert.equal(nodes['#liveMass'].disabled,true,path+': '+state)}
 ctx.ui.state={state:'READY',batchMassG:100};nodes['#liveMass'].value='118';ctx.queueLiveBatchMass();await timer();await ctx.ui.batchMassPromise;ctx.renderLiveBatch();
 assert.equal(sent.at(-1),'118');assert.equal(ctx.ui.state.batchMassG,118);assert.equal(nodes['#liveMass'].disabled,false);assert.equal(ctx.ui.batchMassEditing,false);assert.equal(ctx.ui.batchMassBusy,false);assert.equal(ctx.ui.batchMassGeneration,1,'uninitialized generation must not become NaN');
 fail=true;nodes['#liveMass'].value='125';ctx.queueLiveBatchMass();await timer();await ctx.ui.batchMassPromise;assert.equal(nodes['#liveMass'].disabled,false);assert.equal(ctx.ui.batchMassBusy,false);assert.match(nodes['#liveMassStatus'].textContent,/offline/);
 console.log(path+': selection, polling, state gates, generation and failure recovery passed');
}
