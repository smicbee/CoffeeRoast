import {readFile} from 'node:fs/promises';

if (!globalThis.CustomEvent) {
  globalThis.CustomEvent = class extends Event {
    constructor(type, options = {}) { super(type); this.detail = options.detail; }
  };
}

const {NetworkDeviceSession, DeviceSessionError, normalizeBaseUrl} = await import('../src/device-session.js');

function ok(condition, message) {
  if (!condition) throw new Error(`Fehlgeschlagen: ${message}`);
}

ok(normalizeBaseUrl('http://roaster.local/path?ignored=1') === 'http://roaster.local/',
   'Geräteziele werden auf eine kanonische Origin-URL normalisiert');

function device() {
  return {product: 'CoffeeRoast', apiVersion: 1, protocol: 5, firmware: '2.0.0-core9'};
}

function state(overrides = {}) {
  return {
    seq: 1, deviceTimeMs: 1000, elapsedMs: 0, state: 'READY', fault: 'NONE',
    temperatureC: 25, targetC: 0, heaterPermille: 0, heaterOn: false,
    fanDemandPermille: 1000, fanAppliedPermille: 1000, ...overrides
  };
}

function sample(seq) {
  return {
    seq, deviceTimeMs: 1000 + seq * 500, elapsedMs: seq * 500, state: 'ROASTING',
    fault: 'NONE', temperatureC: 100 + seq, targetC: 150,
    heaterPermille: 500, heaterOn: true, fanDemandPermille: 700,
    fanAppliedPermille: 700, sensorOk: true
  };
}

function calibrationStatus(overrides = {}) {
  return {
    phase: 'IDLE', mode: 'FAN_ONLY', error: 'NONE', active: false, sampleCount: 0,
    report: {
      valid: false, baselineTemperatureC: 0, peakTemperatureC: 0,
      deadTimeMs: 0, fanRampMs: 0, heatingRateCPerMin: 0,
      processGainCPerPercent: 0, suggestedPid: {kp: 0, ki: 0, kd: 0}
    },
    ...overrides
  };
}

function response(data, status = 200, extraHeaders = {}) {
  const body = JSON.stringify(data);
  return new Response(body, {
    status,
    headers: {'content-type': 'application/json', 'content-length': String(new TextEncoder().encode(body).length), ...extraHeaders}
  });
}

function scriptedFetch(steps, seen = []) {
  return async (url, options = {}) => {
    const step = steps.shift();
    if (!step) throw new Error(`Unerwarteter Request: ${url}`);
    const parsed = new URL(url);
    seen.push({url: parsed, options});
    ok(`${parsed.pathname}${parsed.search}` === step.path, `${parsed.pathname}${parsed.search} statt ${step.path}`);
    ok((options.method || 'GET') === (step.method || 'GET'), `Methode für ${step.path}`);
    if (step.inspect) step.inspect(options);
    return response(step.body ?? {}, step.status ?? 200, step.headers);
  };
}

{
  const seen = [];
  const steps = [
    {path: '/api/v1/device', body: device()},
    {path: '/api/v1/state', body: state()}
  ];
  const session = new NetworkDeviceSession({baseUrl: 'http://coffeeroast-test.local/ignored?q=1', fetchImpl: scriptedFetch(steps, seen)});
  let updateSeen = false;
  session.addEventListener('update', event => { updateSeen = event.detail.mode === 'standalone-device'; });
  const snapshot = await session.connect();
  ok(snapshot.connected && snapshot.state.state === 'READY' && updateSeen, 'Gerätezustand ist Source of Truth');
  ok(!('setHeater' in session) && !('setFan' in session) && !('applyOutputs' in session), 'Standalone-Session besitzt keine direkten Ausgänge');
  session.disconnect();
  ok(!session.connected && seen.length === 2, 'Trennen sendet keinen Stop- oder Ausgangsbefehl');
}

{
  const token = 'a'.repeat(64), lease = '0123456789abcdef';
  const seen = [];
  const steps = [
    {path: '/api/v1/auth/exchange', method: 'POST', body: {token}, inspect: options => {
      ok(options.headers['X-Client-Id'] === 'web-client' && options.headers['X-Pairing-Code'] === 'b'.repeat(32), 'Pairingheader');
      ok(!options.headers.Authorization, 'Pairing sendet kein erfundenes Bearer-Token');
    }},
    {path: '/api/v1/control/lease', method: 'POST', body: {lease}, inspect: options => {
      ok(options.headers.Authorization === `Bearer ${token}` && options.headers['X-Client-Id'] === 'web-client', 'gebundene Authentifizierung');
    }},
    {path: '/api/v1/control/start', method: 'POST', body: {ok: true}, inspect: options => {
      ok(options.headers['X-Control-Lease'] === lease && options.headers['X-Request-Id'] === 'req-1', 'Lease und Request-ID');
    }},
    {path: '/api/v1/control/stop', method: 'POST', body: {ok: true}, inspect: options => {
      ok(!('X-Control-Lease' in options.headers), 'Stop bleibt leasefrei');
      ok(options.headers.Authorization === `Bearer ${token}`, 'Stop bleibt authentifiziert');
    }}
  ];
  const session = new NetworkDeviceSession({
    baseUrl: 'http://127.0.0.1/', fetchImpl: scriptedFetch(steps, seen), requestId: () => 'req-1'
  });
  await session.pair('web-client', 'b'.repeat(32));
  await session.control('start');
  await session.control('stop');
  ok(seen.length === 4, 'Start erwirbt Lease; Stop nicht');
}

{
  let rejected = false;
  try {
    new NetworkDeviceSession({baseUrl: 'https://collector.example/', fetchImpl: async () => response({})});
  } catch (error) {
    rejected = error instanceof DeviceSessionError && error.code === 'NON_LOCAL_DEVICE_URL';
  }
  ok(rejected, 'Bearer-Zugangsdaten können nicht an öffentliche Hosts adressiert werden');
}

{
  let rejected = false;
  const session = new NetworkDeviceSession({baseUrl: 'http://127.0.0.1/', fetchImpl: async () => { throw new Error('darf nicht aufgerufen werden'); }});
  try { await session.control('start'); } catch (error) { rejected = error instanceof DeviceSessionError && error.code === 'AUTH_REQUIRED'; }
  ok(rejected, 'Control ohne Pairing wird vor Netzwerkzugriff abgewiesen');
}

{
  const token = 'c'.repeat(64), lease = '1123456789abcdef';
  const steps = [
    {path: '/api/v1/calibration', body: calibrationStatus(), inspect: options => {
      ok(options.headers.Authorization === `Bearer ${token}`, 'Kalibrierungsstatus ist authentifiziert');
    }},
    {path: '/api/v1/control/lease', method: 'POST', body: {lease}},
    {path: '/api/v1/calibration/start', method: 'POST', body: {ok: true}, inspect: options => {
      ok(options.headers['X-Control-Lease'] === lease, 'Kalibrierung ist lease-gebunden');
      ok(options.headers['X-Request-Id'] === 'cal-1', 'Kalibrierung hat Request-ID');
      ok(options.headers['X-Calibration-Confirm'] === 'true' &&
         options.headers['X-Roaster-Empty'] === 'true' &&
         options.headers['X-Ventilation-Ready'] === 'true' &&
         options.headers['X-Emergency-Stop-Reachable'] === 'true',
         'alle Safety-Bestätigungen werden explizit gesendet');
      ok(options.headers['X-Calibration-Mode'] === 'fan-only',
         'kalter Lüftertest ist der sichere Standardmodus');
    }}
  ];
  const session = new NetworkDeviceSession({
    baseUrl: 'http://127.0.0.1/', fetchImpl: scriptedFetch(steps), requestId: () => 'cal-1'
  });
  session.setCredentials('cal-client', token);
  const status = await session.getCalibration();
  ok(status.phase === 'IDLE' && Object.isFrozen(status.report.suggestedPid),
     'Kalibrierungsstatus wird validiert und eingefroren');
  await session.startCalibration({
    operatorConfirmed: true, roasterPreparedEmpty: true,
    ventilationReady: true, emergencyStopReachable: true
  });
}

{
  const session = new NetworkDeviceSession({
    baseUrl: 'http://127.0.0.1/',
    fetchImpl: async () => { throw new Error('darf bei fehlender Bestätigung nicht aufgerufen werden'); }
  });
  session.setCredentials('cal-client', 'd'.repeat(64));
  let rejected = false;
  try {
    await session.startCalibration({operatorConfirmed: true});
  } catch (error) {
    rejected = error instanceof DeviceSessionError && error.code === 'CALIBRATION_CONFIRMATION_REQUIRED';
  }
  ok(rejected, 'unvollständige Kalibrierungsbestätigung wird lokal abgewiesen');
}

{
  const session = new NetworkDeviceSession({
    baseUrl: 'http://127.0.0.1/',
    fetchImpl: async () => { throw new Error('ungültiger Kalibriermodus darf nicht gesendet werden'); }
  });
  session.setCredentials('cal-client', 'd'.repeat(64));
  let rejected = false;
  try {
    await session.startCalibration({
      operatorConfirmed: true, roasterPreparedEmpty: true,
      ventilationReady: true, emergencyStopReachable: true
    }, 'automatic-hot-test');
  } catch (error) {
    rejected = error instanceof DeviceSessionError && error.code === 'INVALID_CALIBRATION_MODE';
  }
  ok(rejected, 'unbekannter Kalibriermodus wird lokal fail-closed abgewiesen');
}

{
  const token = 'f'.repeat(64), lease = '2123456789abcdef';
  const steps = [
    {path: '/api/v1/mqtt', body: {enabled: false, bridgeEnabled: false, connected: false,
      persistencePending: false, remoteStartEnabled: false, hasPassword: false,
      brokerUri: '', username: '', discoveryPrefix: 'homeassistant'}},
    {path: '/api/v1/control/lease', method: 'POST', body: {lease}},
    {path: '/api/v1/mqtt', method: 'PUT', body: {ok: true, remoteStartEnabled: false}, inspect: options => {
      ok(options.headers['X-Control-Lease'] === lease && options.headers['X-Request-Id'] === 'mqtt-1',
         'MQTT-Konfiguration ist lease- und request-gebunden');
      ok(options.headers['X-MQTT-Broker'] === 'mqtts://homeassistant.local:8883' &&
         options.headers['X-MQTT-Password'] === 'private passphrase' &&
         options.headers['X-MQTT-Clear-Password'] === 'false',
         'MQTT-Konfiguration überträgt explizite begrenzte Header');
    }}
  ];
  const session = new NetworkDeviceSession({
    baseUrl: 'http://127.0.0.1/', fetchImpl: scriptedFetch(steps), requestId: () => 'mqtt-1'
  });
  session.setCredentials('mqtt-client', token);
  const status = await session.getMqttStatus();
  ok(Object.isFrozen(status) && status.remoteStartEnabled === false && !('password' in status),
     'MQTT-Status bleibt publish-only und geheimnisfrei');
  await session.configureMqtt({enabled: true, brokerUri: 'mqtts://homeassistant.local:8883',
    username: 'coffee_user', password: 'private passphrase', discoveryPrefix: 'homeassistant'});
}

{
  const session = new NetworkDeviceSession({baseUrl: 'http://127.0.0.1/',
    fetchImpl: async () => { throw new Error('öffentlicher MQTT-Broker darf nicht angefragt werden'); }});
  session.setCredentials('mqtt-client', '1'.repeat(64));
  let rejected = false;
  try { await session.configureMqtt({enabled: true, brokerUri: 'mqtts://broker.example:8883'}); }
  catch (error) { rejected = error instanceof DeviceSessionError && error.code === 'INVALID_MQTT_CONFIG'; }
  ok(rejected, 'öffentliche MQTT-Broker werden vor Netzwerkzugriff abgewiesen');
}

{
  const token = 'e'.repeat(64), lease = '3123456789abcdef';
  const image = new Blob([new Uint8Array(1024)], {type: 'application/octet-stream'});
  const manifest = {
    schemaVersion: 1,
    hardwareId: 'CoffeeRoast-RevA2-ESP32-S3-WROOM-1-N8R8',
    firmwareVersion: '2.1.0', protocolVersion: 5,
    signedImageSize: 1024, signatureSize: 512,
    signedImageSha256: 'a'.repeat(64),
    manifestSignature: btoa('12345678'), algorithm: 'ECDSA-P256-SHA256'
  };
  const steps = [
    {path: '/api/v1/ota', body: {active: false, complete: false, expectedBytes: 0,
      writtenBytes: 0, progressPermille: 0, policyError: 'NONE', installError: 'NONE'}},
    {path: '/api/v1/control/lease', method: 'POST', body: {lease}},
    {path: '/api/v1/ota', method: 'POST', body: {accepted: true, rebootPending: true}, inspect: options => {
      ok(options.body instanceof FormData, 'OTA wird als Multipart-Upload übertragen');
      ok(options.headers['X-Control-Lease'] === lease && options.headers['X-Request-Id'] === 'ota-1',
         'OTA ist lease- und request-gebunden');
      ok(options.headers['X-OTA-Hardware'] === manifest.hardwareId &&
         options.headers['X-OTA-Image-SHA256'] === manifest.signedImageSha256 &&
         options.headers['X-OTA-Manifest-Signature'] === manifest.manifestSignature,
         'OTA bindet Hardware, Image-Digest und Manifest-Signatur');
    }}
  ];
  const session = new NetworkDeviceSession({
    baseUrl: 'http://127.0.0.1/', fetchImpl: scriptedFetch(steps), requestId: () => 'ota-1'
  });
  session.setCredentials('ota-client', token);
  const status = await session.getOtaStatus();
  ok(Object.isFrozen(status) && status.progressPermille === 0, 'OTA-Status wird validiert');
  await session.installOta(manifest, image);
}

{
  const steps = [];
  for (let page = 0; page < 4; page += 1) {
    const first = page * 4 + 1;
    steps.push({
      path: `/api/v1/telemetry?afterSeq=${page * 4}`,
      body: {samples: [sample(first), sample(first + 1), sample(first + 2), sample(first + 3)], more: true}
    });
  }
  const session = new NetworkDeviceSession({baseUrl: 'http://127.0.0.1/', fetchImpl: scriptedFetch(steps)});
  const result = await session.catchUpTelemetry();
  ok(result.pages === 4 && result.more && result.lastSequence === 16, 'Catch-up ist auf vier Seiten begrenzt');
  ok(session.history.length === 16, 'Telemetrie wird kanonisch nach Sequenz übernommen');
}

{
  const steps = [
    {path: '/api/v1/device', body: device()},
    {path: '/api/v1/state', body: state({state: 'browser-pid-running'})}
  ];
  const session = new NetworkDeviceSession({baseUrl: 'http://127.0.0.1/', fetchImpl: scriptedFetch(steps)});
  let rejected = false;
  try { await session.connect(); } catch (error) { rejected = error.code === 'INVALID_STATE'; }
  ok(rejected, 'Unbekannter/browserseitiger Zustand wird nicht als Gerätezustand akzeptiert');
}

{
  const token = '9'.repeat(64);
  const makeRecipe = index => ({id: `recipe-${String(index).padStart(2, '0')}`, revision: 20260802,
    pointCount: 100, durationMs: 600000, active: index === 3});
  const steps = [
    {path: '/api/v1/recipes?offset=0', body: {healthy: true, count: 18, limit: 32, offset: 0,
      recipes: Array.from({length: 8}, (_, index) => makeRecipe(index)), more: true, nextOffset: 8}},
    {path: '/api/v1/recipes?offset=8', body: {healthy: true, count: 18, limit: 32, offset: 8,
      recipes: Array.from({length: 8}, (_, index) => makeRecipe(index + 8)), more: true, nextOffset: 16}},
    {path: '/api/v1/recipes?offset=16', body: {healthy: true, count: 18, limit: 32, offset: 16,
      recipes: Array.from({length: 2}, (_, index) => makeRecipe(index + 16)), more: false, nextOffset: 18}}
  ];
  const session = new NetworkDeviceSession({baseUrl: 'http://127.0.0.1/', fetchImpl: scriptedFetch(steps)});
  session.setCredentials('recipe-client', token);
  const result = await session.listRecipes();
  ok(result.recipes.length === 18 && result.recipes[3].active && result.more === false,
     'alle paginierten Geräterezeptseiten werden zu einer Liste zusammengeführt');
}

const source = await readFile(new URL('../src/device-session.js', import.meta.url), 'utf8');
ok(!/\b(?:setHeater|setFan|applyOutputs|PidController)\b/.test(source), 'Network-Session kann keinen Browser-PID oder direkte Ausgänge einschleusen');
ok(/Disconnecting[\s\S]*must never alter outputs/.test(source), 'Autonome Trennsemantik ist dokumentiert');
const appSource = await readFile(new URL('../src/app.js', import.meta.url), 'utf8');
ok(!appSource.includes('./device-session.js') && !appSource.includes('DEVICE_TOKEN_KEY'),
   'Die öffentliche Wartungsseite lädt keine tokenfähige Standalone-Steuersession');
const indexSource = await readFile(new URL('../index.html', import.meta.url), 'utf8');
ok(indexSource.includes('src/firmware-installer.js') &&
   !indexSource.includes('assets/vendor/esp-web-tools-10.4.0/install-button.js') &&
   !indexSource.includes('unpkg.com/esp-web-tools'),
   'Der gepatchte lokale Software-Bootloader-Installer wird ohne mutable CDN-Ausführung geladen');

console.log('CoffeeRoast Standalone DeviceSession: OK');
