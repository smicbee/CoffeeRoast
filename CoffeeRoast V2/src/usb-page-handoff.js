const KEY = 'coffeeroast.usbHandoff.v1';
const TTL = 30000;

export async function releaseForRoaster({transport, disconnect, storage, now = Date.now}) {
  storage.removeItem(KEY);
  if (!transport?.connected) return false;
  const info = transport.port?.getInfo?.() || {};
  await disconnect();
  if (Number.isInteger(info.usbVendorId) && Number.isInteger(info.usbProductId)) {
    storage.setItem(KEY, JSON.stringify({usbVendorId: info.usbVendorId, usbProductId: info.usbProductId, at: now()}));
    return true;
  }
  return false;
}

export async function consumeRoasterPort({serial, storage, now = Date.now, wait = ms => new Promise(r => setTimeout(r, ms))}) {
  const raw = storage.getItem(KEY);
  storage.removeItem(KEY); // One navigation, never a standing auto-connect preference.
  if (!raw || !serial?.getPorts) return null;
  let marker;
  try { marker = JSON.parse(raw); } catch { return null; }
  if (!marker || !Number.isFinite(marker.at) || now() < marker.at || now() - marker.at > TTL ||
      !Number.isInteger(marker.usbVendorId) || !Number.isInteger(marker.usbProductId)) return null;
  for (let attempt = 0; attempt < 3; attempt++) {
    const ports = (await serial.getPorts()).filter(port => {
      const info = port.getInfo?.() || {};
      return info.usbVendorId === marker.usbVendorId && info.usbProductId === marker.usbProductId;
    });
    if (ports.length) return ports.length === 1 ? ports[0] : null;
    if (attempt < 2) await wait(1400);
  }
  return null;
}

// Defer marker consumption until this document can actually own the device.
export async function waitForVisible(doc) {
  if (!doc.hidden) return;
  await new Promise(resolve => {
    const visible = () => {
      if (!doc.hidden) { doc.removeEventListener('visibilitychange', visible); resolve(); }
    };
    doc.addEventListener('visibilitychange', visible);
    visible();
  });
}

export async function connectHandoff({getPort, connect, visible = () => true, wait = ms => new Promise(r => setTimeout(r, ms)), attempts = 3}) {
  for (let attempt = 0; attempt < attempts; attempt++) {
    if (!visible()) return false;
    const port = await getPort();
    if (port && await connect(port)) return true;
    if (attempt + 1 < attempts) await wait(1400);
  }
  return false;
}
