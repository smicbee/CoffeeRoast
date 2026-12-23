export function normalizeWifiIpv4(value) {
  if (typeof value !== 'string') return null;
  const text = value;
  const parts = text.split('.');
  if (parts.length !== 4) return null;
  const numbers = parts.map(part => /^\d{1,3}$/.test(part) && !(part.length > 1 && part[0] === '0') ? Number(part) : NaN);
  if (numbers.some(number => !Number.isInteger(number) || number < 0 || number > 255)) return null;
  const [first, second] = numbers;
  const local = first === 10 || (first === 172 && second >= 16 && second <= 31) ||
    (first === 192 && second === 168) || (first === 169 && second === 254);
  if (!local) return null;
  return numbers.join('.');
}

export function wifiHttpUrl(value) {
  const ip = normalizeWifiIpv4(value);
  return ip ? `http://${ip}/` : null;
}
