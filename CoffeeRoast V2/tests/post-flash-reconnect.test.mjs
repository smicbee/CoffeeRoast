if (!globalThis.navigator) Object.defineProperty(globalThis, 'navigator', {value: {}, configurable: true});
if (!globalThis.HTMLElement) globalThis.HTMLElement = class {};
if (!globalThis.customElements) globalThis.customElements = {define() {}};

const serialEvents = new EventTarget();
serialEvents.getPorts = async () => { throw new Error('Nach beobachtetem Disconnect darf der veraltete Portcache nicht verwendet werden.'); };
navigator.serial = serialEvents;

let previousClosed = 0;
let staleOpened = 0;
let freshOpened = 0;
const info = () => ({usbVendorId: 0x303a, usbProductId: 0x1001});
const previousPort = {
  readable: {}, writable: {}, getInfo: info,
  close: async () => { previousClosed += 1; previousPort.readable = null; previousPort.writable = null; },
  open: async () => { staleOpened += 1; }
};
const freshPort = {
  readable: null, writable: null, getInfo: info,
  close: async () => {},
  open: async () => { freshOpened += 1; freshPort.readable = {}; freshPort.writable = {}; }
};
const {watchTargetReconnect, reopenTargetPort} = await import('../src/firmware-installer.js');
const reconnect = watchTargetReconnect(previousPort);
for (const [type, port] of [['disconnect', previousPort], ['connect', freshPort]]) {
  const event = new Event(type);
  Object.defineProperty(event, 'port', {value: port});
  serialEvents.dispatchEvent(event);
}
const reopened = await reopenTargetPort(previousPort, reconnect, 500);
if (reopened !== freshPort || previousClosed !== 1 || freshOpened !== 1 || staleOpened !== 0) {
  throw new Error('Der Reconnect-Handoff hat nicht ausschließlich das frische Event-Portobjekt übernommen.');
}
console.log('CoffeeRoast Post-Flash-Reconnect: frisches connect-Event-Portobjekt exklusiv übernommen');
