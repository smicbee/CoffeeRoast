const encoder = new TextEncoder();

export class ConfigSerialTransport {
  constructor(onLog = () => {}) {
    this.port = null;
    this.reader = null;
    this.readBuffer = '';
    this.lines = [];
    this.waiters = [];
    this.onLog = onLog;
    this.connected = false;
    this.readError = null;
    this.portName = 'USB-Controller';
    this.operationQueue = Promise.resolve();
    this.readLoopPromise = null;
    this.connectionGeneration = 0;
    this.streamGeneration = 0;
    this.activeOperation = null;
  }

  static isSupported() { return 'serial' in navigator; }

  async connect(portOrRequest = true) {
    // A request from the previous connection must finish unwinding before the
    // next handshake can own the port. disconnect() already rejects its reads.
    await this.operationQueue;
    if (!ConfigSerialTransport.isSupported()) throw new Error('Web Serial wird von diesem Browser nicht unterstützt. Bitte Chrome oder Edge verwenden.');
    const isExplicitPort = typeof portOrRequest === 'object' && portOrRequest;
    let lastError = null;
    for (let attempt = 0; attempt < 3; attempt += 1) {
      const grantedPorts = typeof navigator.serial.getPorts === 'function' ? await navigator.serial.getPorts() : [];
      const grantedController = grantedPorts.find(candidate => {
        const info = candidate.getInfo?.() || {};
        return info.usbVendorId === 0x303a && info.usbProductId === 0x1001;
      });
      const port = isExplicitPort
        ? portOrRequest
        : portOrRequest
          ? grantedController || await navigator.serial.requestPort({filters: [{usbVendorId: 0x303a, usbProductId: 0x1001}]})
          : grantedController || grantedPorts[0];
      if (!port) throw new Error('Noch kein Controller für diese Website freigegeben.');
      try {
        this.readError = null;
        const alreadyOpen = port.readable !== null && port.writable !== null;
        if (!alreadyOpen) {
          await port.open({baudRate: 115200, dataBits: 8, stopBits: 1, parity: 'none', flowControl: 'none', bufferSize: 4096});
        }
        this.port = port;
        this.connected = true;
        this.connectionGeneration += 1;
        this.readBuffer = '';
        this.lines.length = 0;
        const info = port.getInfo?.() || {};
        this.portName = info.usbVendorId ? `USB ${hex(info.usbVendorId)}:${hex(info.usbProductId || 0)}` : 'Serieller Controller';
        // Claim the queue before the first await: polling can see connected
        // while DTR/hello are still pending. It must never interleave writes.
        await this.runExclusive(async () => {
          this.readLoopPromise = this.readLoop(port, this.connectionGeneration);
          try { await port.setSignals?.({dataTerminalReady: true, requestToSend: false}); } catch {}
          await this.handshake();
        });
        return;
      } catch (error) {
        lastError = error;
        await this.disconnect();
        if (isExplicitPort || attempt === 2 || error?.name !== 'NetworkError') throw error;
        await delay(1400);
      }
    }
    throw lastError;
  }

  async handshake(timeout = 10000) {
    const deadline = performance.now() + timeout;
    await delay(900);
    while (performance.now() < deadline) {
      if (this.readError) throw this.readError;
      await this.writeRaw('hello');
      try {
        return await this.readMatchingLine(isCoffeeRoastHello, Math.min(1500, Math.max(100, deadline - performance.now())));
      } catch (error) {
        if (this.readError) throw this.readError;
        if (error?.name === 'NetworkError') throw error;
      }
      await delay(250);
    }
    throw new Error('Der CoffeeRoast-Controller antwortet nicht. Andere Serial-Monitore schließen und erneut versuchen.');
  }

  async readLoop(port = this.port, generation = this.connectionGeneration) {
    const current = () => this.connected && this.port === port && this.connectionGeneration === generation;
    let consecutiveErrors = 0;
    while (current()) {
      let reader = null;
      let recoverable = false;
      try {
        if (!port.readable) throw new Error('USB-Eingang ist nicht mehr verfügbar');
        reader = port.readable.getReader();
        this.reader = reader;
        this.readError = null;
        const decoder = new TextDecoder();
        while (current()) {
          const {value, done} = await reader.read();
          if (!current()) break;
          if (done) throw new Error('USB-Eingang wurde geschlossen');
          if (value?.length) consecutiveErrors = 0;
          this.readBuffer += decoder.decode(value, {stream: true});
          const chunks = this.readBuffer.split(/\r?\n/);
          this.readBuffer = chunks.pop() || '';
          chunks.forEach(line => this.pushLine(line.trim()));
        }
      } catch (error) {
        if (current()) {
          this.readError = error;
          this.streamGeneration += 1;
          this.readBuffer = '';
          this.lines.length = 0;
          this.rejectWaiters(error);
          this.onLog(`Lesefehler: ${error.message}`);
          // Web Serial replaces the readable stream after a non-fatal error.
          // Reacquire only that stream: never reopen the port or replay writes.
          recoverable = !!port.readable && ++consecutiveErrors < 3;
        }
      } finally {
        try { reader?.releaseLock(); } catch {}
        if (this.reader === reader) this.reader = null;
      }
      if (!current() || !recoverable) return;
      await delay(50);
    }
  }

  rejectWaiters(error) {
    this.waiters.splice(0).forEach(waiter => {
      clearTimeout(waiter.timer);
      waiter.reject(error);
    });
  }

  assertReadableOperation() {
    if (this.activeOperation &&
        (this.activeOperation.connection !== this.connectionGeneration ||
         this.activeOperation.stream !== this.streamGeneration)) {
      throw new Error('USB-Übertragung unterbrochen; Befehl wird nicht wiederholt');
    }
    if (this.readError) throw this.readError;
  }

  pushLine(line) {
    if (!line) return;
    const waiter = this.waiters.shift();
    if (waiter) waiter.resolve(line); else this.lines.push(line);
  }

  readLine(timeout = 1500) {
    try { this.assertReadableOperation(); } catch (error) { return Promise.reject(error); }
    if (this.lines.length) return Promise.resolve(this.lines.shift());
    return new Promise((resolve, reject) => {
      const waiter = {resolve: value => { clearTimeout(waiter.timer); resolve(value); }, reject};
      waiter.timer = setTimeout(() => {
        const index = this.waiters.indexOf(waiter);
        if (index >= 0) this.waiters.splice(index, 1);
        reject(new Error('Zeitüberschreitung bei Controller-Antwort'));
      }, timeout);
      this.waiters.push(waiter);
    });
  }

  async writeRaw(command) {
    this.assertReadableOperation();
    if (!this.connected || !this.port?.writable) throw new Error('Controller nicht verbunden');
    const writer = this.port.writable.getWriter();
    try { await writer.write(encoder.encode(`${command}\n`)); }
    finally { writer.releaseLock(); }
  }

  runExclusive(operation) {
    const connection = this.connectionGeneration;
    const execute = async () => {
      if (connection !== this.connectionGeneration) throw new Error('Verbindung wurde gewechselt');
      this.assertReadableOperation();
      const owner = {connection, stream: this.streamGeneration};
      this.activeOperation = owner;
      try {
        const result = await operation();
        this.assertReadableOperation();
        return result;
      } finally {
        if (this.activeOperation === owner) this.activeOperation = null;
      }
    };
    const result = this.operationQueue.then(execute, execute);
    this.operationQueue = result.catch(() => {});
    return result;
  }

  async readMatchingLine(validator, timeout = 1500) {
    const deadline = performance.now() + timeout;
    while (performance.now() < deadline) {
      const line = await this.readLine(Math.max(100, deadline - performance.now()));
      if (validator(line)) return line;
    }
    throw new Error('Zeitüberschreitung bei passender Controller-Antwort');
  }

  async request(command, validator = () => true, timeout = 1500) {
    return this.runExclusive(async () => {
      // A timed-out read has no way to retract bytes already in the USB CDC
      // stream. Discard anything that arrived after the previous transaction;
      // apiFetch additionally matches its framed HTTP replies by transaction ID.
      // Never retry a command here: callers must decide whether a mutation is
      // safe to repeat after an uncertain write.
      this.lines.length = 0;
      await this.writeRaw(command);
      return this.readMatchingLine(validator, timeout);
    });
  }

  async disconnect() {
    const port = this.port;
    if (!port) return;
    const loop = this.readLoopPromise;
    this.connected = false;
    this.connectionGeneration += 1;
    this.readBuffer = '';
    this.lines.length = 0;
    this.rejectWaiters(new Error('Verbindung getrennt'));
    try { await this.reader?.cancel(); } catch {}
    // Await the old reader's finally before closing/reopening the same port.
    try { await loop; } catch {}
    try { await port.close(); } catch {}
    if (this.port === port) this.port = null;
    if (this.readLoopPromise === loop) this.readLoopPromise = null;
  }
}

function hex(value) { return Number(value).toString(16).padStart(4, '0'); }
function delay(ms) { return new Promise(resolve => setTimeout(resolve, ms)); }
function isCoffeeRoastHello(line) {
  if (line.trim().toLowerCase() === 'popcorn roaster') return true;
  try { return JSON.parse(line)?.product === 'CoffeeRoast'; }
  catch { return false; }
}
