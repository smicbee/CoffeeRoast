import {takeViewTransport} from './usb-view-handoff.js?v=core251';
import {consumeRoasterPort, waitForVisible, connectHandoff} from './usb-page-handoff.js?v=2';
import {ConfigSerialTransport} from './config-serial.js?v=usb-connect-queue2';

const nativeFetch = globalThis.fetch.bind(globalThis);
const inheritedTransport = takeViewTransport();
const transport = inheritedTransport || new ConfigSerialTransport(message => console.info('[CoffeeRoast USB]', message));
const encoder = new TextEncoder();
const decoder = new TextDecoder();
const USB_REQUEST_CHUNK_BYTES = 64;
const USB_INTER_REQUEST_DELAY_MS = 100;
let requestSequence = 0;
let info = null;
let flashRetry = false;
let usbWifiScan = {pending: false, valid: false, networks: []};

const delay = milliseconds => new Promise(resolve => setTimeout(resolve, milliseconds));
const jsonResponse = (body, status = 200) => new Response(JSON.stringify(body), {
  status,
  headers: {'Content-Type': 'application/json; charset=utf-8'}
});
const parseLine = line => {
  try { return JSON.parse(line); }
  catch { return null; }
};
function quoteWifiField(value) {
  if (/[\u0000-\u001f\u007f]/.test(value)) throw new Error('WLAN-Name oder Passwort enthält unzulässige Steuerzeichen.');
  return `"${value.replaceAll('\\', '\\\\').replaceAll('"', '\\"')}"`;
}
async function readUsbWifiStatus() {
  const line = await transport.request('wifi.status', candidate => {
    const data = parseLine(candidate);
    return typeof data?.wifiState === 'string';
  }, 4000);
  return parseLine(line);
}
const hex = bytes => [...bytes].map(value => value.toString(16).padStart(2, '0')).join('');
function unhex(value) {
  if (typeof value !== 'string' || value.length % 2) throw new Error('Ungültiger USB-Antwortblock');
  const bytes = new Uint8Array(value.length / 2);
  for (let index = 0; index < bytes.length; index++) {
    const parsed = Number.parseInt(value.slice(index * 2, index * 2 + 2), 16);
    if (!Number.isFinite(parsed)) throw new Error('Ungültiger USB-Antwortblock');
    bytes[index] = parsed;
  }
  return bytes;
}
async function bodyBytes(body) {
  if (body == null) return new Uint8Array();
  if (typeof body === 'string') return encoder.encode(body);
  if (body instanceof Blob) return new Uint8Array(await body.arrayBuffer());
  if (body instanceof ArrayBuffer) return new Uint8Array(body);
  if (ArrayBuffer.isView(body)) return new Uint8Array(body.buffer, body.byteOffset, body.byteLength);
  throw new TypeError('Dieser Request-Body wird vom USB-Transport nicht unterstützt.');
}
function dechunk(bytes) {
  const output = [];
  let cursor = 0;
  while (cursor < bytes.length) {
    let lineEnd = -1;
    for (let index = cursor; index + 1 < bytes.length; index++) {
      if (bytes[index] === 13 && bytes[index + 1] === 10) { lineEnd = index; break; }
    }
    if (lineEnd < 0) throw new Error('Unvollständige HTTP-Chunklänge');
    const token = decoder.decode(bytes.subarray(cursor, lineEnd)).split(';', 1)[0].trim();
    const length = Number.parseInt(token, 16);
    if (!Number.isFinite(length) || length < 0) throw new Error('Ungültige HTTP-Chunklänge');
    cursor = lineEnd + 2;
    if (length === 0) break;
    if (cursor + length + 2 > bytes.length) throw new Error('Unvollständiger HTTP-Chunk');
    output.push(bytes.slice(cursor, cursor + length));
    cursor += length;
    if (bytes[cursor] !== 13 || bytes[cursor + 1] !== 10) throw new Error('Ungültiger HTTP-Chunkabschluss');
    cursor += 2;
  }
  const total = output.reduce((sum, part) => sum + part.length, 0);
  const joined = new Uint8Array(total);
  let offset = 0;
  for (const part of output) { joined.set(part, offset); offset += part.length; }
  return joined;
}
function parseHttpResponse(raw) {
  let split = -1;
  for (let index = 0; index + 3 < raw.length; index++) {
    if (raw[index] === 13 && raw[index + 1] === 10 && raw[index + 2] === 13 && raw[index + 3] === 10) {
      split = index; break;
    }
  }
  if (split < 0) throw new Error('Unvollständige interne HTTP-Antwort');
  const lines = decoder.decode(raw.subarray(0, split)).split('\r\n');
  const statusMatch = /^HTTP\/\d(?:\.\d)?\s+(\d{3})(?:\s+(.*))?$/.exec(lines.shift() || '');
  if (!statusMatch) throw new Error('Ungültige interne HTTP-Statuszeile');
  const headers = new Headers();
  for (const line of lines) {
    const colon = line.indexOf(':');
    if (colon > 0) headers.append(line.slice(0, colon).trim(), line.slice(colon + 1).trim());
  }
  let body = raw.slice(split + 4);
  if ((headers.get('transfer-encoding') || '').toLowerCase().includes('chunked')) body = dechunk(body);
  headers.delete('transfer-encoding');
  headers.delete('content-length');
  headers.delete('connection');
  const status = Number(statusMatch[1]);
  const responseBody = status === 204 || status === 205 || status === 304 ? null : body;
  return new Response(responseBody, {status, statusText: statusMatch[2] || '', headers});
}
function assertNotAborted(signal) {
  if (signal?.aborted) throw signal.reason || new DOMException('Abgebrochen', 'AbortError');
}
async function apiFetch(input, options = {}) {
  if (!transport.connected) return jsonResponse({error: 'USB nicht verbunden'}, 503);
  const source = input instanceof Request ? input : null;
  const url = new URL(source?.url || String(input), location.href);
  const method = String(options.method || source?.method || 'GET').toUpperCase();
  const headers = new Headers(source?.headers || {});
  new Headers(options.headers || {}).forEach((value, name) => headers.set(name, value));
  if (url.pathname === '/api/v1/wifi/status' && method === 'GET') {
    return jsonResponse(await readUsbWifiStatus());
  }
  if (url.pathname === '/api/v1/wifi/scan') {
    if (method === 'POST') {
      if (!usbWifiScan.pending) {
        usbWifiScan = {pending: true, valid: false, networks: []};
        void transport.request('wifi.scan', candidate => {
          const data = parseLine(candidate);
          return data?.code === 'WIFI_SCAN_RESULTS' || data?.ok === false;
        }, 25000).then(line => {
          const result = parseLine(line);
          usbWifiScan = result?.ok
            ? {pending: false, valid: true, networks: result.networks || []}
            : {pending: false, valid: false, networks: [], error: result?.code || 'WIFI_SCAN_FAILED'};
        }).catch(error => {
          usbWifiScan = {pending: false, valid: false, networks: [], error: error?.message || 'WIFI_SCAN_FAILED'};
        });
      }
      return jsonResponse({accepted: true, pending: true}, 202);
    }
    if (method === 'GET') return jsonResponse(usbWifiScan);
  }
  if (method === 'DELETE' && url.pathname === '/api/v1/wifi') {
    const line = await transport.request('wifi.forget', candidate => {
      const data = parseLine(candidate);
      return data?.code === 'WIFI_FORGET_PENDING' || data?.code === 'WIFI_BUSY';
    }, 3000);
    const result = parseLine(line);
    return result?.ok
      ? jsonResponse({accepted: true, status: 'WIFI_FORGET_PENDING'}, 202)
      : jsonResponse({error: result?.code || 'WIFI_CONFIGURATION_BUSY'}, 409);
  }
  if (method === 'POST' && url.pathname === '/api/v1/wifi') {
    let command = '';
    try {
      const encodedSsid = headers.get('X-Wifi-Ssid-Encoded') || '';
      const ssid = decodeURIComponent(encodedSsid);
      const passphrase = headers.get('X-Wifi-Passphrase') || '';
      command = `wifi.set ${quoteWifiField(ssid)} ${quoteWifiField(passphrase)}`;
      const line = await transport.request(command, candidate => {
        const data = parseLine(candidate);
        return data?.event === 'wifi.persistence' ||
          data?.code === 'WIFI_TEST_START_FAILED' || data?.code === 'WIFI_TEST_FAILED' ||
          data?.code === 'WIFI_BUSY';
      }, 45000);
      command = '';
      const result = parseLine(line);
      if (!result?.ok || result.code !== 'WIFI_CONNECTED') {
        const code = result?.code || 'WIFI_CONNECTION_FAILED';
        return jsonResponse({error: result?.reason ? `${code}: ${result.reason}` : code}, 409);
      }
      const status = await readUsbWifiStatus();
      return jsonResponse({...status, accepted: true, status: result.code});
    } finally {
      command = '';
    }
  }
  headers.set('X-CoffeeRoast-Web', '1');
  headers.set('X-Client-Id', 'local-web');
  headers.set('Connection', 'close');
  headers.set('Host', 'coffeeroast-usb');
  const body = await bodyBytes(options.body);
  if (body.length) headers.set('Content-Length', String(body.length));
  else headers.delete('Content-Length');
  const head = encoder.encode(`${method} ${url.pathname}${url.search} HTTP/1.1\r\n${[...headers].map(([name, value]) => `${name}: ${value}`).join('\r\n')}\r\n\r\n`);
  const request = new Uint8Array(head.length + body.length);
  request.set(head); request.set(body, head.length);
  if (request.length > 8192) throw new Error('USB-Anfrage ist größer als 8192 Byte.');
  const id = ++requestSequence >>> 0 || ++requestSequence;
  const signal = options.signal || source?.signal;

  return transport.runExclusive(async () => {
    // A view cancellation may discard its result, but must never leave a
    // started serial transaction half-written. Reject queued work before begin;
    // once started, finish and drain under the exclusive transport owner.
    assertNotAborted(signal);
    const sendAndAck = async command => {
      await transport.writeRaw(command);
      const line = await transport.readMatchingLine(candidate => {
        const data = parseLine(candidate);
        return data?.kind === 'api.ack' && data.id === id;
      }, 3000);
      const ack = parseLine(line);
      if (!ack?.ok) throw new Error(`USB-API: ${ack?.code || 'Befehl abgelehnt'}`);
      return ack;
    };
    await sendAndAck(`api.begin ${id} ${request.length}`);
    for (let offset = 0; offset < request.length; offset += USB_REQUEST_CHUNK_BYTES) {
      const part = request.subarray(offset, Math.min(request.length, offset + USB_REQUEST_CHUNK_BYTES));
      const ack = await sendAndAck(`api.chunk ${id} ${offset} ${hex(part)}`);
      if (Number(ack.nextOffset) !== offset + part.length) throw new Error('USB-API-Offset stimmt nicht überein.');
    }
    await sendAndAck(`api.commit ${id}`);

    const chunks = [];
    let total = 0;
    let began = false;
    for (;;) {
      const line = await transport.readLine(10000);
      const message = parseLine(line);
      if (!message || message.id !== id || !String(message.kind || '').startsWith('api.response.')) continue;
      if (message.kind === 'api.response.begin') { began = true; continue; }
      if (message.kind === 'api.response.chunk') {
        if (!began || Number(message.offset) !== total) throw new Error('USB-Antwortreihenfolge ist ungültig.');
        const part = unhex(message.data);
        chunks.push(part); total += part.length;
        if (total > 131072) throw new Error('USB-Antwort überschreitet 128 KiB.');
        continue;
      }
      if (message.kind === 'api.response.end') {
        if (!message.ok) throw new Error(`USB-API: ${message.code || 'Übertragung fehlgeschlagen'}`);
        if (!began || Number(message.bytes) !== total) throw new Error('USB-Antwortlänge stimmt nicht überein.');
        break;
      }
    }
    const raw = new Uint8Array(total);
    let offset = 0;
    for (const part of chunks) { raw.set(part, offset); offset += part.length; }
    const response = parseHttpResponse(raw);
    // Native ESP32-S3 USB-CDC needs a short drain interval before the next
    // request starts. Keep it inside runExclusive so concurrent UI fetches
    // cannot recreate the hardware-observed lost-ack edge.
    await delay(USB_INTER_REQUEST_DELAY_MS);
    assertNotAborted(signal);
    return response;
  });
}

globalThis.fetch = (input, options = {}) => {
  const url = new URL(input instanceof Request ? input.url : String(input), location.href);
  return url.origin === location.origin && url.pathname.startsWith('/api/v1/')
    ? apiFetch(input, options)
    : nativeFetch(input, options);
};
// USB nutzt den normalen REST-Controlpfad; Port 81 bleibt dem WLAN vorbehalten.
globalThis.WebSocket = undefined;

function setConnection(text, ok = false) {
  const button = document.querySelector('#usbConnectBtn');
  if (button) button.textContent = transport.connected ? 'USB trennen' : 'USB verbinden';
  const label = document.querySelector('#conn');
  const dot = document.querySelector('#dot');
  if (label) {
    label.textContent = text;
    label.removeAttribute('href');
    label.setAttribute('aria-disabled', 'true');
  }
  dot?.classList.toggle('ok', ok);
}
let handoffPending = false;
async function toggleUsb(portOrRequest = true, adopt = false) {
  const button = document.querySelector('#usbConnectBtn');
  button.disabled = true;
  try {
    if (transport.connected && !adopt) {
      await transport.disconnect();
      info = null;
      setConnection('Nicht verbunden');
      globalThis.dispatchEvent(new CustomEvent('coffeeroast-usb-disconnected', {detail: {manual: true}}));
      return;
    }
    setConnection('USB wird geöffnet …');
    if (!adopt) await transport.connect(portOrRequest);
    const hello = await transport.request('hello', line => parseLine(line)?.product === 'CoffeeRoast', 3000);
    info = parseLine(hello);
    if (!info?.usbHttpBridge || Number(info.usbHttpBridgeVersion) !== 1) {
      throw new Error('Für die vollständige USB-Steuerung zuerst die aktuelle CoffeeRoast-Firmware installieren.');
    }
    const wifiStatus = await readUsbWifiStatus();
    setConnection('USB verbunden', true);
    globalThis.dispatchEvent(new CustomEvent('coffeeroast-usb-reconnecting', {detail: {}}));
    globalThis.dispatchEvent(new CustomEvent('coffeeroast-usb-connected', {detail: {...info, wifiStatus}}));
    return true;
  } catch (error) {
    await transport.disconnect();
    info = null;
    setConnection(error.message);
    return false;
  } finally { button.disabled = handoffPending; }
}

function initializeUsbView() {
  document.querySelector('#usbConnectBtn')?.addEventListener('click', () => { if (!handoffPending) void toggleUsb(); });
  navigator.serial?.addEventListener('disconnect', event => {
    if (event.target !== transport.port) return;
    void transport.disconnect().finally(() => {
      info = null;
      setConnection('USB getrennt');
      globalThis.dispatchEvent(new CustomEvent('coffeeroast-usb-disconnected', {detail: {manual: false}}));
    });
  });
  setConnection('Nicht verbunden');
  if (inheritedTransport) {
    handoffPending = true;
    document.querySelector('#usbConnectBtn').disabled = true;
    window.addEventListener('coffeeroast-view-ready', () => {
      void toggleUsb(undefined, true).finally(() => { handoffPending = false; document.querySelector('#usbConnectBtn').disabled = false; });
    }, {once: true});
  } else void (async () => {
    await waitForVisible(document);
    handoffPending = true;
    document.querySelector('#usbConnectBtn').disabled = true;
    const port = await consumeRoasterPort({serial: navigator.serial, storage: sessionStorage});
    if (!port) return;
    const expected = port.getInfo();
    await connectHandoff({
      visible: () => !document.hidden,
      getPort: async () => {
        const candidates = (await navigator.serial.getPorts()).filter(candidate => {
          const current = candidate.getInfo();
          return current.usbVendorId === expected.usbVendorId && current.usbProductId === expected.usbProductId;
        });
        return candidates.length === 1 ? candidates[0] : null;
      },
      connect: candidate => toggleUsb(candidate)
    });
  })().catch(() => setConnection('Bitte USB verbinden.')).finally(() => {
    handoffPending = false;
    document.querySelector('#usbConnectBtn').disabled = false;
  });
  document.addEventListener('click', async event => {
    const flash = event.target.closest?.('#firmwareFlashButton');
    if (!flash || !transport.connected || flashRetry) return;
    event.preventDefault(); event.stopImmediatePropagation();
    await transport.disconnect(); info = null; setConnection('Für Firmware getrennt');
    await delay(50);
    flashRetry = true; flash.click(); flashRetry = false;
  }, true);
}
if (document.readyState === 'loading') document.addEventListener('DOMContentLoaded', initializeUsbView, {once: true});
else initializeUsbView();
async function disconnectUsbForHandoff() {
  if (!transport.connected) return;
  await transport.disconnect();
  info = null;
  setConnection('USB getrennt');
}
window.addEventListener('pagehide', () => { void disconnectUsbForHandoff(); });
