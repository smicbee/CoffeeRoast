import fs from 'node:fs';
import assert from 'node:assert/strict';
globalThis.devicePixelRatio = 1;
const html = fs.readFileSync(process.env.COFFEEROAST_UI_SOURCE || new URL('../web/device-ui.html', import.meta.url), 'utf8');
const between = (start, end) => html.slice(html.indexOf(start), html.indexOf(end, html.indexOf(start)));
const helper = between('function actualDisplaySegments', '\n// The full API profile');
const pchip = between('function pchipSlopes', '\nfunction linearFan');
const path = between('function drawInterpolatedDisplayPath', '\nfunction interpolatedTargetCurve');
const target = between('function interpolatedTargetCurve', '\n// The full API profile');
const crossing = between('function curveTemperatureCrossing', '\nfunction drawComparableRecipeCurve');
const comparable = between('function drawComparableRecipeCurve', '\nasync function loadRecipeSparklinePoints');
const editor = between('function drawCurveOnCanvas', '\nfunction drawRecipePreview');
const logSamples = between('function logSampleFrames', '\nfunction logDurationMs');
const logChart = between('function drawLogChart', '\nfunction drawLogOutputChart');
const outputChart = between('function drawLogOutputChart', '\nfunction cancelLogListLoad');
const chart = between('function drawChart', '\nwindow.addEventListener');
class Ctx {
  constructor() { this.ops = []; this.strokes = []; }
  clearRect(...a) { this.ops.push(['clearRect', ...a]); } beginPath() { this.ops.push(['beginPath']); }
  moveTo(...a) { this.ops.push(['moveTo', ...a]); } lineTo(...a) { this.ops.push(['lineTo', ...a]); }
  stroke() { this.strokes.push({style:this.strokeStyle, ops:this.ops.slice(this.ops.findLastIndex(op=>op[0]==='beginPath')+1)}); this.ops.push(['stroke']); } fill() { this.ops.push(['fill']); } closePath() { this.ops.push(['closePath']); }
  arc(...a) { this.ops.push(['arc', ...a]); } fillText(...a) { this.ops.push(['fillText', ...a]); }
  measureText(text) { return { width: String(text).length * 6 }; } createLinearGradient() { return { addColorStop() {} }; }
  save() {} restore() {} translate() {} rotate() {} fillRect() {} strokeRect() {}
}
function makeCanvas() { const context = new Ctx(); return { width: 320, height: 180, isConnected: true, getBoundingClientRect: () => ({ width: 320, height: 180 }), getContext: () => context, context }; }
function makeRuntime({ ui = { recipes: [], selectedId: '', curve: { recipeId: '', points: [] }, history: [] }, selector = () => { throw new Error('unexpected selector'); }, historyFn = () => [] } = {}) {
  const source = [helper, pchip, path, target, crossing, comparable, editor, logSamples, logChart, outputChart, chart].join('\n');
  return new Function('ui', '$', 'recipeMeta', 'fmtTime', 'recipeComparisonScale', 'chartHistory', `${source}; return { interpolatedDisplaySegments, interpolatedTargetCurve, drawComparableRecipeCurve, drawCurveOnCanvas, drawLogChart, drawLogOutputChart, drawChart };`)(
    ui, selector, () => ({ durationMs: 1000, endTempC: 200 }), value => String(value), () => ({ durationMs: 1000, minimumC: 20, maximumC: 228 }), historyFn,
  );
}
const controls = [{ timeMs: 0, targetC: 20 }, { timeMs: 400, targetC: 100 }, { timeMs: 1000, targetC: 180 }];
const runtime = makeRuntime();
const segments = runtime.interpolatedDisplaySegments(controls);
assert.equal(segments.length, 1); assert(segments[0].length > controls.length, 'interpolator must add display samples');
for (const point of controls) assert(segments[0].some(sample => sample.timeMs === point.timeMs && sample.value === point.targetC), 'original control retained');
assert(segments[0].every(point => point.value >= 20 && point.value <= 180), 'PCHIP must not overshoot');
assert.equal(runtime.interpolatedDisplaySegments([null, { timeMs: 0, targetC: 20 }, { timeMs: 0, targetC: 99 }, { timeMs: 100, targetC: 100 }, { timeMs: NaN, targetC: 4 }]).length, 2, 'duplicate timestamps must not be bridged');
assert.equal(runtime.interpolatedDisplaySegments([{ timeMs: 0, targetC: 20 }, { timeMs: 100000, targetC: 100 }], { maxGapMs: 1000 })[0].length, 1, 'large telemetry gaps must not be bridged');
const dense = runtime.interpolatedTargetCurve([[0, 20], [500, 80], [1000, 180]]);
assert(dense.length > 3 && dense.some(point => point[0] === 500 && point[1] === 80), 'built-in recipe controls survive dense interpolation');
const lineOps = c => c.context.ops.filter(op => op[0] === 'lineTo');
let c = makeCanvas(); runtime.drawComparableRecipeCurve(c, controls); assert(lineOps(c).length > controls.length, 'comparable renderer interpolates');
c = makeCanvas(); runtime.drawCurveOnCanvas(c, controls); assert(lineOps(c).length > controls.length, 'editor renderer interpolates');
const logFrames = [
  { type: 'SAMPLE', elapsedMs: 0, temperatureC: 20, targetC: 20, heaterPermille: 0, fanAppliedPermille: 100 },
  { type: 'SAMPLE', elapsedMs: 1000, temperatureC: 40, targetC: 40, heaterPermille: 500, fanAppliedPermille: 200 },
  { type: 'SAMPLE', elapsedMs: 2000, temperatureC: 90, targetC: 90, heaterPermille: 900, fanAppliedPermille: 300 },
  { type: 'SAMPLE', elapsedMs: 100000, temperatureC: 100, targetC: 100, heaterPermille: 100, fanAppliedPermille: 400 },
];
const logCanvas = makeCanvas();
const logUi = { logView: { frames: logFrames } };
const logRuntime = makeRuntime({ ui: logUi, selector: selector => selector === '#logChart' ? logCanvas : null });
logRuntime.drawLogChart(); assert(lineOps(logCanvas).length > 3, 'log temperature/target renderer interpolates and does not bridge its gap');
logCanvas.context.ops.length = 0;
const outputRuntime = makeRuntime({ ui: logUi, selector: selector => selector === '#logOutputChart' ? logCanvas : null });
outputRuntime.drawLogOutputChart(); assert.equal(lineOps(logCanvas).length, 9, 'heater/fan output renderer keeps discrete samples unsmoothed');
const liveCanvas = makeCanvas();
const liveHistory = [{ processElapsedMs: 0, state: 'ROASTING', temperatureC: 20 }, { processElapsedMs: 1000, state: 'ROASTING', temperatureC: 40 }, { processElapsedMs: 2000, state: 'ROASTING', temperatureC: 90 }];
const liveUi = { selectedId: 'r', curve: { recipeId: 'r', durationMs: 2000, points: [[0, 20], [1000, 70], [2000, 150]] } };
const liveRuntime = makeRuntime({ ui: liveUi, selector: selector => selector === '#chart' ? liveCanvas : null, historyFn: () => liveHistory });
liveRuntime.drawChart(); assert(lineOps(liveCanvas).length > 6, 'live chart renders both dense recipe and interpolated actual temperature paths');

// Density alone is not smoothness: reject densely resampled straight polygons.
function assertCurved(stroke, anchors, message) {
  assert(stroke, `${message}: missing curve stroke`);
  const bends = stroke.ops.filter(op => op[0] === 'lineTo').filter(([, x, y]) => {
    const i = anchors.findIndex((point, index) => index && x > anchors[index-1][0] && x < point[0]);
    if (i < 1) return false;
    const [a, b] = [anchors[i-1], anchors[i]];
    const chordY = a[1] + (b[1]-a[1])*(x-a[0])/(b[0]-a[0]);
    return Math.abs(y-chordY) > 0.2;
  });
  assert(bends.length > 0, `${message}: raw straight polygon is not a curved interpolation`);
}
const inputCopy = JSON.stringify(controls);
const missing = [null, {}, [null, 5], [20, null], [30, ''], [40, false], [50, NaN]];
assert.deepEqual(runtime.interpolatedDisplaySegments(missing), [], 'missing values must not become fabricated zero-temperature points');
const helperMiddle = segments[0].find(point => point.timeMs > 190 && point.timeMs < 210);
assert(Math.abs(helperMiddle.value - (20+helperMiddle.timeMs*80/400)) > .5, 'interior sample must differ from piecewise linear polygon');
for (let i=1;i<controls.length;i++) for(const point of segments[0].filter(p=>p.timeMs>=controls[i-1].timeMs&&p.timeMs<=controls[i].timeMs)) {
  assert(point.value>=controls[i-1].targetC&&point.value<=controls[i].targetC,'local interval bounds, not only global bounds');
}
c = makeCanvas(); runtime.drawCurveOnCanvas(c, controls);
assertCurved(c.context.strokes[0], controls.map(p=>[5+p.timeMs/1000*310,175-(p.targetC-20)/160*170]), 'editor');
c = makeCanvas(); runtime.drawComparableRecipeCurve(c, controls);
assertCurved(c.context.strokes.find(s=>s.ops.filter(op=>op[0]==='lineTo').length>10), controls.map(p=>[8+p.timeMs/1000*304,172-(p.targetC-20)/208*164]), 'catalog/detail');
for(const [style, anchors] of [['#c4c9bd', [[0,20],[1000,70],[2000,150]]],['#ff9568', [[0,20],[1000,40],[2000,90]]]]) {
  assertCurved(liveCanvas.context.strokes.find(s=>s.style===style), anchors.map(([t,v])=>[46+t/2000*262,14+136*(1-v/250)]), `live ${style}`);
}
for(const style of ['#c4c9bd','#ff9568']) assertCurved(logCanvas.context.strokes.find(s=>s.style===style), logFrames.map(p=>[46+p.elapsedMs/100000*262,14+136*(1-p.temperatureC/250)]), `journal ${style}`);
assert.equal(JSON.stringify(controls), inputCopy, 'rendering must not alter source controls');

console.log('curve interpolation render regressions passed: helper, built-in, comparable, editor, live, and log paths');
