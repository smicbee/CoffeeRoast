import assert from 'node:assert/strict';
import fs from 'node:fs';
import path from 'node:path';
import {fileURLToPath} from 'node:url';

const root = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..', '..');
const bridgePath = path.join(root, 'CoffeeRoast V2', 'src', 'roaster-usb-bridge.js');
const firmwarePath = path.join(root, 'firmware', 'standalone-v2', 'examples', 'CoffeeRoastStandalone', 'SerialHttpBridge.cpp');
const firmwareHeaderPath = path.join(root, 'firmware', 'standalone-v2', 'examples', 'CoffeeRoastStandalone', 'SerialHttpBridge.h');
const sketchPath = path.join(root, 'firmware', 'standalone-v2', 'examples', 'CoffeeRoastStandalone', 'CoffeeRoastStandalone.ino');
const networkApiPath = path.join(root, 'firmware', 'standalone-v2', 'examples', 'CoffeeRoastStandalone', 'LocalNetworkApi.cpp');
const networkApiHeaderPath = path.join(root, 'firmware', 'standalone-v2', 'examples', 'CoffeeRoastStandalone', 'LocalNetworkApi.h');
const portalHtmlPath = path.join(root, 'CoffeeRoast V2', 'roaster.html');
const portalUiPath = path.join(root, 'CoffeeRoast V2', 'roaster-ui.js');
const portalCssPath = path.join(root, 'CoffeeRoast V2', 'roaster-ui.css');
const source = fs.readFileSync(bridgePath, 'utf8');
const pageHandoff = fs.readFileSync(path.join(root, 'CoffeeRoast V2/src/usb-page-handoff.js'), 'utf8');
const firmware = fs.readFileSync(firmwarePath, 'utf8');
const firmwareHeader = fs.readFileSync(firmwareHeaderPath, 'utf8');
const sketch = fs.readFileSync(sketchPath, 'utf8');
const networkApi = fs.readFileSync(networkApiPath, 'utf8');
const networkApiHeader = fs.readFileSync(networkApiHeaderPath, 'utf8');
const portalHtml = fs.readFileSync(portalHtmlPath, 'utf8');
const portalUi = fs.readFileSync(portalUiPath, 'utf8');
const portalCss = fs.readFileSync(portalCssPath, 'utf8');

const start = source.indexOf('function dechunk(bytes)');
const end = source.indexOf('function assertNotAborted(signal)');
assert.ok(start >= 0 && end > start, 'production HTTP codec must remain extractable');
const codecSource = source.slice(start, end);
const {parseHttpResponse} = new Function(
  'Response', 'Headers', 'TextDecoder',
  `const decoder=new TextDecoder();${codecSource};return {parseHttpResponse};`
)(Response, Headers, TextDecoder);

const encode = value => new TextEncoder().encode(value);
const join = (...parts) => {
  const length = parts.reduce((sum, part) => sum + part.length, 0);
  const result = new Uint8Array(length);
  let offset = 0;
  for (const part of parts) { result.set(part, offset); offset += part.length; }
  return result;
};

const jsonBody = encode('{"recipes":[{"id":"test"}]}');
let response = parseHttpResponse(join(
  encode(`HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: ${jsonBody.length}\r\nConnection: close\r\n\r\n`),
  jsonBody
));
assert.equal(response.status, 200);
assert.deepEqual(await response.json(), {recipes: [{id: 'test'}]});
assert.equal(response.headers.get('connection'), null);
assert.equal(response.headers.get('content-length'), null);

const chunked = encode('5\r\nhello\r\n6\r\n world\r\n0\r\n\r\n');
response = parseHttpResponse(join(
  encode('HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nTransfer-Encoding: chunked\r\n\r\n'),
  chunked
));
assert.equal(await response.text(), 'hello world');
assert.equal(response.headers.get('transfer-encoding'), null);

const binary = Uint8Array.from([0x43, 0x52, 0x52, 0x32, 0x00, 0xff, 0x80, 0x01]);
response = parseHttpResponse(join(
  encode(`HTTP/1.1 200 OK\r\nContent-Type: application/vnd.coffeeroast.recipe-record\r\nContent-Length: ${binary.length}\r\n\r\n`),
  binary
));
assert.deepEqual(new Uint8Array(await response.arrayBuffer()), binary);

response = parseHttpResponse(encode('HTTP/1.1 204 No Content\r\nConnection: close\r\n\r\n'));
assert.equal(response.status, 204);
assert.equal((await response.arrayBuffer()).byteLength, 0);

assert.match(source, /api\.begin \$\{id\} \$\{request\.length\}/);
assert.match(source, /api\.chunk \$\{id\} \$\{offset\}/);
assert.match(source, /api\.commit \$\{id\}/);
assert.match(source, /USB_REQUEST_CHUNK_BYTES = 64/);
assert.match(source, /USB_INTER_REQUEST_DELAY_MS = 100/);
assert.match(source, /await delay\(USB_INTER_REQUEST_DELAY_MS\)/);
assert.match(source, /url\.pathname === '\/api\/v1\/wifi\/scan'/);
assert.match(source, /transport\.request\('wifi\.scan'/);
assert.match(source, /WIFI_SCAN_RESULTS/);
assert.match(source, /return jsonResponse\(usbWifiScan\)/);
assert.match(source, /transport\.request\('wifi\.status'/);
assert.match(source, /wifi\.set \$\{quoteWifiField\(ssid\)\} \$\{quoteWifiField\(passphrase\)\}/);
assert.match(source, /data\?\.event === 'wifi\.persistence'/);
assert.match(source, /data\?\.code === 'WIFI_TEST_FAILED'/);
assert.match(source, /result\.code !== 'WIFI_CONNECTED'/);
assert.match(source, /wifiStatus/);
assert.match(portalHtml, /<a id="conn" aria-disabled="true">Nicht verbunden<\/a>/);
const uiTag = /roaster-ui\.js\?v=([^"']+)/.exec(portalHtml)?.[1];
assert.ok(uiTag, 'controller UI must carry a cache version');
assert.ok(portalHtml.includes(`roaster-usb-bridge.js?v=${uiTag}`), 'transport and UI must share the current cache version');
assert.ok(portalHtml.includes(`machine-settings.css?v=${uiTag}`), 'shared styles must share the current cache version');
assert.match(portalUi, /import \{normalizeWifiIpv4,wifiHttpUrl\}/);
assert.match(portalUi, /waitForControllerAddress\(status\)/);
assert.match(portalUi, /Number\(state\.batchMassG\)<=150/);
assert.match(portalUi, /X-Bean-Mass-Grams':mass/);
assert.match(portalUi, /mass=input\.value/);
assert.match(portalUi, /wifiScanRequestRetry\('\/api\/v1\/wifi\/scan'/);
assert.match(portalHtml, /id="liveMass" type="range" min="90" max="150"/);
assert.doesNotMatch(portalHtml, /id="liveMass" type="range" min="90" max="120"/);
assert.match(networkApi, /validBatchMassG\(static_cast<std::uint32_t>\(beanMassG\)\)/);
assert.match(networkApi, /parseDecimal\(server_\.header\("X-Bean-Mass-Grams"\), coffeeroast::kMaximumBatchMassG/);
assert.match(sketch, /validBatchMassG\(request\.confirmations\.beanMassG\)/);
assert.match(portalUi, /!ui\.wifiBusy&&!ui\.diagActive/);
assert.match(portalCss, /\.connection a\[href\]/);
assert.match(source + pageHandoff, /visibilitychange/);
assert.match(source + pageHandoff, /(?:document|doc)\.hidden/);
assert.match(source, /disconnectUsbForHandoff/);
assert.match(source, /request\.length > 8192/);
assert.match(firmwareHeader, /kMaximumRequestBytes = 8192U/);
assert.match(firmwareHeader, /kMaximumResponseBytes = 131072U/);
assert.match(firmware, /xTaskCreatePinnedToCoreWithCaps/);
assert.match(firmware, /MALLOC_CAP_SPIRAM\s*\|\s*MALLOC_CAP_8BIT/);
assert.match(firmware, /task_ == nullptr && !begin\(\)/);
assert.match(firmware, /MALLOC_CAP_SPIRAM/);
assert.match(firmware, /MALLOC_CAP_8BIT/);
assert.match(firmware, /kWorkerStackBytes = 4096U/);
assert.match(firmware, /serialOutput\.enqueueLine\(line, 512U\)/,
  'response frames reserve acknowledgement capacity in the bounded TX queue');
assert.match(firmware, /vTaskDelay\(pdMS_TO_TICKS\(1U\)\)/,
  'worker-only queue backpressure yields rather than spinning');
assert.doesNotMatch(firmware, /Serial\.(?:print|println|write)\(/,
  'all bridge output must use the partial-write-safe owner');
assert.match(firmware, /if \(buffer_ == nullptr\)[\s\S]*heap_caps_malloc\(kMaximumRequestBytes, MALLOC_CAP_8BIT\)/);
assert.doesNotMatch(firmwareHeader, /staging_\{nullptr\}|request_\{nullptr\}/);
assert.match(firmwareHeader, /std::uint8_t\* buffer_\{nullptr\}/);
assert.doesNotMatch(firmware, /std::memcpy\(request_, staging_/);
assert.match(firmware, /IPAddress loopback\(127, 0, 0, 1\)/);
assert.match(firmware, /stationAvailable \? WiFi\.localIP\(\) : WiFi\.softAPIP\(\)/);
assert.match(firmware, /client\.connect\(loopback, 80U, 250\)/);
assert.match(firmware, /client\.connect\(activeAddress, 80U, 500\)/);
assert.doesNotMatch(firmware, /client\.flush\(\)/);
assert.match(sketch, /if \(serialHttpBridge\.handleLine\(line\)\) return;/);
assert.doesNotMatch(sketch, /\(void\)serialHttpBridge\.begin\(\);/);
assert.match(sketch, /usbHttpBridge/);
assert.match(sketch, /std::copy\(activeRecipeId\.begin\(\), activeRecipeId\.end\(\), value\.activeRecipeId\.begin\(\)\)/);
assert.match(networkApi, /remote == IPAddress\(127U, 0U, 0U, 1U\)/);
assert.match(networkApi, /remote == WiFi\.localIP\(\)/);
assert.match(networkApi, /remote == WiFi\.softAPIP\(\)/);
assert.match(networkApi, /localInterfaceSelfRequest &&/);
assert.match(networkApi, /header\("X-CoffeeRoast-Web"\) == "1"/);
assert.match(networkApiHeader, /bool usbSelfRequest\{false\}/);
assert.match(networkApiHeader, /bool usbSelfRequestAllowed\(\)/);
assert.match(networkApi, /controlHandler_\(action, clientId\.data\(\), leaseToken,\s*usbSelfRequestAllowed\(\)\)/);
assert.match(networkApi, /controlHandler_\(action, "local-web", leaseToken, false\)/);
assert.match(sketch, /return !recoveryApActive \|\| \(recoveryApAutomatic && usbSelfRequest\);/);
assert.equal(
  (sketch.match(/recoveryApAllowsControl\(request\.confirmations\.usbSelfRequest\)/g) ?? []).length,
  2,
  'preview and calibration start must both use bounded USB provenance'
);
assert.match(sketch, /beginLoggedRun\(nowMs, request\.confirmations\.usbSelfRequest\)/);
assert.match(sketch, /request\.usbSelfRequest = usbSelfRequest/);
assert.match(sketch, /executeNetworkControl\(request\.action,\s*request\.usbSelfRequest\)/);
assert.doesNotMatch(sketch, /bool beginLoggedRun\(std::uint32_t nowMs\) \{/);

console.log('CoffeeRoast USB-HTTP: Framing, chunked JSON und Binärantworten OK');
