import assert from 'node:assert/strict';
import {readFileSync} from 'node:fs';
import {createHash} from 'node:crypto';
globalThis.HTMLElement ||= class {};
globalThis.customElements ||= {define(){}};
globalThis.document ||= {baseURI:'https://example.test/'};
const {prepareFlashOperation,persistRawBackup}=await import('../src/firmware-installer.js');

// Current owner-approved direct mode must never silently resume old backup/restore.
async function exercise(failAt='') {
 const calls=[];
 const step=name=>{calls.push(name);if(failAt===name)throw new Error(name);};
 const port={async open(){step('open');},readable:{},async close(){calls.push('close');}};
 const ops={status(){},backup:async()=>{throw new Error('unexpected config backup');},
   watch:()=>({stop(){calls.push('unwatch');}}),enter:async()=>step('boot'),
   reopen:async()=>{step('reopen');return port;},prepare:async()=>{throw new Error('unexpected raw backup');}};
 let result;
 try { result=await prepareFlashOperation({},port,{},'https://example.test/firmware/manifest-current.json',ops); }
 catch(e) { assert.equal(e.message,failAt);assert.equal(e.flashStage,'bootloader'); }
 return {calls,result};
}
const successful=await exercise();
assert.deepEqual(successful.calls,['open','boot','reopen']);
assert.equal(successful.result.configBackup,null);
assert.equal(successful.result.preparedManifest,null);
assert.deepEqual((await exercise('open')).calls,['open','close']);
assert.deepEqual((await exercise('boot')).calls,['open','boot','unwatch','close']);
assert.deepEqual((await exercise('reopen')).calls,['open','boot','reopen','unwatch','close']);
await assert.rejects(()=>persistRawBackup(new Uint8Array(8)),/IndexedDB/);

// Resolve the graph actually imported by the installer, not a retired vendor copy.
const installer=readFileSync(new URL('../src/firmware-installer.js',import.meta.url),'utf8');
const vendorRoot=/const VENDOR_ROOT = '([^']+)'/.exec(installer)?.[1];
assert(vendorRoot);
const vendor=readFileSync(new URL(vendorRoot+'install-dialog-im156JnI.js',new URL('../src/',import.meta.url)),'utf8');
const digestStart=vendor.indexOf('const e=await this.flashMd5sum');
assert(vendor.slice(digestStart-80,digestStart).endsWith(',s){this.info("File  md5: "+s);'), 'provided hash must enable verification');
const digestEndMarker='this.info("Hash of data verified.")';
assert(digestStart>0);
const digestEnd=vendor.indexOf(digestEndMarker,digestStart)+digestEndMarker.length;
assert(digestEnd>digestStart);
const compare=new Function('s','i','o','Se','return (async()=>{'+vendor.slice(digestStart,digestEnd)+';return true;})()');
const start=vendor.indexOf('try{await h.writeFlash({fileArray:m');
const endMarker='n({state:"finished",message:"All done!"})';
const end=vendor.indexOf(endMarker,start)+endMarker.length;
assert(start>0&&end>start);
const complete=new Function('h','m','n','l','wa','Se','v','g','return (async()=>{'+vendor.slice(start,end)+';return true;})()');
const md5=data=>createHash('md5').update(Buffer.from(data)).digest('hex');
globalThis.SparkMD5={ArrayBuffer:{hash:md5}}; // external hash-provider boundary
for(const corrupt of [false,true]) {
 const expected=Uint8Array.of(9,1,2,3,8).subarray(1,4);
 let reset=false,disconnected=false,event;
 const driver={
   async writeFlash(options) {
     assert.equal(options.eraseAll,false);
     const hash=options.calculateMD5Hash(expected);
     assert.equal(hash,md5(expected), 'hash only the actual byte slice');
     await compare.call({info(){},flashMd5sum:async(address,size)=>{
       assert.equal(address,65536);assert.equal(size,expected.length);
       return corrupt?'0'.repeat(32):hash;
     }},hash,65536,expected.length,Error);
     options.reportProgress(0,expected.length,expected.length);
   }
 };
 const ok=await complete(driver,[{data:expected,address:65536}],x=>{event=x;},
   {disconnect:async()=>{disconnected=true;}},async()=>{reset=true;},Error,expected.length,0);
 assert.equal(disconnected,true);
 if(corrupt){assert.equal(reset,false);assert.equal(ok,undefined);assert.equal(event.details.error,'write_failed');}
 else{assert.equal(reset,true);assert.equal(ok,true);assert.equal(event.state,'finished');}
}
console.log('PASS current direct-flash preparation, failure cleanup, active vendor MD5 verification and corrupt-image no-reset');
