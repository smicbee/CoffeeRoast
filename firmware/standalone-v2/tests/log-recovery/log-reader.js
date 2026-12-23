function logReadAbort(){return new DOMException('Protokollabruf abgebrochen','AbortError')}
function logReadPause(ms,signal){return new Promise((resolve,reject)=>{if(signal?.aborted){reject(logReadAbort());return}const abort=()=>{clearTimeout(timer);signal?.removeEventListener('abort',abort);reject(logReadAbort())},timer=setTimeout(()=>{signal?.removeEventListener('abort',abort);resolve()},ms);signal?.addEventListener('abort',abort,{once:true})})}
async function requestLogPage(path,signal){
  if(signal?.aborted)throw logReadAbort();
  const controller=new AbortController();let timedOut=false;
  const abort=()=>controller.abort();signal?.addEventListener('abort',abort,{once:true});
  const timer=setTimeout(()=>{timedOut=true;controller.abort()},10000);
  try{
    let response,bytes;
    try{response=await fetch(path,{method:'GET',headers:authHeaders({Accept:'application/vnd.coffeeroast.roastlog-frames'}),cache:'no-store',signal:controller.signal})}
    catch(error){error.logRetryable=true;throw error}
    if(!response.ok){void response.body?.cancel().catch(()=>{});const error=new Error(response.status===401||response.status===403?'Zugriff auf das Protokoll verweigert':'Protokollabruf: HTTP '+response.status);error.logRetryable=[408,429,500,502,503,504].includes(response.status);throw error}
    try{bytes=new Uint8Array(await response.arrayBuffer())}catch(error){error.logRetryable=true;throw error}
    if(signal?.aborted)throw logReadAbort();
    const declared=response.headers.get('Content-Length');
    if(declared!==null&&(!/^\d+$/.test(declared)||Number(declared)!==bytes.byteLength)){const error=new Error('Unvollständige Protokollantwort');error.logRetryable=true;throw error}
    return {bytes,next:response.headers.get('X-Next-After-Seq'),more:response.headers.get('X-More')};
  }catch(error){if(signal?.aborted)throw logReadAbort();if(timedOut){const timeout=new Error('Zeitüberschreitung beim Protokollabruf');timeout.logRetryable=true;throw timeout}throw error}
  finally{clearTimeout(timer);signal?.removeEventListener('abort',abort)}
}
async function fetchLogFrames(id,onPage=null,signal=null,expectedFrameCount=0){
  let after=-1,frames=[],more=true,pages=0;
  while(more&&pages<512){
    const suffix=after<0?'':'?afterSeq='+after,path='/api/v1/logs/'+id+suffix;let response;
    for(let attempt=1;attempt<=3;attempt++){
      try{response=await requestLogPage(path,signal);break}
      catch(error){if(signal?.aborted||error.name==='AbortError'||!error.logRetryable||attempt===3)throw error;if(onPage)onPage(frames,{more:true,pages,retrying:true,attempt,maximumAttempts:3});await logReadPause(attempt===1?200:600,signal)}
    }
    if(signal?.aborted)throw logReadAbort();
    const page=decodeRoastLogFrames(response.bytes),next=Number(response.next);
    if(!['true','false'].includes(response.more)||response.next===null||!/^\d+$/.test(response.next)||!Number.isSafeInteger(next))throw new Error('Ungültige Protokoll-Paginierung');
    more=response.more==='true';
    if(page.some((frame,index)=>frame.seq!==after+1+index)||page.length&&next!==page.at(-1).seq||more&&(!page.length||next<=after))throw new Error('Lücke oder doppelte Datensätze im Protokoll');
    if(expectedFrameCount>0&&(frames.length+page.length>expectedFrameCount||!more&&frames.length+page.length!==expectedFrameCount))throw new Error('Protokoll ist nicht vollständig');
    frames.push(...page);after=next;pages++;if(onPage)onPage(frames,{more,pages,retrying:false});
  }
  if(more)throw new Error('Protokoll überschreitet die Seitengrenze');return frames;
}
