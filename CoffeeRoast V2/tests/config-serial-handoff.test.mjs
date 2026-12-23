if (!globalThis.navigator) Object.defineProperty(globalThis, 'navigator', {value: {}, configurable: true});
const encoder = new TextEncoder();
let controller;
const readable = new ReadableStream({start(value) { controller = value; }});
const writable = new WritableStream({write(chunk) {
  const command = new TextDecoder().decode(chunk).trim();
  if (command === 'hello') controller.enqueue(encoder.encode('{"product":"CoffeeRoast","firmware":"2.0.0-core135","protocol":5}\n'));
}});
let openCalls = 0;
const alreadyOpenPort = {
  readable,
  writable,
  open: async () => { openCalls += 1; throw new Error('Der bereits offene Handoff-Port darf nicht erneut geöffnet werden.'); },
  close: async () => {},
  setSignals: async () => {},
  getInfo: () => ({usbVendorId: 0x303a, usbProductId: 0x1001})
};
navigator.serial = {requestPort: async () => alreadyOpenPort, getPorts: async () => [alreadyOpenPort]};
const {ConfigSerialTransport} = await import('../src/config-serial.js');
const transport = new ConfigSerialTransport();
await transport.connect(alreadyOpenPort);
if (!transport.connected || transport.port !== alreadyOpenPort || openCalls !== 0) {
  throw new Error('Der bereits offene Post-Flash-Port wurde nicht direkt übernommen.');
}
await transport.disconnect();
console.log('CoffeeRoast ConfigSerial: bereits offener Post-Flash-Port direkt übernommen');
