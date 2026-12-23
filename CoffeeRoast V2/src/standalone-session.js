import {RoastState} from './engine.js';

const STATE_MAP = Object.freeze({
  IDLE: RoastState.IDLE,
  PREHEAT: RoastState.PREHEATING,
  READY: RoastState.READY,
  ROASTING: RoastState.RUNNING,
  PAUSED: 'paused',
  COOLING: RoastState.COOLING,
  COMPLETED: 'completed',
  INTERRUPTED: RoastState.COOLING,
  FAULT: RoastState.FAILSAFE
});

export class StandaloneRoastSession extends EventTarget {
  constructor(deviceSession, {pollMs = 500, reconnectDelaysMs = [250, 500, 1000, 2000, 4000]} = {}) {
    super();
    if (!deviceSession || typeof deviceSession.connect !== 'function' ||
        typeof deviceSession.refresh !== 'function' || typeof deviceSession.control !== 'function') {
      throw new TypeError('Eine gültige NetworkDeviceSession ist erforderlich.');
    }
    this.deviceSession = deviceSession;
    this.pollMs = Math.max(250, Math.min(5000, Number(pollMs) || 500));
    this.connected = false;
    this.timer = 0;
    this.busy = false;
    this.communicationErrors = 0;
    this.deviceSnapshot = null;
    this.samples = [];
    this.stale = false;
    this.reconnecting = false;
    this.reconnectDelaysMs = [...reconnectDelaysMs].slice(0, 8).map(value => Math.max(0, Number(value) || 0));
    this.reconnectPromise = null;
    this.manualDisconnect = false;
    this.lastTelemetryAt = 0;
    this.generation = 0;
  }

  async connect() {
    this.manualDisconnect = false;
    if (this.reconnectPromise) return this.reconnectPromise;
    const generation = ++this.generation;
    const snapshot = await this.deviceSession.connect();
    if (generation !== this.generation || this.manualDisconnect) return this.snapshot();
    this.#apply(snapshot);
    this.connected = true;
    this.communicationErrors = 0;
    this.stale = false;
    this.reconnecting = false;
    this.lastTelemetryAt = Date.now();
    this.startPolling();
    this.emit();
    return this.snapshot();
  }

  disconnect() {
    ++this.generation;
    this.manualDisconnect = true;
    this.reconnectPromise = null;
    this.stopPolling();
    this.deviceSession.disconnect();
    this.connected = false;
    this.stale = false;
    this.reconnecting = false;
    this.emit();
  }

  startPolling() {
    this.stopPolling();
    this.timer = setInterval(() => void this.poll(), this.pollMs);
  }

  stopPolling() {
    if (this.timer) clearInterval(this.timer);
    this.timer = 0;
  }

  async poll() {
    if (this.busy || this.reconnectPromise || !this.connected || this.manualDisconnect) return;
    const generation = this.generation;
    this.busy = true;
    try {
      const snapshot = await this.deviceSession.refresh({history: true});
      if (generation !== this.generation) return;
      this.#apply(snapshot);
      this.communicationErrors = 0;
      this.stale = false;
      this.lastTelemetryAt = Date.now();
    } catch (error) {
      if (generation !== this.generation) return;
      this.communicationErrors += 1;
      // A vanished UI is not a device fault. Keep the last canonical device state
      // and never synthesize output commands or a browser-owned failsafe.
      this.stale = true;
      this.lastCommunicationError = error?.message || String(error);
      this.#scheduleReconnect();
    } finally {
      this.busy = false;
      this.emit();
    }
  }

  async refreshStatus() {
    const snapshot = await this.deviceSession.refresh({history: true});
    this.#apply(snapshot);
    this.connected = true;
    this.communicationErrors = 0;
    this.emit();
    return this.status;
  }

  async start() { return this.#control('start'); }
  async pause() { return this.#control('pause'); }
  async resume() { return this.#control('resume'); }
  async acknowledge() { return this.#control('ack-failsafe'); }
  async coolDown() { return this.#control('stop'); }

  async #control(action) {
    if (!this.connected || (this.stale && action !== 'stop')) throw new Error('Gerätestatus veraltet oder nicht verbunden.');
    await this.deviceSession.control(action);
    return this.refreshStatus();
  }

  #apply(snapshot) {
    this.deviceSnapshot = snapshot;
    this.samples = (snapshot.history || []).map(mapSample);
  }

  snapshot() {
    const device = this.deviceSnapshot?.device || {};
    const state = this.deviceSnapshot?.state || {};
    const mappedState = STATE_MAP[state.state] || RoastState.FAILSAFE;
    const temperature = state.temperatureC === null ? NaN : Number(state.temperatureC);
    const target = Number(state.targetC || 0);
    const heater = permilleToPwm(state.heaterPermille);
    const fan = permilleToPwm(state.fanAppliedPermille);
    const fault = state.fault && state.fault !== 'NONE' ? state.fault : '';
    return {
      mode: 'standalone-device',
      authenticated: this.deviceSnapshot?.authenticated === true,
      state: mappedState,
      deviceState: state.state || '',
      connected: this.connected,
      stale: this.stale,
      reconnecting: this.reconnecting,
      elapsed: Number(state.elapsedMs || 0) / 1000,
      temperature,
      target,
      heater,
      fan,
      heaterTarget: heater,
      fanTarget: fan,
      status: fault ? `${state.state}: ${fault}` : (state.state || 'Nicht verbunden'),
      sensorErrors: fault ? 1 : 0,
      samples: this.samples,
      recipe: null,
      autoDropEnabled: false,
      autoDropMode: 'device',
      autoDropTarget: 0,
      expectedFirstCrack: 0,
      firstCrackSecond: -1,
      ror: currentRor(this.samples),
      phase: phaseForState(state.state),
      portName: this.deviceSession.baseUrl?.host || 'Lokales Gerät',
      firmwareCompatibility: {
        level: device.protocol >= 4 ? 'compatible' : 'incompatible',
        label: device.protocol >= 4 ? 'Standalone-Gerät' : 'Nicht kompatibel',
        compatible: device.protocol >= 4,
        reason: device.protocol >= 4 ? 'Geräteregelung ist die alleinige Zustandsquelle.' : 'Standalone-Protokoll 4 oder neuer erforderlich.'
      },
      firmwareVersion: device.firmware || '',
      protocolVersion: device.protocol || 0,
      hardwareId: device.hardware || '',
      communicationErrors: this.communicationErrors,
      lastCommunicationError: this.lastCommunicationError || '',
      lastTelemetryAt: this.lastTelemetryAt
    };
  }

  emit() {
    this.dispatchEvent(new CustomEvent('update', {detail: this.snapshot()}));
  }

  #scheduleReconnect() {
    if (this.manualDisconnect || this.reconnectPromise || !this.connected) return;
    const generation = this.generation;
    this.reconnecting = true;
    this.reconnectPromise = (async () => {
      for (const delay of this.reconnectDelaysMs) {
        if (this.manualDisconnect) return false;
        await new Promise(resolve => setTimeout(resolve, delay));
        if (this.manualDisconnect || generation !== this.generation) return false;
        try {
          const snapshot = await this.deviceSession.connect();
          const refreshed = await this.deviceSession.refresh({history: true});
          if (this.manualDisconnect || generation !== this.generation) return false;
          this.#apply(refreshed || snapshot);
          this.communicationErrors = 0;
          this.stale = false;
          this.reconnecting = false;
          this.lastTelemetryAt = Date.now();
          this.lastCommunicationError = '';
          return true;
        } catch (error) {
          this.lastCommunicationError = error?.message || String(error);
        }
      }
      this.reconnecting = false;
      // Keep polling alive so recovery remains automatic after a long outage.
      return false;
    })().finally(() => { if (generation === this.generation) { this.reconnectPromise = null; this.emit(); } });
    this.emit();
  }
}

function mapSample(sample) {
  return Object.freeze({
    sequence: sample.seq,
    time: Number(sample.elapsedMs || 0) / 1000,
    temperature: sample.temperatureC === null ? NaN : Number(sample.temperatureC),
    target: Number(sample.targetC || 0),
    heater: permilleToPwm(sample.heaterPermille),
    fan: permilleToPwm(sample.fanAppliedPermille),
    heaterTarget: permilleToPwm(sample.heaterPermille),
    fanTarget: permilleToPwm(sample.fanDemandPermille),
    ror: NaN,
    phase: phaseForState(sample.state),
    state: STATE_MAP[sample.state] || RoastState.FAILSAFE
  });
}

function permilleToPwm(value) {
  return Math.max(0, Math.min(255, Number(value) * 255 / 1000 || 0));
}

function currentRor(samples) {
  if (samples.length < 2) return NaN;
  const newest = samples.at(-1);
  let reference = null;
  for (const sample of samples) {
    if (sample.time <= newest.time - 30) reference = sample;
    else break;
  }
  return reference && newest.time > reference.time
    ? (newest.temperature - reference.temperature) / (newest.time - reference.time) * 60
    : NaN;
}

function phaseForState(state) {
  return ({
    PREHEAT: 'preparation', READY: 'ready', ROASTING: 'device-roast',
    PAUSED: 'paused', COOLING: 'cooling', INTERRUPTED: 'cooling',
    COMPLETED: 'completed', FAULT: 'failsafe'
  })[state] || 'idle';
}
