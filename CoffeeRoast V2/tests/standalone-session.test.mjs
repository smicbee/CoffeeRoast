import {readFile} from 'node:fs/promises';

if (!globalThis.CustomEvent) {
  globalThis.CustomEvent = class extends Event {
    constructor(type, options = {}) { super(type); this.detail = options.detail; }
  };
}

const {StandaloneRoastSession} = await import('../src/standalone-session.js');

function ok(condition, message) {
  if (!condition) throw new Error(`Fehlgeschlagen: ${message}`);
}

function canonical(deviceState = 'ROASTING') {
  return {
    connected: true,
    device: {product: 'CoffeeRoast', firmware: '2.0.0-core9', protocol: 5, hardware: 'N8R8'},
    state: {
      state: deviceState, fault: 'NONE', elapsedMs: 42000, temperatureC: 166.5,
      targetC: 170, heaterPermille: 500, fanAppliedPermille: 700
    },
    history: [
      {seq: 1, elapsedMs: 10000, state: 'ROASTING', temperatureC: 100, targetC: 130, heaterPermille: 700, fanDemandPermille: 800, fanAppliedPermille: 800},
      {seq: 2, elapsedMs: 42000, state: deviceState, temperatureC: 166.5, targetC: 170, heaterPermille: 500, fanDemandPermille: 700, fanAppliedPermille: 700}
    ]
  };
}

class DeviceMock {
  constructor() {
    this.baseUrl = new URL('http://coffeeroast-test.local/');
    this.controls = [];
    this.disconnects = 0;
    this.current = canonical();
    this.failRefresh = false;
  }
  async connect() { return this.current; }
  async refresh() {
    if (this.failRefresh) throw new Error('WLAN weg');
    return this.current;
  }
  async control(action) { this.controls.push(action); }
  disconnect() { this.disconnects += 1; }
}

{
  const device = new DeviceMock();
  const session = new StandaloneRoastSession(device, {pollMs: 5000});
  const snapshot = await session.connect();
  ok(snapshot.mode === 'standalone-device' && snapshot.state === 'running', 'Gerätezustand wird für die bestehende Ansicht abgebildet');
  ok(snapshot.temperature === 166.5 && Math.round(snapshot.heater) === 128 && Math.round(snapshot.fan) === 179, 'Gerätewerte werden nur dargestellt');
  ok(snapshot.samples.length === 2 && snapshot.samples[1].sequence === 2, 'Gerätehistorie bleibt kanonisch sequenziert');
  await session.pause();
  await session.resume();
  await session.coolDown();
  await session.acknowledge();
  ok(device.controls.join(',') === 'pause,resume,stop,ack-failsafe', 'Nur semantische Geräteaktionen werden gesendet');
  session.disconnect();
  ok(device.disconnects === 1 && device.controls.at(-1) === 'ack-failsafe', 'Session-Trennung erzeugt keinen impliziten Stop');
}

{
  const device = new DeviceMock();
  device.current = canonical('PAUSED');
  const session = new StandaloneRoastSession(device, {pollMs: 5000});
  ok((await session.connect()).state === 'paused', 'PAUSED wird nicht fälschlich zu READY/Start');
  session.disconnect();
}

{
  const device = new DeviceMock();
  const session = new StandaloneRoastSession(device, {pollMs: 5000, reconnectDelaysMs: [0, 0, 0]});
  await session.connect();
  device.failRefresh = true;
  await session.poll();
  ok(session.connected && session.stale && session.reconnecting && device.controls.length === 0,
     'Transienter Netzwerkverlust markiert den Status als veraltet und startet genau eine Wiederverbindung');
  device.failRefresh = false;
  await new Promise(resolve => setTimeout(resolve, 20));
  ok(session.connected && !session.stale && !session.reconnecting && device.controls.length === 0,
     'Wiederverbindung stellt Status und Historie ohne Ausgangsbefehl wieder her');
  ok(session.snapshot().deviceState === 'ROASTING', 'Letzter kanonischer Gerätezustand bleibt sichtbar');
  session.disconnect();
}

const source = await readFile(new URL('../src/standalone-session.js', import.meta.url), 'utf8');
ok(!/\b(?:PidController|setHeater|setFan|applyOutputs|safeOutputs)\b/.test(source), 'Standalone-Adapter enthält keinen Browserregler oder Ausgangspfad');
ok(!/control\(['"]stop['"]\)[\s\S]{0,120}disconnect/.test(source), 'Disconnect ist nicht mit Stop gekoppelt');

console.log('CoffeeRoast Standalone ViewSession: OK');
