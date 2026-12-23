import {withFlashOperation, flashPreparationError} from './flash-operation-lock.js?v=20260908-lock1';
import {reportDiagnostic} from './diagnostics.js?v=20260830-telemetry1';
import {writeMachineConfiguration, configMatches} from './temperature-config.js';
import {ConfigSerialTransport} from './config-serial.js?v=usb-read-recovery1';

const TARGET_FILTER = {usbVendorId: 0x303a, usbProductId: 0x1001};
const VENDOR_ROOT = '../assets/vendor/esp-web-tools-10.4.0-completion3/';
const wait = milliseconds => new Promise(resolve => setTimeout(resolve, milliseconds));

function emitStatus(host, message, level = 'info') {
  reportDiagnostic(level === 'error' ? 'flash.error' : 'flash.status', {message, level});
  host.dispatchEvent(new CustomEvent('installer-status', {
    bubbles: true,
    detail: {message, level}
  }));
}

function isTargetPort(port) {
  const info = port?.getInfo?.() || {};
  return info.usbVendorId === TARGET_FILTER.usbVendorId &&
      info.usbProductId === TARGET_FILTER.usbProductId;
}

export function manifestDestroysPersistence(manifest) {
  return manifest?.new_install_prompt_erase === true ||
    (manifest?.builds || []).some(build => (build.parts || []).some(part => Number(part.offset) === 0));
}

const FLASH_BYTES = 8 * 1024 * 1024;
const PRESERVED_PARTITIONS = new Set(['nvs', 'littlefs', 'spiffs']);
const NEVER_PRESERVE = new Set(['app0', 'app1', 'otadata', 'coredump']);
const DEFAULT_PRESERVATION = {"hardware":"ESP32-S3","flashBytes":8388608,"oldLayout":[{"name":"nvs","offset":36864,"size":20480,"preserve":true},{"name":"otadata","offset":57344,"size":8192,"preserve":false},{"name":"app0","offset":65536,"size":3342336,"preserve":false},{"name":"app1","offset":3407872,"size":3342336,"preserve":false},{"name":"spiffs","offset":6750208,"size":1572864,"preserve":true},{"name":"coredump","offset":8323072,"size":65536,"preserve":false}],"newLayout":[{"name":"nvs","offset":36864,"size":20480,"preserve":true},{"name":"otadata","offset":57344,"size":8192,"preserve":false},{"name":"app0","offset":65536,"size":3342336,"preserve":false},{"name":"app1","offset":3407872,"size":3342336,"preserve":false},{"name":"spiffs","offset":6750208,"size":1572864,"preserve":true},{"name":"coredump","offset":8323072,"size":65536,"preserve":false}]};


export async function persistRawBackup(rawFlash) {
  if (!globalThis.indexedDB) throw new Error('Für die Flash-Erhaltung ist IndexedDB erforderlich.');
  const db = await new Promise((resolve, reject) => {
    const request = indexedDB.open('coffeeroast-flash-preservation', 1);
    request.onupgradeneeded = () => request.result.createObjectStore('backups', {keyPath: 'id'});
    request.onerror = () => reject(request.error);
    request.onblocked = () => reject(new Error('Flash-Backup-Datenbank ist blockiert. Andere Werkbank-Tabs schließen.'));
    request.onsuccess = () => resolve(request.result);
  });
  try {
    await new Promise((resolve, reject) => {
      const tx = db.transaction('backups', 'readwrite');
      tx.oncomplete = resolve;
      tx.onerror = tx.onabort = () => reject(tx.error || new Error('Flash-Backup konnte nicht gespeichert werden.'));
      tx.objectStore('backups').put({id: 'latest', createdAt: Date.now(), bytes: rawFlash.slice().buffer});
    });
    const stored = await new Promise((resolve, reject) => {
      const request = db.transaction('backups').objectStore('backups').get('latest');
      request.onsuccess = () => resolve(request.result);
      request.onerror = () => reject(request.error);
    });
    const bytes = new Uint8Array(stored?.bytes || 0);
    if (bytes.length !== rawFlash.length || bytes.some((value, i) => value !== rawFlash[i])) {
      throw new Error('Gespeichertes Flash-Backup stimmt nicht mit dem Readback überein.');
    }
  } finally { db.close(); }
}

function sameJson(a, b) { return JSON.stringify(a) === JSON.stringify(b); }

export function parsePartitionTable(flash) {
  const bytes = flash instanceof Uint8Array ? flash : new Uint8Array(flash);
  const entries = [];
  for (let at = 0x8000; at + 32 <= Math.min(bytes.length, 0x9000); at += 32) {
    const magic = bytes[at] | (bytes[at + 1] << 8);
    if (magic === 0xffff || magic === 0xebeb) break;
    if (magic !== 0x50aa) throw new Error('Ungültige ESP32-Partitionstabelle.');
    const view = new DataView(bytes.buffer, bytes.byteOffset + at, 32);
    const nameBytes = bytes.slice(at + 12, at + 28);
    const end = nameBytes.findIndex(value => value === 0 || value === 0xff);
    const name = new TextDecoder().decode(end < 0 ? nameBytes : nameBytes.slice(0, end));
    const offset = view.getUint32(4, true), size = view.getUint32(8, true), flags = view.getUint32(28, true);
    if (!name || !size || offset + size > FLASH_BYTES) throw new Error('Ungültiger ESP32-Partitionseintrag.');
    entries.push({name, type: bytes[at + 2], subtype: bytes[at + 3], offset, size, flags});
  }
  if (!entries.length) throw new Error('ESP32-Partitionstabelle fehlt.');
  if (entries.some((p, i) => entries.slice(i + 1).some(q => p.offset < q.offset + q.size && q.offset < p.offset + p.size))) throw new Error('ESP32-Partitionen überlappen.');
  return entries.sort((a, b) => a.offset - b.offset);
}

function validatedLayout(layout) {
  if (!Array.isArray(layout)) throw new Error('Partitionslayout fehlt.');
  const seen = new Set();
  return layout.map(part => {
    if (!part.name || seen.has(part.name) || !Number.isInteger(part.offset) || !Number.isInteger(part.size) || part.offset < 0 || part.size <= 0 || part.offset + part.size > FLASH_BYTES) throw new Error('Ungültiges Partitionslayout.');
    seen.add(part.name);
    return {name: part.name, type: part.type ?? 0, subtype: part.subtype ?? 0, offset: part.offset, size: part.size, flags: part.flags ?? 0, preserve: part.preserve === true};
  }).sort((a, b) => a.offset - b.offset);
}

export function validatePreservationManifest(manifest, actual = null) {
  // Existing release publishers may emit the legacy manifest. Its only allowed
  // fallback is this pinned S3/8MiB layout, still checked against both real tables.
  const p = manifest?.preservation || (manifest?.builds?.length === 1 &&
    manifest.builds[0].chipFamily === 'ESP32-S3' ? DEFAULT_PRESERVATION : null);
  if (!p || p.hardware !== 'ESP32-S3' || Number(p.flashBytes) !== FLASH_BYTES) {
    throw new Error('Flash-Erhaltung benötigt ein explizit verifiziertes ESP32-S3-8MiB-Manifest.');
  }
  const layout = validatedLayout(p.oldLayout);
  const newLayout = validatedLayout(p.newLayout);
  if (!sameJson(layout, newLayout)) throw new Error('Altes und neues Partitionslayout stimmen nicht exakt überein.');
  if (actual) {
    const oldActual = parsePartitionTable(actual.oldFlash), newActual = parsePartitionTable(actual.newImage);
    const shape = list => list.map(({name, offset, size, flags}) => ({name, offset, size, flags}));
    if (!sameJson(oldActual, newActual)) throw new Error('Die tatsächlichen alten und neuen Partitionstabellen stimmen nicht überein.');
    if (!sameJson(shape(oldActual), shape(layout))) throw new Error('Manifest-Layout stimmt nicht mit der tatsächlichen ESP32-Partitionstabelle überein.');
  }
  for (const part of layout) if (NEVER_PRESERVE.has(part.name) && part.preserve) throw new Error(`Partition ${part.name} darf nicht erhalten werden.`);
  if (layout.some(part => part.preserve && !PRESERVED_PARTITIONS.has(part.name))) throw new Error('Nur nvs und spiffs/LittleFS dürfen erhalten werden.');
  const nvs = layout.find(item => item.name === 'nvs');
  const filesystem = layout.find(item => item.name === 'littlefs' || item.name === 'spiffs');
  if (!nvs || nvs.preserve !== true) throw new Error('Partition nvs ist nicht als zu erhaltend markiert.');
  if (!filesystem || filesystem.preserve !== true) throw new Error('LittleFS-Partition ist nicht als zu erhaltend markiert.');
  return p;
}

export function mergePreservedPartitions(rawFlash, image, preservation) {
  if (rawFlash.length !== FLASH_BYTES) throw new Error('Der Flash-Readback ist nicht exakt 8MiB groß.');
  const candidate = new Uint8Array(FLASH_BYTES); candidate.fill(0xff);
  for (const part of image) { if (part.address < 0 || part.address + part.data.length > FLASH_BYTES) throw new Error('Firmwareteil liegt außerhalb des 8MiB-Flashs.'); candidate.set(part.data, part.address); }
  validatePreservationManifest({preservation}, {oldFlash: rawFlash, newImage: candidate});
  const merged = new Uint8Array(FLASH_BYTES); merged.fill(0xff);
  merged.set(candidate);
  for (const part of preservation.oldLayout) if (part.preserve) merged.set(rawFlash.slice(part.offset, part.offset + part.size), part.offset);
  return merged;
}

async function loadEspTool() {
  const module = await import(`${VENDOR_ROOT}install-dialog-im156JnI.js`);
  if (!module.EspLoader || !module.EspWebSerialTransport) throw new Error('Gepinnter esp-web-tools-10.4.0-Loader exportiert readFlash/writeFlash nicht.');
  return module;
}

export async function readRawFlash8MiB(port, transportFactory) {
  const {EspLoader, EspWebSerialTransport} = await loadEspTool();
  const transport = transportFactory ? transportFactory(port) : new EspWebSerialTransport(port);
  const loader = new EspLoader({transport, baudrate: 115200, enableTracing: false});
  try {
    await loader.main('no_reset');
    if (loader.chip?.CHIP_NAME !== 'ESP32-S3') throw new Error('Der verbundene Chip ist kein ESP32-S3.');
    const readback = await loader.readFlash(0, FLASH_BYTES, (_packet, done, total) => console.info(`Flash backup: ${done}/${total}`));
    const bytes = readback instanceof Uint8Array ? readback : new Uint8Array(readback || []);
    if (bytes.length !== FLASH_BYTES) throw new Error('Der Flash-Readback ist nicht exakt 8MiB groß.');
    return bytes;
  }
  finally { await transport.disconnect?.(); }
}

export async function preparePreservingManifest(manifest, port, manifestUrl = document.baseURI, transportFactory) {
  const preservation = validatePreservationManifest(manifest);
  const raw = await readRawFlash8MiB(port, transportFactory);
  await persistRawBackup(raw);
  const parts = [];
  const base = new URL(manifestUrl, document.baseURI).href;
  for (const build of manifest.builds) for (const part of build.parts || []) {
    const response = await fetch(new URL(part.path, base), {cache: 'no-store'});
    if (!response.ok) throw new Error(`Firmwareteil konnte nicht gelesen werden (HTTP ${response.status}).`);
    parts.push({address: Number(part.offset), data: new Uint8Array(await response.arrayBuffer())});
  }
  const merged = mergePreservedPartitions(raw, parts, preservation);
  const imageUrl = URL.createObjectURL(new Blob([merged], {type: 'application/octet-stream'}));
  const prepared = {...manifest, new_install_prompt_erase: true, builds: [{chipFamily: preservation.hardware, parts: [{path: imageUrl, offset: 0}]}]};
  const preparedManifestUrl = URL.createObjectURL(new Blob([JSON.stringify(prepared)], {type: 'application/json'}));
  return {manifestUrl: preparedManifestUrl, imageUrl, rawFlash: raw};
}

async function readFlashManifest(host) {
  const url = new URL(host.manifest || host.getAttribute('manifest'), document.baseURI).href;
  const response = await fetch(url, {cache: 'no-store'});
  if (!response.ok) throw new Error(`Flash-Manifest konnte nicht gelesen werden (HTTP ${response.status}).`);
  return response.json();
}

export async function backupRecoverableConfig(port) {
  const transport = new ConfigSerialTransport();
  try {
    await transport.connect(port);
    const state = JSON.parse(await transport.request('get status', line => {
      try { return typeof JSON.parse(line)?.state === 'string'; } catch { return false; }
    }, 4000));
    if (!['IDLE', 'READY', 'COMPLETED'].includes(state.state) || state.fault !== 'NONE' ||
        state.heaterOn !== false || state.heaterDemandPercent !== 0 || state.fanAppliedPercent !== 0) {
      throw new Error('Flashen ist nur im sicheren Leerlauf mit ausgeschalteten Ausgängen möglich.');
    }
    const schema = JSON.parse(await transport.request('config schema', line => {
      try { return JSON.parse(line)?.kind === 'config.schema'; } catch { return false; }
    }, 4000));
    const values = JSON.parse(await transport.request('config read', line => {
      try { return JSON.parse(line)?.kind === 'config.values'; } catch { return false; }
    }, 4000));
    if (schema.schemaVersion !== values.schemaVersion) throw new Error('Konfigurationsschema und Werteversion stimmen nicht überein.');
    const settings = (schema.groups || []).flatMap(group => group.settings || []);
    if (!settings.length || settings.some(setting => setting.exportable !== true) ||
        settings.some(setting => !(setting.key in (values.values || {})))) {
      throw new Error('Die Firmware liefert keine vollständige, exportierbare Konfiguration.');
    }
    return {format: 'coffeeroast-recoverable-config', schemaVersion: schema.schemaVersion,
      revision: values.revision, values: structuredClone(values.values)};
  } finally { await transport.disconnect(); }
}

async function restoreRecoverableConfig(port, backup) {
  const transport = new ConfigSerialTransport();
  try {
    await transport.connect(port);
    const response = await writeMachineConfiguration(async (command,kind,timeout) =>
      JSON.parse(await transport.request(command,line => {
        try { return JSON.parse(line)?.kind === kind; } catch { return false; }
      },timeout)), backup.values);
    if (!response.ok) throw new Error(response.code || 'Wiederherstellung der Konfiguration abgelehnt.');
    const readback = JSON.parse(await transport.request('config read', line => {
      try { return JSON.parse(line)?.kind === 'config.values'; } catch { return false; }
    }, 4000));
    if (readback.schemaVersion !== backup.schemaVersion || !configMatches(readback.values, backup.values)) {
      throw new Error('Konfigurations-Wiederherstellung konnte nicht verifiziert werden.');
    }
    return readback;
  } finally { await transport.disconnect(); }
}

async function applyUsbJtagReset(port) {
  let dtr = false;
  const setDTR = async value => {
    dtr = value;
    await port.setSignals({dataTerminalReady: value});
  };
  const setRTS = async value => {
    await port.setSignals({requestToSend: value});
    // Windows usbser.sys may only propagate the RTS update together with a
    // DTR control-line request. This mirrors esptool's Windows workaround.
    await port.setSignals({dataTerminalReady: dtr});
  };

  await setRTS(false);
  await setDTR(false);
  await wait(100);
  await setDTR(true);
  await setRTS(false);
  await wait(100);
  await setRTS(true);
  await setDTR(false);
  await setRTS(true);
  await wait(100);
  await setDTR(false);
  await setRTS(false);
}

// Mirrors esptool's USBJTAGSerialReset strategy, including its Windows
// usbser.sys workaround. Native ESP32-S3 USB does not use the classic
// transistor auto-reset circuit, so the ordering matters.
export async function enterUsbJtagBootloader(port) {
  if (!isTargetPort(port)) throw new Error('Der ausgewählte Port ist kein CoffeeRoast ESP32-S3.');

  try {
    await applyUsbJtagReset(port);
  } catch (error) {
    if (error?.name !== 'NetworkError') throw error;
  }
}

async function closeQuietly(port) {
  try {
    if (port?.readable || port?.writable) await port.close();
  } catch {}
}

export function watchTargetReconnect(previousPort) {
  let disconnected = false;
  let connected = false;
  let reconnectedPort;
  const onDisconnect = event => {
    if (event.port === previousPort || isTargetPort(event.port)) {
      disconnected = true;
      reportDiagnostic('usb.disconnect', {hadDisconnect: true});
    }
  };
  const onConnect = event => {
    if (isTargetPort(event.port)) {
      connected = true;
      reconnectedPort = event.port;
      const info = event.port.getInfo?.() || {};
      reportDiagnostic('usb.connect', {hadConnect: true, usbVendorId: info.usbVendorId, usbProductId: info.usbProductId});
    }
  };
  navigator.serial.addEventListener('disconnect', onDisconnect);
  navigator.serial.addEventListener('connect', onConnect);
  return {
    get disconnected() { return disconnected; },
    get connected() { return connected; },
    get reconnectedPort() { return reconnectedPort; },
    stop() {
      navigator.serial.removeEventListener('disconnect', onDisconnect);
      navigator.serial.removeEventListener('connect', onConnect);
    }
  };
}

export async function reopenTargetPort(previousPort, reconnect, timeoutMs = 10_000) {
  const deadline = performance.now() + timeoutMs;
  await closeQuietly(previousPort);
  try {
    // Give Chromium time to deliver the USB disconnect before consulting its
    // granted-port cache. Otherwise Linux can hand back the stale object.
    const disconnectDeadline = Math.min(deadline, performance.now() + 2_000);
    while (!reconnect.disconnected && performance.now() < disconnectDeadline) await wait(50);
    while (performance.now() < deadline) {
      // On Linux Chromium, getPorts() can retain the disconnected object. The
      // connect event carries the fresh SerialPort object for the new USB
      // enumeration, so prefer it after observing the reset cycle.
      const eventPort = reconnect.disconnected && reconnect.connected && reconnect.reconnectedPort;
      const ports = eventPort ? [eventPort] :
        reconnect.disconnected ? [] : await navigator.serial.getPorts();
      const candidate = ports.find(isTargetPort);
      if (candidate) {
        try {
          await candidate.open({baudRate: 115200, bufferSize: 8192});
          return candidate;
        } catch (error) {
          if (error?.name !== 'NetworkError' && error?.name !== 'InvalidStateError') throw error;
          if (error?.name === 'InvalidStateError' &&
              eventPort && (candidate.readable || candidate.writable)) return candidate;
        }
      }
      await wait(200);
    }
  } finally {
    reconnect.stop();
  }
  throw new Error('Der ESP32-S3 ist nach dem Software-Reset nicht wieder erschienen.');
}

async function openNoPortDialog(host) {
  const module = await import(`${VENDOR_ROOT}index-Dt9w-IG1.js`);
  module.openNoPortPickedDialog(() => withFlashOperation(host, () => openInstaller(host)));
}

export async function prepareFlashOperation(host, port, manifest, manifestUrl, operations = {}) {
  const watch = operations.watch || watchTargetReconnect;
  const enter = operations.enter || enterUsbJtagBootloader;
  const reopen = operations.reopen || reopenTargetPort;
  const status = operations.status || emitStatus;
  let reconnect;
  try {
    status(host, 'Controller wird verbunden …');
    await port.open({baudRate: 115200, bufferSize: 8192});
    reconnect = watch(port);
    await enter(port);
    port = await reopen(port, reconnect);
    return {port, configBackup: null, preparedManifest: null};
  } catch (error) {
    reconnect?.stop();
    await closeQuietly(port);
    error.flashStage = 'bootloader';
    throw error;
  }
}

async function openInstaller(host) {
  let port;
  let reconnect;
  let configBackup;
  let preparedManifest;
  await import(`${VENDOR_ROOT}install-dialog-im156JnI.js`);
  try {
    port = await navigator.serial.requestPort({filters: [TARGET_FILTER]});
  } catch (error) {
    if (error?.name === 'NotFoundError') return openNoPortDialog(host);
    throw error;
  }
  if (!port) return;
  const selectedInfo = port.getInfo?.() || {};
  reportDiagnostic('port.selected', {usbVendorId: selectedInfo.usbVendorId, usbProductId: selectedInfo.usbProductId});

  try {
    const manifestUrl = new URL(host.manifest || host.getAttribute('manifest'), document.baseURI).href;
    const manifestResponse = await fetch(manifestUrl, {cache: 'no-store'});
    if (!manifestResponse.ok) throw new Error(`Flash-Manifest konnte nicht gelesen werden (HTTP ${manifestResponse.status}).`);
    const manifest = await manifestResponse.json();
    const prepared = await prepareFlashOperation(host, port, manifest, manifestUrl);
    port = prepared.port;
    configBackup = prepared.configBackup;
    preparedManifest = prepared.preparedManifest;
  } catch (error) {
    reconnect?.stop();
    await closeQuietly(port);
    emitStatus(host, flashPreparationError(error), 'error');
    return;
  }

  const dialog = document.createElement('ewt-install-dialog');
  let handedOff = false;
  const postFlashReconnect = watchTargetReconnect(port);
  dialog.port = port;
  dialog.manifestPath = preparedManifest?.manifestUrl || host.manifest || host.getAttribute('manifest');
  dialog.overrides = host.overrides;
  dialog.addEventListener('installation-state', event => {
    reportDiagnostic('installer.state', {
      state: event.detail?.state || '',
      message: event.detail?.message || '',
      progress: event.detail?.progress
    });
  });
  dialog.addEventListener('installation-finished', async () => {
    emitStatus(host, 'Firmware geschrieben. Warte auf den neu gestarteten Controller …');
    try {
      port = await reopenTargetPort(port, postFlashReconnect, 15_000);
      handedOff = true;
      host.dispatchEvent(new CustomEvent('installer-ready', {
        bubbles: true,
        detail: {port, configBackup}
      }));
      await dialog._handleClose?.();
    } catch (error) {
      emitStatus(host, `Firmware installiert, automatische Verbindung fehlgeschlagen: ${error.message}`, 'error');
    }
  }, {once: true});
  dialog.addEventListener('closed', () => {
    postFlashReconnect.stop();
    if (preparedManifest) {
      URL.revokeObjectURL(preparedManifest.manifestUrl);
      URL.revokeObjectURL(preparedManifest.imageUrl);
      preparedManifest.rawFlash.fill(0);
      // Keep the durable last backup even if post-flash config restoration fails.
      preparedManifest = null;
    }
  }, {once: true});
  // Retain exclusive ownership until the dialog and its port cleanup finish.
  await new Promise(resolve => {
    dialog.addEventListener('closed', async () => {
      if (!handedOff) await closeQuietly(port);
      resolve();
    }, {once: true});
    document.body.appendChild(dialog);
  });
}

class CoffeeRoastFirmwareInstaller extends HTMLElement {
  connectedCallback() {
    if (this.renderRoot) return;
    this.renderRoot = this.attachShadow({mode: 'open'});
    const supported = 'serial' in navigator;
    const allowed = window.isSecureContext;
    if (!supported || !allowed) {
      this.toggleAttribute('install-unsupported', true);
      this.renderRoot.innerHTML = allowed
        ? '<slot name="unsupported">Chrome oder Edge verwenden.</slot>'
        : '<slot name="not-allowed">HTTPS oder localhost verwenden.</slot>';
      return;
    }
    this.toggleAttribute('install-supported', true);
    const slot = document.createElement('slot');
    slot.name = 'activate';
    const activate = async event => {
      event.preventDefault();
      try {
        await withFlashOperation(this, () => openInstaller(this));
      } catch (error) {
        emitStatus(this, `Firmwareinstallation fehlgeschlagen: ${error.message}`, 'error');
      }
    };
    const trigger = this.querySelector('[slot="activate"]');
    (trigger || slot).addEventListener('click', activate);
    this.renderRoot.appendChild(slot);
  }
}

customElements.define('esp-web-install-button', CoffeeRoastFirmwareInstaller);
