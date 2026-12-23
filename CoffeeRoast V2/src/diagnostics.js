const ENDPOINT = '/api/flash-telemetry';
const DETAIL_KEYS = new Set([
  'stage', 'state', 'level', 'message', 'errorName', 'errorMessage',
  'usbVendorId', 'usbProductId', 'progress', 'firmwareVersion',
  'manifestVersion', 'hadDisconnect', 'hadConnect', 'connected'
]);
const sessionId = globalThis.crypto?.randomUUID?.() ||
  `web-${Date.now().toString(36)}-${Math.random().toString(36).slice(2, 14)}`;
let sequence = 0;

function cleanString(value, limit = 400) {
  return String(value ?? '').replace(/[\r\n\u0000-\u001f]+/g, ' ').slice(0, limit);
}

function cleanDetail(input) {
  const detail = {};
  if (!input || typeof input !== 'object') return detail;
  for (const [key, value] of Object.entries(input)) {
    if (!DETAIL_KEYS.has(key)) continue;
    if (typeof value === 'string') detail[key] = cleanString(value);
    else if (typeof value === 'boolean') detail[key] = value;
    else if (typeof value === 'number' && Number.isFinite(value)) detail[key] = value;
  }
  return detail;
}

export function reportDiagnostic(event, detail = {}) {
  const payload = {
    sessionId,
    sequence: sequence += 1,
    event: cleanString(event, 64),
    client: {
      userAgent: cleanString(navigator.userAgent, 320),
      platform: cleanString(navigator.userAgentData?.platform || navigator.platform, 80),
      language: cleanString(navigator.language, 24)
    },
    detail: cleanDetail(detail)
  };
  try {
    fetch(ENDPOINT, {
      method: 'POST',
      headers: {'Content-Type': 'application/json'},
      body: JSON.stringify(payload),
      credentials: 'omit',
      cache: 'no-store',
      keepalive: true
    }).catch(() => {});
  } catch {}
}

export const diagnosticSessionId = sessionId;
