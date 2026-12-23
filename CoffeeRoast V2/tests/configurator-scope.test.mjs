import {readFile} from 'node:fs/promises';

const root = new URL('../', import.meta.url);
const [html, app, serial, installer, css, temperatureConfig] = await Promise.all([
  readFile(new URL('index.html', root), 'utf8'),
  readFile(new URL('src/app.js', root), 'utf8'),
  readFile(new URL('src/config-serial.js', root), 'utf8'),
  readFile(new URL('src/firmware-installer.js', root), 'utf8'),
  readFile(new URL('assets/configurator.css', root), 'utf8'),
  readFile(new URL('src/temperature-config.js', root), 'utf8')
]);
const ok = (condition, message) => { if (!condition) throw new Error(`Fehlgeschlagen: ${message}`); };

for (const marker of ['firmwareInstaller', 'configForm', 'configGroups', 'probeEscButton', 'importButton', 'exportButton', 'wifiScanButton', 'wifiNetworkSelect', 'wifiSsid', 'wifiPassphrase', 'wifiSaveButton', 'wifiReachability', 'wifiAddressLink']) {
  ok(html.includes(`id="${marker}"`), `${marker} ist vorhanden`);
}
for (const forbidden of ['roastChart', 'primaryActionButton', 'recipeSelect', 'setpoint', 'Röstkurve', 'Röstplan', 'Auto-Drop', 'Simulation']) {
  ok(!html.includes(forbidden), `${forbidden} wurde aus der Seite entfernt`);
}
for (const forbidden of ['./engine.js', './device-session.js', './standalone-session.js', './serial.js', 'setHeater', 'setFan', 'safeOutputs', 'set setpoint']) {
  ok(!app.includes(forbidden) && !serial.includes(forbidden), `${forbidden} ist nicht im geladenen Clientpfad`);
}
for (const command of ['config schema', 'config read', 'config write ', 'esc probe', 'wifi.scan', 'wifi.status', 'wifi.set']) {
  ok((app + serial + temperatureConfig).includes(command), `${command} wird im geladenen Konfigurationspfad unterstützt`);
}
for (const marker of ['usbVendorId: 0x303a', 'usbProductId: 0x1001',
  'dataTerminalReady', 'requestToSend', 'enterUsbJtagBootloader', 'reopenTargetPort',
  "addEventListener('disconnect'", "addEventListener('connect'", 'reconnectedPort']) {
  ok(installer.includes(marker), `${marker} ist im Software-Bootloaderpfad vorhanden`);
}
ok(html.includes('id="fanSettingsLink"') && app.includes("openRoasterView"), 'Lüftereinstellungen führen zur gemeinsamen Controlleroberfläche');
ok(!app.includes("key: 'fanStartPercent'"), 'keine konkurrierende rohe Lüfterreferenz in der Werkbank');
ok(html.includes('src/firmware-installer.js'), 'eigener Software-Bootloader-Installer ist geladen');
ok(!html.includes('assets/vendor/esp-web-tools-10.4.0/install-button.js'),
  'ungepatchter Vendor-Installer ist nicht direkt geladen');
ok(css.includes('@media(max-width:600px)'), 'mobiler Breakpoint vorhanden');
ok(css.includes('min-height:48px'), 'Touch-Zielflächen vorhanden');
console.log('CoffeeRoast Werkbank: Flash-/Konfigurationsumfang statisch verifiziert');
