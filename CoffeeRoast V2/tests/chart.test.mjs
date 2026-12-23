import assert from 'node:assert/strict';
import {formatTime, smoothRorForDisplay} from '../src/chart.js';

assert.equal(formatTime(0), '00:00');
assert.equal(formatTime(125.4), '02:05');

const raw = [
  {time: 0, ror: 4},
  {time: 1, ror: 5},
  {time: 2, ror: 90},
  {time: 2, ror: 6},
  {time: 3, ror: 7},
  {time: 4, ror: Number.NaN}
];
const before = structuredClone(raw);
const smoothed = smoothRorForDisplay(raw);

assert.deepEqual(raw.map(({time, ror}) => [time, Number.isNaN(ror) ? 'NaN' : ror]), before.map(({time, ror}) => [time, Number.isNaN(ror) ? 'NaN' : ror]), 'Rohdaten dürfen nicht verändert werden');
assert.equal(smoothed.filter(point => point.time === 2).length, 1, 'Doppelte Zeitpunkte werden für die Anzeige zusammengeführt');
assert.ok(smoothed.every(point => Number.isFinite(point.value)), 'Nur endliche Anzeigewerte');
assert.ok(Math.max(...smoothed.map(point => point.value)) <= 30, 'RoR-Anzeige bleibt innerhalb der beschrifteten Achse');
assert.ok(Math.min(...smoothed.map(point => point.value)) >= -10, 'Negative RoR-Anzeige bleibt innerhalb der beschrifteten Achse');

console.log('CoffeeRoast Chart-Anzeige: Formatierung, Median-RoR und Deduplizierung OK');
