import {openRoasterView} from './usb-view-handoff.js?v=fan-settings234';
import {releaseForRoaster} from './usb-page-handoff.js';
import {writeMachineConfiguration, configMatches} from './temperature-config.js';
import {ConfigSerialTransport} from './config-serial.js?v=usb-read-recovery1';
import {reportDiagnostic} from './diagnostics.js?v=20260830-telemetry1';
import {wifiHttpUrl} from './wifi-address.js?v=20260830-wifi-address1';

const $ = id => document.getElementById(id);
let transport = null;
let schema = null;
let values = null;
let toastTimer = 0;
let wifiNetworks = [];

const optionLabels = Object.freeze({
  'pwm-open-loop': 'Direktes PWM-Signal',
  'esc-servo-pwm-open-loop': 'ESC über RC-Servo-PWM (1–2 ms)'
});
const sharedFanSettingKeys = new Set(['fanControlMode', 'startFanPercent', 'calibrationMass', 'calibrationFan', 'minimumFanPercent', 'fallbackFanPercent', 'fanLimitPercent']);

function setMessage(node, text, type = '') {
  node.textContent = text;
  node.className = `message${type ? ` ${type}` : ''}`;
}

function toast(text, error = false) {
  clearTimeout(toastTimer);
  const node = $('toast');
  node.textContent = text;
  node.style.background = error ? 'var(--danger)' : 'var(--text)';
  node.hidden = false;
  toastTimer = setTimeout(() => { node.hidden = true; }, 4200);
}

function parseKind(line, kind) {
  try {
    const payload = JSON.parse(line);
    return payload?.kind === kind ? payload : null;
  } catch { return null; }
}

async function requestJson(command, kind, timeout = 3000) {
  const line = await transport.request(command, candidate => Boolean(parseKind(candidate, kind)), timeout);
  return JSON.parse(line);
}

async function loadFirmwareManifest() {
  if (document.getElementById('firmwareVersionSelect')) return;
  try {
    const response = await fetch('firmware/manifest-current.json', {cache: 'no-store'});
    if (!response.ok) throw new Error(`HTTP ${response.status}`);
    const manifest = await response.json();
    $('firmwareName').textContent = manifest.name || 'CoffeeRoast Firmware';
    $('firmwareVersion').textContent = manifest.version ? `Version ${manifest.version}` : 'Installationspaket bereit';
  } catch (error) {
    $('firmwareVersion').textContent = 'Manifest konnte nicht gelesen werden';
    setMessage($('firmwareStatus'), `Firmwarepaket nicht verfügbar: ${error.message}`, 'error');
  }
}

function setConnected(connected) {
  $('connectionState').textContent = connected ? transport.portName : 'Nicht verbunden';
  $('connectionState').classList.toggle('connected', connected);
  $('connectButton').textContent = connected ? 'Verbindung trennen' : 'Controller verbinden';
  $('configEmpty').hidden = connected;
  $('configForm').hidden = !connected;
  for (const id of ['wifiScanButton', 'wifiNetworkSelect', 'wifiSsid', 'wifiPassphrase', 'wifiSaveButton']) $(id).disabled = !connected;
  if (!connected) $('wifiState').textContent = 'Controller verbinden';
}

async function connect(portOrRequest = true) {
  if (transport?.connected) return disconnect();
  reportDiagnostic('config.connect.start', {stage: portOrRequest === true ? 'manual' : 'post-flash'});
  $('connectButton').disabled = true;
  $('connectionState').textContent = 'Verbindung wird hergestellt …';
  try {
    transport = new ConfigSerialTransport(message => reportDiagnostic('serial.read.error', {message}));
    await transport.connect(portOrRequest);
    setConnected(true);
    await reloadConfiguration();
    await loadWifiStatus().catch(error => {
      reportDiagnostic('wifi.status.error', {errorName: error?.name || 'Error', errorMessage: error?.message || String(error)});
      setMessage($('wifiStatus'), `WLAN-Status nicht verfügbar: ${error.message}`, 'error');
    });
    toast('Controller verbunden. Konfiguration geladen.');
    reportDiagnostic('config.connect.success', {connected: true});
    return true;
  } catch (error) {
    if (transport?.connected) await transport.disconnect();
    transport = null;
    setConnected(false);
    toast(error.message, true);
    reportDiagnostic('config.connect.error', {connected: false, errorName: error?.name || 'Error', errorMessage: error?.message || String(error)});
    return false;
  } finally {
    $('connectButton').disabled = false;
  }
}

async function disconnect() {
  $('connectButton').disabled = true;
  try { await transport?.disconnect(); } finally {
    transport = null;
    schema = null;
    values = null;
    $('configGroups').replaceChildren();
    setConnected(false);
    setMessage($('configStatus'), '');
    setMessage($('escResult'), 'Noch nicht geprüft.');
    wifiNetworks = [];
    renderWifiNetworks([]);
    $('wifiSsid').value = '';
    $('wifiPassphrase').value = '';
    setMessage($('wifiStatus'), 'Controller verbinden, um WLAN zu suchen.');
    renderWifiReachability(null);
    $('connectButton').disabled = false;
  }
}

async function reloadConfiguration() {
  setMessage($('configStatus'), 'Konfiguration wird gelesen …');
  try {
    const nextSchema = await requestJson('config schema', 'config.schema', 4000);
    const nextValues = await requestJson('config read', 'config.values', 4000);
    if (nextSchema.schemaVersion !== nextValues.schemaVersion) throw new Error('Schema und Werte haben unterschiedliche Versionen.');
    schema = nextSchema;
    values = nextValues.values;
    renderConfiguration();
    setMessage($('configStatus'), 'Einstellungen geladen.', 'success');
  } catch (error) {
    setMessage($('configStatus'), `Konfiguration konnte nicht gelesen werden: ${error.message}`, 'error');
    throw error;
  }
}

async function restorePostFlashConfiguration(backup) {
  if (!backup || backup.format !== 'coffeeroast-recoverable-config') return;
  if (backup.schemaVersion !== schema?.schemaVersion) {
    throw new Error('Gesicherte Konfiguration gehört zu einem inkompatiblen Schema.');
  }
  if (JSON.stringify(values) === JSON.stringify(backup.values)) {
    reportDiagnostic('flash.config-restore.readback', {restored: false, unchanged: true});
    return;
  }
  setMessage($('firmwareStatus'), 'Gesicherte Maschinenkonfiguration wird wiederhergestellt …');
  const response = await writeMachineConfiguration(requestJson, backup.values);
  if (!response.ok) throw new Error(response.code || 'Wiederherstellung der Maschinenkonfiguration abgelehnt.');
  await reloadConfiguration();
  if (!configMatches(values, backup.values)) throw new Error('Wiederherstellung der Maschinenkonfiguration konnte nicht verifiziert werden.');
  reportDiagnostic('flash.config-restore.success', {schemaVersion: backup.schemaVersion, revision: response.revision});
}

function renderConfiguration() {
  const host = $('configGroups');
  host.replaceChildren();
  const remaining = (schema.groups || []).flatMap(group => group.settings || []);
  const sections = [
    ['Temperaturmessung', ['temperatureFactor']],
    ['PID-Regelung', ['pidKp', 'pidKi', 'pidKd', 'pidFutureMs']],
    ['Erweiterte PID-Einstellungen', ['pidDerivativeFilter', 'pidIntegralMin', 'pidIntegralMax'], true],
  ];
  const used = new Set();
  for (const [label, keys, collapsed] of sections) {
    const settings = keys.map(key => remaining.find(setting => setting.key === key)).filter(setting => setting && !sharedFanSettingKeys.has(setting.key));
    if (!settings.length) continue;
    const section = document.createElement(collapsed ? 'details' : 'section');
    section.className = 'config-group';
    const title = document.createElement(collapsed ? 'summary' : 'h3');
    title.textContent = label;
    const grid = document.createElement('div'); grid.className = 'field-grid';
    for (const setting of settings) { grid.append(buildField(setting)); used.add(setting.key); }
    section.append(title, grid); host.append(section);
  }
  // New firmware fields remain editable rather than disappearing from a fixed allowlist.
  for (const group of schema.groups || []) {
    const settings = (group.settings || []).filter(setting => !used.has(setting.key) && !sharedFanSettingKeys.has(setting.key));
    if (!settings.length) continue;
    const section = document.createElement('section'); section.className = 'config-group';
    const title = document.createElement('h3'); title.textContent = group.label;
    const grid = document.createElement('div'); grid.className = 'field-grid';
    for (const setting of settings) grid.append(buildField(setting));
    section.append(title, grid); host.append(section);
  }
}


function buildField(setting) {
  const wrapper = document.createElement('div');
  wrapper.className = 'field';
  const label = document.createElement('label');
  label.htmlFor = `config-${setting.key}`;
  label.textContent = setting.label;
  let input;
  if (setting.type === 'enum') {
    input = document.createElement('select');
    for (const value of setting.options || []) {
      const option = document.createElement('option');
      option.value = value;
      option.textContent = optionLabels[value] || value;
      input.append(option);
    }
  } else {
    input = document.createElement('input');
    input.type = 'number';
    if (Number.isFinite(setting.min)) input.min = String(setting.min);
    if (Number.isFinite(setting.max)) input.max = String(setting.max);
    // Older firmware advertises 0.01 for PID floats; it is not a storage limit.
    const finePid = ['pidKp', 'pidKi', 'pidKd', 'pidDerivativeFilter'].includes(setting.key);
    if (finePid) input.step = String(Number.isFinite(setting.step) ? Math.min(setting.step, 0.001) : 0.001);
    else if (Number.isFinite(setting.step)) input.step = String(setting.step);
    input.inputMode = 'decimal';
  }
  input.id = `config-${setting.key}`;
  input.name = setting.key;
  input.value = values?.[setting.key] ?? '';
  input.dataset.type = setting.type;

  label.append(input);
  wrapper.append(label);
  if (setting.key === 'temperatureFactor') {
    const preview = document.createElement('output');
    preview.className = 'temperature-reference-preview';
    preview.setAttribute('aria-live', 'polite');
    const render = () => {
      const factor = input.valueAsNumber;
      preview.textContent = Number.isFinite(factor) && input.checkValidity()
        ? `190 °C → ${(20 + factor * (190 - 20)).toFixed(2)} °C · Faktor ${factor.toFixed(3)}`
        : 'Gültigen Faktor eingeben (1,000–1,500).';
    };
    input.addEventListener('input', render);
    render(); wrapper.append(preview);
  }
  if (setting.unit) {
    const help = document.createElement('small');
    help.textContent = `Einheit: ${setting.unit}`;
    wrapper.append(help);
  }
  return wrapper;
}

function collectValues() {
  if (!schema) throw new Error('Kein Konfigurationsschema geladen.');
  const result = {};
  for (const group of schema.groups || []) {
    for (const setting of group.settings || []) {
      if (sharedFanSettingKeys.has(setting.key)) continue;
      const input = $(`config-${setting.key}`);
      if (!input || !input.checkValidity()) throw new Error(`${setting.label}: Wert außerhalb des zulässigen Bereichs.`);
      const value = setting.type === 'number' ? input.valueAsNumber : input.value;
      if (setting.type === 'number' && !Number.isFinite(value)) throw new Error(`${setting.label}: Zahl fehlt.`);
      result[setting.key] = value;
    }
  }
  if (result.minimumFanPercent > result.startFanPercent) throw new Error('Der Mindestwert darf nicht über Startwert/Obergrenze liegen.');
  if (result.fallbackFanPercent > result.startFanPercent) throw new Error('Der Fallback-Wert darf nicht über Startwert/Obergrenze liegen.');
  if (result.pidIntegralMin >= result.pidIntegralMax) throw new Error('Die untere Integralgrenze muss kleiner als die obere sein.');
  return result;
}

async function saveConfiguration(event) {
  event.preventDefault();
  const button = $('saveButton');
  button.disabled = true;
  try {
    const next = collectValues();
    setMessage($('configStatus'), 'Konfiguration wird sicher gespeichert …');
    const response = await writeMachineConfiguration(requestJson, next);
    if (!response.ok) throw new Error(response.code || 'Speichern abgelehnt');
    await reloadConfiguration();
    toast('Einstellungen gespeichert.');
  } catch (error) {
    setMessage($('configStatus'), `Speichern fehlgeschlagen: ${error.message}`, 'error');
    toast(error.message, true);
  } finally { button.disabled = false; }
}

async function probeEsc() {
  const button = $('probeEscButton');
  button.disabled = true;
  setMessage($('escResult'), 'ESC-Schnittstelle wird geprüft …');
  try {
    const result = await requestJson('esc probe', 'esc.identity', 3000);
    if (result.supported) {
      setMessage($('escResult'), `ESC erkannt. Fähigkeiten: ${(result.capabilities || []).join(', ') || 'keine Angaben'}.`, 'success');
    } else if (result.reason === 'RC_SERVO_PWM_ONLY') {
      setMessage($('escResult'), 'RC-Servo-PWM erkannt. Der ESC hat keine lesbare Datenschnittstelle; Ansteuerungsart und Grenzwerte werden oben unter „Lüfter & ESC“ eingestellt.', 'success');
    } else {
      setMessage($('escResult'), `ESC-Konfiguration nicht verfügbar: ${result.reason || 'unbekannter Grund'}.`, 'error');
    }
  } catch (error) { setMessage($('escResult'), `ESC-Prüfung fehlgeschlagen: ${error.message}`, 'error'); }
  finally { button.disabled = false; }
}

function exportConfiguration() {
  try {
    const payload = {format: 'coffeeroast-machine-config', schemaVersion: schema.schemaVersion, exportedAt: new Date().toISOString(), values: collectValues()};
    const blob = new Blob([JSON.stringify(payload, null, 2)], {type: 'application/json'});
    const link = document.createElement('a');
    link.href = URL.createObjectURL(blob);
    link.download = `coffeeroast-config-schema${schema.schemaVersion}.json`;
    link.click();
    setTimeout(() => URL.revokeObjectURL(link.href), 0);
  } catch (error) { toast(error.message, true); }
}

async function importConfiguration(event) {
  const file = event.target.files?.[0];
  event.target.value = '';
  if (!file) return;
  try {
    const payload = JSON.parse(await file.text());
    if (payload.format !== 'coffeeroast-machine-config' || payload.schemaVersion !== schema.schemaVersion || !payload.values) throw new Error('Datei passt nicht zum geladenen Konfigurationsschema.');
    for (const group of schema.groups || []) for (const setting of group.settings || []) {
      if (!(setting.key in payload.values)) throw new Error(`Wert ${setting.key} fehlt.`);
      $(`config-${setting.key}`).value = payload.values[setting.key];
    }
    collectValues();
    setMessage($('configStatus'), 'Import geladen. Erst „Im Controller speichern“ schreibt die Werte.', 'success');
    toast('Konfiguration in das Formular geladen.');
  } catch (error) { toast(`Import fehlgeschlagen: ${error.message}`, true); }
}

function parseJson(line) {
  try { return JSON.parse(line); } catch { return null; }
}

async function loadWifiStatus() {
  const line = await transport.request('wifi.status', candidate => {
    const payload = parseJson(candidate);
    return typeof payload?.wifiState === 'string' && 'wifiConfigured' in payload;
  }, 4000);
  const status = JSON.parse(line);
  const labels = {connected: 'Verbunden', testing: 'Verbindung wird geprüft …', disconnected: 'Gespeichert, nicht verbunden', unconfigured: 'Nicht konfiguriert'};
  $('wifiState').textContent = labels[status.wifiState] || status.wifiState;
  const detail = status.wifiConfigured
    ? `${status.wifiSsid || 'WLAN gespeichert'}${status.wifiIp ? ` · ${status.wifiIp}` : ''}`
    : 'Noch kein WLAN gespeichert.';
  setMessage($('wifiStatus'), detail, status.wifiState === 'connected' ? 'success' : '');
  renderWifiReachability(status);
  return status;
}

function renderWifiReachability(status) {
  const host = $('wifiReachability');
  const link = $('wifiAddressLink');
  const url = status?.wifiState === 'connected' ? wifiHttpUrl(status.wifiIp) : null;
  host.hidden = !url;
  if (!url) {
    link.removeAttribute('href');
    link.textContent = '';
    return;
  }
  link.href = url;
  link.textContent = url;
}

function renderWifiNetworks(networks) {
  const select = $('wifiNetworkSelect');
  select.replaceChildren(new Option('Manuell eingeben', ''));
  networks.forEach((network, index) => {
    select.append(new Option(`${network.ssid} · ${network.rssiDbm} dBm · ${network.encrypted ? 'geschützt' : 'offen'}`, String(index)));
  });
  select.value = '';
}

function selectWifiNetwork() {
  const index = $('wifiNetworkSelect').value;
  const network = index === '' ? null : wifiNetworks[Number(index)];
  if (network) $('wifiSsid').value = network.ssid;
  $('wifiPassphrase').required = Boolean(network?.encrypted);
  $('wifiSecurity').textContent = network
    ? (network.encrypted ? 'Geschütztes Netzwerk: Passwort erforderlich.' : 'Offenes Netzwerk: Passwort leer lassen.')
    : 'Für versteckte oder offene Netze kann das Passwort leer bleiben.';
}

async function scanWifi() {
  const button = $('wifiScanButton');
  button.disabled = true;
  setMessage($('wifiStatus'), 'WLAN-Umgebung wird durchsucht …');
  try {
    const line = await transport.request('wifi.scan', candidate => {
      const payload = parseJson(candidate);
      return payload?.code === 'WIFI_SCAN_RESULTS' || payload?.ok === false;
    }, 25000);
    const result = JSON.parse(line);
    if (!result.ok) throw new Error(result.code || 'WLAN-Suche abgelehnt');
    const unique = new Map();
    for (const network of result.networks || []) {
      if (typeof network.ssid !== 'string' || !network.ssid || !Number.isFinite(network.rssiDbm)) continue;
      const previous = unique.get(network.ssid);
      if (!previous || network.rssiDbm > previous.rssiDbm) unique.set(network.ssid, {ssid: network.ssid, rssiDbm: network.rssiDbm, encrypted: Boolean(network.encrypted)});
    }
    wifiNetworks = [...unique.values()].sort((a, b) => b.rssiDbm - a.rssiDbm);
    renderWifiNetworks(wifiNetworks);
    setMessage($('wifiStatus'), `${wifiNetworks.length} WLAN${wifiNetworks.length === 1 ? '' : 's'} gefunden.`, 'success');
    reportDiagnostic('wifi.scan.success', {state: 'complete'});
  } catch (error) {
    reportDiagnostic('wifi.scan.error', {errorName: error?.name || 'Error', errorMessage: error?.message || String(error)});
    setMessage($('wifiStatus'), `WLAN-Suche fehlgeschlagen: ${error.message}`, 'error');
  } finally { button.disabled = !transport?.connected; }
}

function quoteWifiField(value) {
  if (/[\u0000-\u001f\u007f]/.test(value)) throw new Error('WLAN-Name oder Passwort enthält unzulässige Steuerzeichen.');
  return `"${value.replaceAll('\\', '\\\\').replaceAll('"', '\\"')}"`;
}

async function saveWifi(event) {
  event.preventDefault();
  const button = $('wifiSaveButton');
  const ssid = $('wifiSsid').value.trim();
  let passphrase = $('wifiPassphrase').value;
  try {
    const ssidBytes = new TextEncoder().encode(ssid).length;
    const passwordBytes = new TextEncoder().encode(passphrase).length;
    if (!ssid || ssidBytes > 32) throw new Error('Der WLAN-Name muss 1 bis 32 Byte lang sein.');
    if ($('wifiPassphrase').required && !passphrase) throw new Error('Für dieses geschützte WLAN ist ein Passwort erforderlich.');
    if (passphrase && !((passwordBytes >= 8 && passwordBytes <= 63) || (passwordBytes === 64 && /^[0-9a-f]+$/i.test(passphrase)))) {
      throw new Error('Das WLAN-Passwort muss 8–63 Byte oder ein 64-stelliger Hex-PSK sein.');
    }
    button.disabled = true;
    let command = `wifi.set ${quoteWifiField(ssid)} ${quoteWifiField(passphrase)}`;
    $('wifiPassphrase').value = '';
    passphrase = '';
    setMessage($('wifiStatus'), 'WLAN wird geprüft. Gespeichert wird erst nach erfolgreicher Verbindung …');
    const line = await transport.request(command, candidate => {
      const payload = parseJson(candidate);
      return payload?.event === 'wifi.persistence' || payload?.ok === false;
    }, 45000);
    command = '';
    const result = JSON.parse(line);
    if (!result.ok || result.code !== 'WIFI_CONNECTED') throw new Error(result.code || 'WLAN-Verbindung fehlgeschlagen');
    await loadWifiStatus();
    toast('WLAN erfolgreich geprüft und gespeichert.');
    reportDiagnostic('wifi.save.success', {state: 'connected'});
  } catch (error) {
    $('wifiPassphrase').value = '';
    setMessage($('wifiStatus'), `WLAN konnte nicht gespeichert werden: ${error.message}`, 'error');
    toast(error.message, true);
    reportDiagnostic('wifi.save.error', {errorName: error?.name || 'Error', errorMessage: error?.message || String(error)});
  } finally {
    passphrase = '';
    button.disabled = !transport?.connected;
  }
}

function toggleTheme() {
  const theme = document.documentElement.dataset.theme === 'light' ? 'dark' : 'light';
  document.documentElement.dataset.theme = theme;
  localStorage.setItem('coffeeRoast.configTheme', theme);
  $('themeButton').textContent = theme === 'light' ? 'Dunkel' : 'Hell';
}

function bind() {
  reportDiagnostic('portal.loaded');
  $('browserHint').hidden = ConfigSerialTransport.isSupported();
  $('themeButton').textContent = document.documentElement.dataset.theme === 'light' ? 'Dunkel' : 'Hell';
  $('themeButton').addEventListener('click', toggleTheme);
  $('connectButton').addEventListener('click', () => connect());
  $('configForm').addEventListener('submit', saveConfiguration);
  $('reloadButton').addEventListener('click', () => reloadConfiguration().catch(error => toast(error.message, true)));
  $('probeEscButton').addEventListener('click', probeEsc);
  $('wifiScanButton').addEventListener('click', scanWifi);
  $('wifiNetworkSelect').addEventListener('change', selectWifiNetwork);
  $('wifiForm').addEventListener('submit', saveWifi);
  $('exportButton').addEventListener('click', exportConfiguration);
  $('importButton').addEventListener('click', () => $('importInput').click());
  $('importInput').addEventListener('change', importConfiguration);
  $('firmwareFlashButton').addEventListener('click', () => {
    reportDiagnostic('flash.clicked');
    setMessage($('firmwareStatus'), 'Firmwareinstallation geöffnet. Den Anweisungen des Flashers folgen.');
  });
  $('firmwareInstaller').addEventListener('installer-status', event => {
    setMessage($('firmwareStatus'), event.detail.message, event.detail.level || 'info');
  });
  $('firmwareInstaller').addEventListener('installer-ready', event => {
    reportDiagnostic('postflash.handoff.ready', {connected: true});
    setMessage($('firmwareStatus'), 'Firmware installiert. Controller wird direkt für die Konfiguration verbunden …', 'success');
    connect(event.detail.port).then(async connected => {
      if (connected) {
        try {
          await restorePostFlashConfiguration(event.detail.configBackup);
          setMessage($('firmwareStatus'), 'Firmware installiert und Konfiguration geprüft/wiederhergestellt.', 'success');
        } catch (error) {
          setMessage($('firmwareStatus'), `Firmware installiert, Konfiguration konnte nicht wiederhergestellt werden: ${error.message}`, 'error');
        }
        document.querySelector('.config-module')?.scrollIntoView({behavior: 'smooth', block: 'start'});
      } else {
        setMessage($('firmwareStatus'), 'Firmware installiert, aber der Controller antwortet nach dem Neustart nicht.', 'error');
      }
    });
  });
  navigator.serial?.addEventListener('disconnect', event => {
    if (transport?.port === event.target) disconnect().then(() => toast('USB-Verbindung getrennt.', true));
  });
  loadFirmwareManifest();
}

bind();

let roasterNavigationPending = false;
document.querySelectorAll('a[href^="roaster.html"]').forEach(link => link.addEventListener('click', async event => {
  if (event.button !== 0 || event.ctrlKey || event.metaKey || event.shiftKey || event.altKey) return;
  event.preventDefault();
  const view = new URL(link.href).searchParams.get('view');
  if (roasterNavigationPending || $('connectButton').disabled) return;
  roasterNavigationPending = true;
  try {
    if (transport?.connected) {
      await transport.operationQueue;
      await openRoasterView(() => { const owned = transport; transport = null; return owned; }, {view});
      return;
    }
    await releaseForRoaster({transport, disconnect, storage: sessionStorage});
    location.assign(view === 'system' ? 'roaster.html?view=system' : 'roaster.html');
  } catch (error) {
    toast('Seitenwechsel nicht möglich: ' + error.message, true);
    roasterNavigationPending = false;
  }
}));
