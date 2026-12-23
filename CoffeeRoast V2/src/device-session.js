const CLIENT_ID = /^[A-Za-z0-9._-]{1,32}$/;
const TOKEN = /^[0-9a-f]{64}$/;
const PAIRING_CODE = /^[0-9a-f]{32}$/;
const LEASE = /^[0-9a-f]{16}$/;
const CONTROL_ACTIONS = new Set(['start', 'pause', 'resume', 'stop', 'ack-failsafe']);
const CALIBRATION_PHASES = new Set(['IDLE', 'FAN_RAMP', 'BASELINE', 'HEATING', 'COOLING', 'COMPLETE', 'FAILED', 'ABORTED']);
const CALIBRATION_ERRORS = new Set(['NONE', 'INVALID_CONFIG', 'CONFIRMATION_REQUIRED', 'PREPARATION_REQUIRED', 'CONTROLLER_BUSY', 'SENSOR_INVALID', 'TEMPERATURE_UNSAFE', 'INSUFFICIENT_SAMPLES', 'INVALID_SAMPLE', 'NON_MONOTONIC_TIME', 'SUPERVISION_LOST', 'INSUFFICIENT_RESPONSE', 'ABORTED']);
const CALIBRATION_MODES = new Set(['FAN_ONLY', 'THERMAL_STEP']);
const OTA_POLICY_ERRORS = new Set(['NONE', 'INVALID_MANIFEST', 'HARDWARE_MISMATCH', 'VERSION_NOT_NEWER', 'PROTOCOL_DOWNGRADE', 'SIGNATURE_LAYOUT_INVALID', 'IMAGE_TOO_LARGE', 'CONTROLLER_BUSY', 'ROLLBACK_UNAVAILABLE']);
const OTA_INSTALL_ERRORS = new Set(['NONE', 'BUSY', 'INVALID_MANIFEST_SIGNATURE', 'UPDATER_REJECTED', 'SIZE_MISMATCH', 'IMAGE_DIGEST_MISMATCH', 'IMAGE_SIGNATURE_INVALID', 'ABORTED']);
const DEVICE_STATES = new Set([
  'IDLE', 'PREHEAT', 'READY', 'ROASTING', 'PAUSED', 'COOLING',
  'COMPLETED', 'INTERRUPTED', 'FAULT'
]);
const MAX_RESPONSE_BYTES = 32 * 1024;
const MAX_HISTORY_SAMPLES = 120;
const MAX_CATCH_UP_PAGES = 4;

export class DeviceSessionError extends Error {
  constructor(code, message, status = 0) {
    super(message);
    this.name = 'DeviceSessionError';
    this.code = code;
    this.status = status;
  }
}

export class NetworkDeviceSession extends EventTarget {
  constructor({
    baseUrl,
    clientId = '',
    token = '',
    fetchImpl = globalThis.fetch?.bind(globalThis),
    timeoutMs = 2500,
    requestId = () => globalThis.crypto?.randomUUID?.() ||
      `${Date.now().toString(36)}-${Math.random().toString(36).slice(2)}`
  } = {}) {
    super();
    if (typeof fetchImpl !== 'function') throw new DeviceSessionError('FETCH_UNAVAILABLE', 'Fetch ist nicht verfügbar.');
    this.baseUrl = normalizeBaseUrl(baseUrl);
    this.fetchImpl = fetchImpl;
    this.timeoutMs = clampInteger(timeoutMs, 250, 10000);
    this.requestId = requestId;
    this.clientId = '';
    this.token = '';
    this.lease = '';
    this.connected = false;
    this.device = null;
    this.state = null;
    this.history = [];
    this.lastSequence = 0;
    if (clientId || token) this.setCredentials(clientId, token);
  }

  setCredentials(clientId, token) {
    if (!CLIENT_ID.test(clientId || '') || !TOKEN.test(token || '')) {
      throw new DeviceSessionError('INVALID_CREDENTIALS', 'Client-ID oder Tokenformat ist ungültig.');
    }
    this.clientId = clientId;
    this.token = token;
    this.lease = '';
  }

  clearCredentials() {
    this.clientId = '';
    this.token = '';
    this.lease = '';
  }

  async pair(clientId, pairingCode) {
    if (!CLIENT_ID.test(clientId || '') || !PAIRING_CODE.test(pairingCode || '')) {
      throw new DeviceSessionError('INVALID_PAIRING_INPUT', 'Client-ID oder Pairingcode ist ungültig.');
    }
    const response = await this.#request('/api/v1/auth/exchange', {
      method: 'POST',
      headers: {'X-Client-Id': clientId, 'X-Pairing-Code': pairingCode}
    });
    if (!TOKEN.test(response.token || '')) {
      throw new DeviceSessionError('INVALID_PAIRING_RESPONSE', 'Das Gerät lieferte kein gültiges Token.');
    }
    this.setCredentials(clientId, response.token);
    return response.token;
  }

  async connect() {
    const device = validateDevice(await this.#request('/api/v1/device'));
    if (this.token) await this.#request('/api/v1/auth/check', {auth: true});
    const state = validateState(await this.#request('/api/v1/state'));
    this.device = device;
    this.state = state;
    this.connected = true;
    this.#emit();
    return this.snapshot();
  }

  disconnect() {
    // A network client is an observer/operator, not the controller. Disconnecting
    // must never alter outputs or stop an autonomous roast.
    this.connected = false;
    this.lease = '';
    this.#emit();
  }

  async refresh({history = true} = {}) {
    this.state = validateState(await this.#request('/api/v1/state'));
    if (history) await this.catchUpTelemetry();
    this.connected = true;
    this.#emit();
    return this.snapshot();
  }

  async catchUpTelemetry() {
    let pages = 0;
    let more = true;
    while (more && pages < MAX_CATCH_UP_PAGES) {
      const response = await this.#request(`/api/v1/telemetry?afterSeq=${this.lastSequence}`);
      if (!Array.isArray(response.samples)) {
        throw new DeviceSessionError('INVALID_TELEMETRY', 'Ungültige Telemetrieantwort.');
      }
      for (const raw of response.samples) {
        const sample = validateTelemetry(raw);
        if (sample.seq <= this.lastSequence) continue;
        this.history.push(sample);
        this.lastSequence = sample.seq;
      }
      if (this.history.length > MAX_HISTORY_SAMPLES) {
        this.history.splice(0, this.history.length - MAX_HISTORY_SAMPLES);
      }
      more = response.more === true;
      pages += 1;
      if (more && response.samples.length === 0) {
        throw new DeviceSessionError('TELEMETRY_STALLED', 'Telemetrie-Paginierung macht keinen Fortschritt.');
      }
    }
    return {more, lastSequence: this.lastSequence, pages};
  }

  async control(action) {
    if (!CONTROL_ACTIONS.has(action)) {
      throw new DeviceSessionError('INVALID_CONTROL_ACTION', 'Unbekannte Geräteaktion.');
    }
    const headers = {'X-Request-Id': String(this.requestId())};
    if (action !== 'stop') headers['X-Control-Lease'] = await this.acquireLease();
    const response = await this.#request(`/api/v1/control/${action}`, {
      method: 'POST', auth: true, headers
    });
    return response;
  }

  async acquireLease() {
    const headers = this.lease ? {'X-Control-Lease': this.lease} : {};
    const response = await this.#request('/api/v1/control/lease', {
      method: 'POST', auth: true, headers
    });
    if (!LEASE.test(response.lease || '')) {
      throw new DeviceSessionError('INVALID_LEASE', 'Das Gerät lieferte keine gültige Control-Lease.');
    }
    this.lease = response.lease;
    return this.lease;
  }

  async listRecipes() {
    const recipes = [];
    let offset = 0;
    let more = true;
    let pages = 0;
    let finalResponse = null;
    while (more && pages < 4) {
      const response = await this.#request(`/api/v1/recipes?offset=${offset}`, {auth: true});
      const legacyPage = response.more === undefined && response.nextOffset === undefined;
      if (!Array.isArray(response.recipes) || response.recipes.length > 8 ||
          (!legacyPage && (!Number.isInteger(response.nextOffset) || response.nextOffset < offset ||
                           response.nextOffset > 32))) {
        throw new DeviceSessionError('INVALID_RECIPE_LIST', 'Ungültige Rezeptliste.');
      }
      recipes.push(...response.recipes);
      if (legacyPage) {
        return {...response, recipes, count: recipes.length, more: false, nextOffset: recipes.length};
      }
      offset = response.nextOffset;
      more = response.more === true;
      finalResponse = response;
      pages += 1;
    }
    if (more || recipes.length > 32 || !finalResponse) {
      throw new DeviceSessionError('INVALID_RECIPE_LIST', 'Ungültige Rezeptliste.');
    }
    return {...finalResponse, offset: 0, recipes, count: recipes.length, more: false, nextOffset: recipes.length};
  }

  async getCalibration() {
    return validateCalibration(await this.#request('/api/v1/calibration', {auth: true}));
  }

  async startCalibration(confirmations, mode = 'fan-only') {
    const required = ['operatorConfirmed', 'roasterPreparedEmpty', 'ventilationReady', 'emergencyStopReachable'];
    if (!confirmations || required.some(key => confirmations[key] !== true)) {
      throw new DeviceSessionError('CALIBRATION_CONFIRMATION_REQUIRED', 'Alle Sicherheitsbestätigungen sind erforderlich.');
    }
    if (!['fan-only', 'thermal-step'].includes(mode)) {
      throw new DeviceSessionError('INVALID_CALIBRATION_MODE', 'Ungültiger Kalibriermodus.');
    }
    return this.#calibrationAction('start', {
      'X-Calibration-Confirm': 'true',
      'X-Roaster-Empty': 'true',
      'X-Ventilation-Ready': 'true',
      'X-Emergency-Stop-Reachable': 'true',
      'X-Calibration-Mode': mode
    });
  }

  async superviseCalibration() {
    return this.#calibrationAction('supervise');
  }

  async abortCalibration() {
    return this.#calibrationAction('abort');
  }

  async getOtaStatus() {
    return validateOtaStatus(await this.#request('/api/v1/ota', {auth: true}));
  }

  async getMqttStatus() {
    return validateMqttStatus(await this.#request('/api/v1/mqtt', {auth: true}));
  }

  async configureMqtt(config) {
    const checked = validateMqttConfig(config);
    const headers = {
      'X-Control-Lease': await this.acquireLease(),
      'X-Request-Id': String(this.requestId()),
      'X-MQTT-Enabled': String(checked.enabled),
      'X-MQTT-Broker': checked.brokerUri,
      'X-MQTT-Username': checked.username,
      'X-MQTT-Discovery-Prefix': checked.discoveryPrefix,
      'X-MQTT-Clear-Password': String(checked.clearPassword)
    };
    if (checked.password !== undefined) headers['X-MQTT-Password'] = checked.password;
    return this.#request('/api/v1/mqtt', {method: 'PUT', auth: true, headers});
  }

  async installOta(manifest, signedImage) {
    const checked = validateOtaManifest(manifest, signedImage);
    const lease = await this.acquireLease();
    const body = new FormData();
    body.append('firmware', signedImage, signedImage.name || 'coffeeroast-signed.bin');
    return this.#request('/api/v1/ota', {
      method: 'POST', auth: true, body, timeoutMs: 120000,
      headers: {
        'X-Control-Lease': lease,
        'X-Request-Id': String(this.requestId()),
        'X-OTA-Schema': String(checked.schemaVersion),
        'X-OTA-Hardware': checked.hardwareId,
        'X-OTA-Version': checked.firmwareVersion,
        'X-OTA-Protocol': String(checked.protocolVersion),
        'X-OTA-Image-Size': String(checked.signedImageSize),
        'X-OTA-Image-SHA256': checked.signedImageSha256,
        'X-OTA-Manifest-Signature': checked.manifestSignature
      }
    });
  }

  async #calibrationAction(action, extraHeaders = {}) {
    const headers = {
      ...extraHeaders,
      'X-Request-Id': String(this.requestId()),
      'X-Control-Lease': await this.acquireLease()
    };
    return this.#request(`/api/v1/calibration/${action}`, {method: 'POST', auth: true, headers});
  }

  snapshot() {
    return {
      connected: this.connected,
      device: this.device,
      state: this.state,
      history: this.history.slice(),
      lastSequence: this.lastSequence,
      authenticated: Boolean(this.clientId && this.token),
      mode: 'standalone-device'
    };
  }

  async #request(path, {method = 'GET', auth = false, headers = {}, body,
                        timeoutMs = this.timeoutMs} = {}) {
    if (auth && (!this.clientId || !this.token)) {
      throw new DeviceSessionError('AUTH_REQUIRED', 'Gerätekopplung erforderlich.');
    }
    const target = new URL(path, this.baseUrl);
    const requestHeaders = {...headers, Accept: 'application/json'};
    if (auth) {
      requestHeaders.Authorization = `Bearer ${this.token}`;
      requestHeaders['X-Client-Id'] = this.clientId;
    }
    const abort = new AbortController();
    const timer = setTimeout(() => abort.abort(), timeoutMs);
    let response;
    try {
      response = await this.fetchImpl(target, {
        method,
        headers: requestHeaders,
        body,
        cache: 'no-store',
        signal: abort.signal
      });
      const declaredLength = Number(response.headers?.get?.('content-length') || 0);
      if (Number.isFinite(declaredLength) && declaredLength > MAX_RESPONSE_BYTES) {
        throw new DeviceSessionError('RESPONSE_TOO_LARGE', 'Geräteantwort überschreitet das Größenlimit.', response.status);
      }
      const text = await response.text();
      if (new TextEncoder().encode(text).length > MAX_RESPONSE_BYTES) {
        throw new DeviceSessionError('RESPONSE_TOO_LARGE', 'Geräteantwort überschreitet das Größenlimit.', response.status);
      }
      let data = {};
      if (text) {
        try { data = JSON.parse(text); }
        catch { throw new DeviceSessionError('INVALID_JSON', 'Gerät lieferte ungültiges JSON.', response.status); }
      }
      if (!response.ok) {
        const code = typeof data.error === 'string' ? data.error : `HTTP_${response.status}`;
        throw new DeviceSessionError(code, `Gerätefehler: ${code}`, response.status);
      }
      return data;
    } catch (error) {
      if (error instanceof DeviceSessionError) throw error;
      const code = error?.name === 'AbortError' ? 'TIMEOUT' : 'NETWORK_ERROR';
      throw new DeviceSessionError(code, code === 'TIMEOUT' ? 'Zeitüberschreitung beim Gerät.' : `Gerät nicht erreichbar: ${error?.message || error}`);
    } finally {
      clearTimeout(timer);
    }
  }

  #emit() {
    this.dispatchEvent(new CustomEvent('update', {detail: this.snapshot()}));
  }
}

export function normalizeBaseUrl(value) {
  let url;
  try { url = new URL(value || globalThis.location?.origin || ''); }
  catch { throw new DeviceSessionError('INVALID_DEVICE_URL', 'Ungültige Geräteadresse.'); }
  if (!['http:', 'https:'].includes(url.protocol) || url.username || url.password) {
    throw new DeviceSessionError('INVALID_DEVICE_URL', 'Nur HTTP(S)-Geräteadressen ohne eingebettete Zugangsdaten sind erlaubt.');
  }
  if (!isLocalDeviceHost(url.hostname)) {
    throw new DeviceSessionError('NON_LOCAL_DEVICE_URL', 'Die Geräteadresse muss auf das lokale Netz begrenzt sein.');
  }
  url.pathname = '/';
  url.search = '';
  url.hash = '';
  return url.toString();
}

function validateDevice(device) {
  if (!device || device.product !== 'CoffeeRoast' || device.apiVersion !== 1 ||
      !Number.isInteger(device.protocol) || device.protocol < 4) {
    throw new DeviceSessionError('INCOMPATIBLE_DEVICE', 'Kein kompatibler autonomer CoffeeRoast-Controller.');
  }
  return Object.freeze({...device});
}

function validateState(state) {
  if (!state || !DEVICE_STATES.has(state.state) ||
      !finiteInRange(state.deviceTimeMs, 0, 0xFFFFFFFF) ||
      !finiteInRange(state.elapsedMs, 0, 0xFFFFFFFF) ||
      !(state.temperatureC === null || finiteInRange(state.temperatureC, -100, 500)) ||
      !finiteInRange(state.targetC, 0, 500) ||
      !finiteInRange(state.heaterPermille, 0, 1000) ||
      !finiteInRange(state.fanAppliedPermille, 0, 1000)) {
    throw new DeviceSessionError('INVALID_STATE', 'Ungültiger autonomer Gerätezustand.');
  }
  return Object.freeze({...state});
}

function validateTelemetry(sample) {
  if (!sample || !Number.isSafeInteger(sample.seq) || sample.seq < 1 ||
      !DEVICE_STATES.has(sample.state) || !finiteInRange(sample.deviceTimeMs, 0, 0xFFFFFFFF) ||
      !(sample.temperatureC === null || finiteInRange(sample.temperatureC, -100, 500)) ||
      !finiteInRange(sample.targetC, 0, 500) ||
      !finiteInRange(sample.heaterPermille, 0, 1000) ||
      !finiteInRange(sample.fanAppliedPermille, 0, 1000)) {
    throw new DeviceSessionError('INVALID_TELEMETRY', 'Ungültiger Telemetriepunkt.');
  }
  return Object.freeze({...sample});
}

function validateCalibration(value) {
  const report = value?.report;
  const pid = report?.suggestedPid;
  if (!value || !CALIBRATION_PHASES.has(value.phase) || !CALIBRATION_ERRORS.has(value.error) ||
      !CALIBRATION_MODES.has(value.mode) ||
      typeof value.active !== 'boolean' || !Number.isInteger(value.sampleCount) ||
      value.sampleCount < 0 || value.sampleCount > 128 || !report ||
      typeof report.valid !== 'boolean' ||
      !finiteInRange(report.baselineTemperatureC, -100, 500) ||
      !finiteInRange(report.peakTemperatureC, -100, 500) ||
      !finiteInRange(report.deadTimeMs, 0, 0xFFFFFFFF) ||
      !finiteInRange(report.fanRampMs, 0, 0xFFFFFFFF) ||
      !finiteInRange(report.heatingRateCPerMin, -1000, 1000) ||
      !finiteInRange(report.processGainCPerPercent, 0, 1000) || !pid ||
      !finiteInRange(pid.kp, 0, 10) || !finiteInRange(pid.ki, 0, 5) ||
      !finiteInRange(pid.kd, 0, 50)) {
    throw new DeviceSessionError('INVALID_CALIBRATION_STATUS', 'Ungültiger Kalibrierungsstatus.');
  }
  return Object.freeze({
    ...value,
    report: Object.freeze({...report, suggestedPid: Object.freeze({...pid})})
  });
}

function validateMqttConfig(value) {
  const enabled = value?.enabled === true;
  const brokerUri = String(value?.brokerUri || '');
  const username = String(value?.username || '');
  const discoveryPrefix = String(value?.discoveryPrefix || 'homeassistant');
  const clearPassword = value?.clearPassword === true;
  let brokerValid = !enabled && brokerUri === '';
  if (brokerUri !== '') {
    try {
      const url = new URL(brokerUri);
      brokerValid = ['mqtt:', 'mqtts:'].includes(url.protocol) && !url.username && !url.password &&
        !url.pathname && !url.search && !url.hash && isLocalDeviceHost(url.hostname);
    } catch { brokerValid = false; }
  }
  const password = value?.password;
  const printable = text => /^[\x20-\x7e]*$/.test(text);
  if (!brokerValid || username.length > 32 || !printable(username) ||
      !/^[A-Za-z0-9_-]{1,64}$/.test(discoveryPrefix) ||
      !(password === undefined || (typeof password === 'string' && password.length <= 64 && printable(password))) ||
      (password !== undefined && clearPassword)) {
    throw new DeviceSessionError('INVALID_MQTT_CONFIG', 'Ungültige oder nichtlokale MQTT-Konfiguration.');
  }
  return Object.freeze({enabled, brokerUri, username, discoveryPrefix, password, clearPassword});
}

function validateMqttStatus(value) {
  if (!value || typeof value.enabled !== 'boolean' || typeof value.bridgeEnabled !== 'boolean' ||
      typeof value.connected !== 'boolean' || typeof value.persistencePending !== 'boolean' ||
      value.remoteStartEnabled !== false || typeof value.hasPassword !== 'boolean' ||
      typeof value.brokerUri !== 'string' || value.brokerUri.length > 127 ||
      typeof value.username !== 'string' || value.username.length > 32 ||
      typeof value.discoveryPrefix !== 'string' ||
      !/^[A-Za-z0-9_-]{1,64}$/.test(value.discoveryPrefix) || 'password' in value) {
    throw new DeviceSessionError('INVALID_MQTT_STATUS', 'Ungültiger MQTT-Status.');
  }
  return Object.freeze({...value});
}

function validateOtaManifest(value, signedImage) {
  let signatureLength = 0;
  try { signatureLength = atob(value?.manifestSignature || '').length; } catch {}
  if (!value || value.schemaVersion !== 1 ||
      !/^[A-Za-z0-9._-]{1,63}$/.test(value.hardwareId || '') ||
      !/^[0-9]+(?:\.[0-9]+){0,2}(?:-[A-Za-z0-9.-]+)?$/.test(value.firmwareVersion || '') ||
      !Number.isInteger(value.protocolVersion) || value.protocolVersion < 1 || value.protocolVersion > 65535 ||
      !Number.isSafeInteger(value.signedImageSize) || value.signedImageSize <= 512 ||
      value.signatureSize !== 512 || !/^[0-9a-f]{64}$/.test(value.signedImageSha256 || '') ||
      value.algorithm !== 'ECDSA-P256-SHA256' || signatureLength < 8 || signatureLength > 80 ||
      !(signedImage instanceof Blob) || signedImage.size !== value.signedImageSize) {
    throw new DeviceSessionError('INVALID_OTA_BUNDLE', 'Manifest und signiertes Firmwareimage passen nicht zusammen.');
  }
  return Object.freeze({...value});
}

function validateOtaStatus(value) {
  if (!value || typeof value.active !== 'boolean' || typeof value.complete !== 'boolean' ||
      !Number.isSafeInteger(value.expectedBytes) || value.expectedBytes < 0 ||
      !Number.isSafeInteger(value.writtenBytes) || value.writtenBytes < 0 ||
      value.writtenBytes > value.expectedBytes ||
      !Number.isInteger(value.progressPermille) || value.progressPermille < 0 ||
      value.progressPermille > 1000 || !OTA_POLICY_ERRORS.has(value.policyError) ||
      !OTA_INSTALL_ERRORS.has(value.installError)) {
    throw new DeviceSessionError('INVALID_OTA_STATUS', 'Ungültiger OTA-Status.');
  }
  return Object.freeze({...value});
}

function clampInteger(value, minimum, maximum) {
  value = Number(value);
  return Number.isInteger(value) ? Math.max(minimum, Math.min(maximum, value)) : minimum;
}

function finiteInRange(value, minimum, maximum) {
  return Number.isFinite(value) && value >= minimum && value <= maximum;
}

function isLocalDeviceHost(hostname) {
  const host = String(hostname || '').toLowerCase();
  if (host === 'localhost' || host === '[::1]' || host.endsWith('.local') ||
      host.endsWith('.lan') || host.endsWith('.home.arpa') || !host.includes('.')) return true;
  if (/^127(?:\.\d{1,3}){3}$/.test(host) || /^10(?:\.\d{1,3}){3}$/.test(host) ||
      /^192\.168(?:\.\d{1,3}){2}$/.test(host)) return true;
  const match = /^172\.(\d{1,3})(?:\.\d{1,3}){2}$/.exec(host);
  if (match && Number(match[1]) >= 16 && Number(match[1]) <= 31) return true;
  return host.startsWith('[fe80:') || host.startsWith('[fd') || host.startsWith('[fc');
}
