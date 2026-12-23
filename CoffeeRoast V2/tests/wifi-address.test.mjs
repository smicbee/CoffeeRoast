import {normalizeWifiIpv4, wifiHttpUrl} from '../src/wifi-address.js';

const cases = [
  ['192.168.1.50', '192.168.1.50'],
  ['10.0.0.7', '10.0.0.7'],
  ['172.31.255.254', '172.31.255.254'],
  ['169.254.4.9', '169.254.4.9'],
  [' 10.0.0.7 ', null],
  ['192.168.001.050', null],
  ['8.8.8.8', null],
  ['172.32.0.1', null],
  ['0.0.0.0', null],
  ['999.1.2.3', null],
  ['192.168.1.1/path', null],
  ['javascript:alert(1)', null],
  ['', null],
  [null, null]
];
for (const [input, expected] of cases) {
  if (normalizeWifiIpv4(input) !== expected) throw new Error(`IPv4-Normalisierung fehlgeschlagen: ${input}`);
}
if (wifiHttpUrl('192.168.1.50') !== 'http://192.168.1.50/') throw new Error('HTTP-Gerätelink falsch');
if (wifiHttpUrl('192.168.1.50#x') !== null) throw new Error('Ungeprüfte URL wurde zugelassen');
console.log('CoffeeRoast WLAN-Adresse: validierte IPv4-Anzeige und sicherer HTTP-Link bestanden');
