import assert from 'node:assert/strict';
import fs from 'node:fs';
const source=fs.readFileSync(new URL('../src/roaster-usb-bridge.js',import.meta.url),'utf8');
const body=source.slice(source.indexOf('function assertNotAborted'),source.indexOf('globalThis.fetch ='));
const encoder=new TextEncoder();
const response=encoder.encode('HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\n{}');
for(const stage of ['queued','begin','chunk','response']) {
 const abort=new AbortController(); const sent=[]; let id,offset=0,phase=0,drained=false,delayCount=0;
 const transport={connected:true,runExclusive:fn=>fn(),
  async writeRaw(line){sent.push(line);const p=line.split(' ');id=Number(p[1]);if(p[0]==='api.chunk')offset=Number(p[2])+p[3].length/2;if(p[0]==='api.'+stage)abort.abort();},
  async readMatchingLine(){return JSON.stringify({kind:'api.ack',id,ok:true,nextOffset:offset});},
  async readLine(){if(stage==='response')abort.abort();phase++;if(phase===1)return JSON.stringify({kind:'api.response.begin',id});if(phase===2)return JSON.stringify({kind:'api.response.chunk',id,offset:0,data:Buffer.from(response).toString('hex')});drained=true;return JSON.stringify({kind:'api.response.end',id,ok:true,bytes:response.length});}
 };
 const api=new Function('transport','location','encoder','delay','parseHttpResponse',`let requestSequence=0;const USB_REQUEST_CHUNK_BYTES=64,USB_INTER_REQUEST_DELAY_MS=100;const parseLine=JSON.parse;const hex=b=>Buffer.from(b).toString('hex');const unhex=s=>new Uint8Array(Buffer.from(s,'hex'));const bodyBytes=async()=>new Uint8Array();${body};return apiFetch`)(transport,{href:'https://example.test/'},encoder,async()=>{delayCount++;},()=>new Response('{}'));
 if(stage==='queued')abort.abort();
 await assert.rejects(api('/api/v1/logs',{signal:abort.signal}),e=>e.name==='AbortError');
 if(stage==='queued')assert.equal(sent.length,0);
 else {assert.ok(sent.some(s=>s.startsWith('api.commit ')),stage+' must finish serial transaction');assert.ok(drained,stage+' must drain response');assert.equal(delayCount,1,stage+' must preserve drain interval');}
}
console.log('PASS: queued and in-flight cancellation preserves USB framing and drain interval');
