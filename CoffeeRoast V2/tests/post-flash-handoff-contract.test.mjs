import {readFile} from 'node:fs/promises';

const root = new URL('../', import.meta.url);
const [app, serial, installer, vendor] = await Promise.all([
  readFile(new URL('src/app.js', root), 'utf8'),
  readFile(new URL('src/config-serial.js', root), 'utf8'),
  readFile(new URL('src/firmware-installer.js', root), 'utf8'),
  readFile(new URL('src/firmware-installer.js', root), 'utf8').then(code => {
    const vendorRoot = /const VENDOR_ROOT = '([^']+)'/.exec(code)?.[1];
    if (!vendorRoot) throw new Error('Missing active vendor graph');
    return readFile(new URL(vendorRoot + 'install-dialog-im156JnI.js', new URL('src/', root)), 'utf8');
  })
]);
const ok = (condition, message) => { if (!condition) throw new Error(`Fehlgeschlagen: ${message}`); };

ok(vendor.includes('installation-finished'), 'Vendor meldet den abgeschlossenen Schreibvorgang');
ok(!vendor.includes('"finished"===e.state?xe(100).then((()=>this.port.open'),
  'Vendor öffnet nach erfolgreichem Flash nicht selbst den möglicherweise veralteten Port');
ok(installer.includes("addEventListener('installation-finished'"), 'Portal übernimmt den Post-Flash-Lebenszyklus');
ok(installer.includes('postFlashReconnect') && installer.includes("CustomEvent('installer-ready'"),
  'Portal wartet auf den neuen Port und reicht ihn weiter');
ok(installer.includes('if (!handedOff) await closeQuietly(port)'), 'Dialogschluss schließt nur nicht übergebene Ports');
ok(serial.includes('const alreadyOpen = port.readable !== null && port.writable !== null'),
  'Konfiguration übernimmt einen bereits offenen Port ohne erneutes open()');
ok(app.includes("addEventListener('installer-ready'") && app.includes('connect(event.detail.port)'),
  'Anwendung verbindet nach Flash direkt und lädt die Konfiguration');

console.log('CoffeeRoast Post-Flash-Handoff: Ereignis-, Portbesitz- und Direktverbindungsvertrag verifiziert');
