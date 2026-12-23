export class RoastChart {
  constructor(canvas, tooltip) {
    this.canvas = canvas;
    this.tooltip = tooltip;
    this.snapshot = null;
    this.view = { minX: 0, maxX: 900, minY: 0, maxY: 260 };
    this.userZoomed = false;
    this.focusTime = 0;
    this.resizeObserver = new ResizeObserver(() => this.draw());
    this.resizeObserver.observe(canvas);
    canvas.addEventListener('pointermove', event => this.pointer(event));
    canvas.addEventListener('pointerdown', event => this.pointer(event));
    canvas.addEventListener('pointerleave', () => { tooltip.hidden = true; });
    canvas.addEventListener('wheel', event => this.zoom(event), { passive: false });
    canvas.addEventListener('keydown', event => this.keyboard(event));
  }

  setData(snapshot) {
    this.snapshot = snapshot;
    const duration = snapshot.recipe?.duration || Math.max(600, snapshot.elapsed || 0);
    if (!this.userZoomed) {
      this.view.maxX = Math.max(600, Math.ceil(duration / 60) * 60);
      if (snapshot.elapsed > this.view.maxX * .96) this.view.maxX = Math.ceil((snapshot.elapsed + 120) / 60) * 60;
    }
    this.draw();
  }

  reset() {
    this.userZoomed = false;
    this.view = {
      minX: 0,
      maxX: Math.max(600, Math.ceil((this.snapshot?.recipe?.duration || this.snapshot?.elapsed || 900) / 60) * 60),
      minY: 0,
      maxY: 260
    };
    this.draw();
  }

  size() {
    const rect = this.canvas.getBoundingClientRect();
    const dpr = Math.min(2, devicePixelRatio || 1);
    const pixelWidth = Math.max(1, Math.round(rect.width * dpr));
    const pixelHeight = Math.max(1, Math.round(rect.height * dpr));
    if (this.canvas.width !== pixelWidth || this.canvas.height !== pixelHeight) {
      this.canvas.width = pixelWidth;
      this.canvas.height = pixelHeight;
    }
    return { w: rect.width, h: rect.height, dpr };
  }

  layout(w, h) {
    const compact = w < 520;
    const p = { l: compact ? 38 : 52, r: compact ? 38 : 50, t: 28, b: 28 };
    const outputHeight = compact ? 48 : 58;
    const outputGap = 11;
    const mainBottom = Math.max(p.t + 100, h - p.b - outputHeight - outputGap);
    return {
      p,
      plotLeft: p.l,
      plotRight: w - p.r,
      plotWidth: Math.max(1, w - p.l - p.r),
      mainTop: p.t,
      mainBottom,
      mainHeight: Math.max(1, mainBottom - p.t),
      heaterTop: mainBottom + outputGap,
      heaterHeight: Math.floor((outputHeight - 5) / 2),
      fanTop: mainBottom + outputGap + Math.floor((outputHeight - 5) / 2) + 5,
      fanHeight: Math.floor((outputHeight - 5) / 2)
    };
  }

  draw() {
    const { w, h, dpr } = this.size();
    if (w < 2 || h < 2) return;
    const ctx = this.canvas.getContext('2d');
    const area = this.layout(w, h);
    ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
    ctx.clearRect(0, 0, w, h);
    ctx.font = `${w < 520 ? 9 : 10}px IBM Plex Mono, monospace`;
    ctx.lineWidth = 1;

    const x = value => area.plotLeft + (value - this.view.minX) / (this.view.maxX - this.view.minX) * area.plotWidth;
    const tempY = value => area.mainBottom - (value - this.view.minY) / (this.view.maxY - this.view.minY) * area.mainHeight;
    const rorY = value => area.mainBottom - (value + 10) / 40 * area.mainHeight;

    this.drawPhaseBands(ctx, area, x);
    this.drawGrid(ctx, area, x, tempY, rorY, w, h);
    this.drawOutputBackgrounds(ctx, area);

    if (!this.snapshot) return;
    const snapshot = this.snapshot;
    ctx.save();
    ctx.beginPath();
    ctx.rect(area.plotLeft, area.mainTop, area.plotWidth, area.mainHeight);
    ctx.clip();
    if (snapshot.recipe) {
      drawSeries(ctx, snapshot.recipe.profile.map((value, time) => ({ time, value })), x, tempY, themeColor('--accent', '#ef6a32'), 2, this.view, [7, 5]);
    }
    drawSeries(ctx, snapshot.samples.map(sample => ({ time: sample.time, value: sample.temperature })), x, tempY, themeColor('--chart-actual', '#e9fbfc'), 2.8, this.view);
    drawSeries(ctx, smoothRorForDisplay(snapshot.samples), x, rorY, themeColor('--yellow', '#f0c85b'), 1.8, this.view);
    this.drawFirstCrack(ctx, area, tempY);
    ctx.restore();

    this.drawOutputBand(ctx, snapshot.samples, 'heater', area, area.heaterTop, area.heaterHeight, x, themeColor('--red', '#ff625e'));
    this.drawOutputBand(ctx, snapshot.samples, 'fan', area, area.fanTop, area.fanHeight, x, themeColor('--blue', '#69a9ff'));
    this.drawCurrentCursor(ctx, snapshot, area, x, tempY);
  }

  drawGrid(ctx, area, x, tempY, rorY, w, h) {
    for (let temp = 0; temp <= this.view.maxY; temp += 20) {
      const yy = tempY(temp);
      const major = temp % 40 === 0;
      ctx.strokeStyle = themeColor(major ? '--chart-grid' : '--chart-grid-soft', major ? '#283239' : '#1b242a');
      ctx.globalAlpha = major ? 1 : .7;
      ctx.beginPath();
      ctx.moveTo(area.plotLeft, yy);
      ctx.lineTo(area.plotRight, yy);
      ctx.stroke();
      if (major) {
        ctx.globalAlpha = 1;
        ctx.fillStyle = themeColor('--chart-label', '#9aa7ad');
        ctx.textAlign = 'right';
        ctx.fillText(String(temp), area.plotLeft - 8, yy + 3);
      }
    }
    ctx.globalAlpha = 1;
    for (let ror = -10; ror <= 30; ror += 10) {
      ctx.fillStyle = themeColor('--yellow', '#f0c85b');
      ctx.textAlign = 'left';
      ctx.globalAlpha = .78;
      ctx.fillText(`${ror > 0 ? '+' : ''}${ror}`, area.plotRight + 7, rorY(ror) + 3);
    }
    ctx.globalAlpha = 1;

    const span = this.view.maxX - this.view.minX;
    const step = niceTimeStep(span, area.plotWidth);
    const first = Math.ceil(this.view.minX / step) * step;
    for (let second = first; second <= this.view.maxX; second += step) {
      const xx = x(second);
      ctx.strokeStyle = themeColor('--chart-grid-soft', '#1b242a');
      ctx.beginPath();
      ctx.moveTo(xx, area.mainTop);
      ctx.lineTo(xx, area.fanTop + area.fanHeight);
      ctx.stroke();
      ctx.fillStyle = themeColor('--chart-label', '#9aa7ad');
      ctx.textAlign = 'center';
      ctx.fillText(formatTime(second), xx, h - 9);
    }
    ctx.strokeStyle = themeColor('--chart-grid', '#283239');
    ctx.beginPath();
    ctx.moveTo(area.plotLeft, area.mainBottom + 5);
    ctx.lineTo(area.plotRight, area.mainBottom + 5);
    ctx.stroke();
  }

  drawPhaseBands(ctx, area, x) {
    const samples = this.snapshot?.samples || [];
    if (!samples.length) return;
    const colors = {
      charging: '#69a9ff', drying: '#d4aa45', maillard: '#b8753c',
      'first-crack': '#ef6a32', development: '#d44d2c', 'second-crack': '#ff625e',
      preparation: '#69a9ff', ready: '#78d59a', cooling: '#62d7df'
    };
    ctx.save();
    ctx.beginPath();
    ctx.rect(area.plotLeft, area.mainTop, area.plotWidth, area.mainHeight);
    ctx.clip();
    let start = samples[0].time;
    let phase = samples[0].phase;
    const paint = end => {
      const color = colors[phase];
      if (!color || end <= start) return;
      ctx.save();
      ctx.fillStyle = color;
      ctx.globalAlpha = .045;
      ctx.fillRect(x(start), area.mainTop, x(end) - x(start), area.mainHeight);
      ctx.restore();
    };
    for (const sample of samples) {
      if (sample.phase !== phase) { paint(sample.time); start = sample.time; phase = sample.phase; }
    }
    paint(samples[samples.length - 1].time);
    ctx.restore();
  }

  drawOutputBackgrounds(ctx, area) {
    for (const [label, top, height, color] of [
      ['H', area.heaterTop, area.heaterHeight, themeColor('--red', '#ff625e')],
      ['F', area.fanTop, area.fanHeight, themeColor('--blue', '#69a9ff')]
    ]) {
      ctx.fillStyle = themeColor('--chart-grid-soft', '#1b242a');
      ctx.globalAlpha = .7;
      ctx.fillRect(area.plotLeft, top, area.plotWidth, height);
      ctx.globalAlpha = 1;
      ctx.fillStyle = color;
      ctx.textAlign = 'right';
      ctx.fillText(label, area.plotLeft - 9, top + height - 4);
    }
  }

  drawOutputBand(ctx, samples, key, area, top, height, x, color) {
    const points = samples.filter(sample => Number.isFinite(sample[key]) && sample.time >= this.view.minX && sample.time <= this.view.maxX);
    if (!points.length) return;
    const valueY = value => top + height - clamp(value / 255, 0, 1) * height;
    ctx.save();
    ctx.beginPath();
    ctx.rect(area.plotLeft, top, area.plotWidth, height);
    ctx.clip();
    ctx.beginPath();
    ctx.moveTo(x(points[0].time), top + height);
    for (const point of points) ctx.lineTo(x(point.time), valueY(point[key]));
    ctx.lineTo(x(points[points.length - 1].time), top + height);
    ctx.closePath();
    ctx.fillStyle = color;
    ctx.globalAlpha = .19;
    ctx.fill();
    ctx.globalAlpha = .9;
    ctx.strokeStyle = color;
    ctx.lineWidth = 1.2;
    ctx.beginPath();
    points.forEach((point, index) => index ? ctx.lineTo(x(point.time), valueY(point[key])) : ctx.moveTo(x(point.time), valueY(point[key])));
    ctx.stroke();
    ctx.restore();
  }

  drawFirstCrack(ctx, area, tempY) {
    const value = this.snapshot?.expectedFirstCrack;
    if (!(value > 0)) return;
    const yy = tempY(value);
    if (yy < area.mainTop || yy > area.mainBottom) return;
    ctx.strokeStyle = themeColor('--accent-2', '#ff9a5b');
    ctx.globalAlpha = .65;
    ctx.setLineDash([4, 5]);
    ctx.beginPath();
    ctx.moveTo(area.plotLeft, yy);
    ctx.lineTo(area.plotRight, yy);
    ctx.stroke();
    ctx.setLineDash([]);
    ctx.globalAlpha = 1;
    ctx.fillStyle = themeColor('--accent-2', '#ff9a5b');
    ctx.textAlign = 'left';
    ctx.fillText(`First Crack ${Math.round(value)}°`, area.plotLeft + 7, yy - 6);
  }

  drawCurrentCursor(ctx, snapshot, area, x, tempY) {
    if (!(snapshot.elapsed > 0)) return;
    const xx = x(snapshot.elapsed);
    if (xx < area.plotLeft || xx > area.plotRight) return;
    ctx.strokeStyle = themeColor('--cyan', '#62d7df');
    ctx.globalAlpha = .65;
    ctx.setLineDash([3, 5]);
    ctx.beginPath();
    ctx.moveTo(xx, area.mainTop);
    ctx.lineTo(xx, area.fanTop + area.fanHeight);
    ctx.stroke();
    ctx.setLineDash([]);
    ctx.globalAlpha = 1;
    if (Number.isFinite(snapshot.temperature)) {
      ctx.fillStyle = themeColor('--cyan', '#62d7df');
      ctx.beginPath();
      ctx.arc(xx, tempY(snapshot.temperature), 4, 0, Math.PI * 2);
      ctx.fill();
    }
  }

  pointer(event) {
    if (!this.snapshot) return;
    const rect = this.canvas.getBoundingClientRect();
    const area = this.layout(rect.width, rect.height);
    const ratio = (event.clientX - rect.left - area.plotLeft) / area.plotWidth;
    if (ratio < 0 || ratio > 1) { this.tooltip.hidden = true; return; }
    const time = this.view.minX + ratio * (this.view.maxX - this.view.minX);
    this.focusTime = time;
    this.showTooltip(time, event.clientX - rect.left + 12, event.clientY - rect.top - 88, rect.width);
  }

  keyboard(event) {
    if (!this.snapshot || !['ArrowLeft', 'ArrowRight', 'Home', 'End'].includes(event.key)) return;
    event.preventDefault();
    const step = event.shiftKey ? 30 : 5;
    if (event.key === 'Home') this.focusTime = this.view.minX;
    else if (event.key === 'End') this.focusTime = this.view.maxX;
    else this.focusTime = clamp(this.focusTime + (event.key === 'ArrowRight' ? step : -step), this.view.minX, this.view.maxX);
    const rect = this.canvas.getBoundingClientRect();
    const area = this.layout(rect.width, rect.height);
    const px = area.plotLeft + (this.focusTime - this.view.minX) / (this.view.maxX - this.view.minX) * area.plotWidth + 10;
    this.showTooltip(this.focusTime, px, area.mainTop + 12, rect.width);
  }

  showTooltip(time, left, top, width) {
    const targetIndex = Math.max(0, Math.round(time));
    const target = this.snapshot?.recipe?.profile?.[Math.min(targetIndex, (this.snapshot.recipe.profile.length || 1) - 1)];
    const sample = nearest(this.snapshot?.samples || [], time);
    const lines = [formatTime(time)];
    if (sample) {
      lines.push(`Ist ${formatDecimal(sample.temperature)} °C · Ziel ${formatDecimal(target)} °C`);
      lines.push(`RoR ${formatSigned(sample.ror)} °C/min`);
      lines.push(`Heizung ${Math.round(sample.heater / 2.55)} % · Lüfter ${Math.round(sample.fan / 2.55)} %`);
    } else if (Number.isFinite(target)) lines.push(`Ziel ${formatDecimal(target)} °C`);
    this.tooltip.textContent = lines.join('\n');
    this.tooltip.hidden = false;
    this.tooltip.style.left = `${Math.min(width - 205, Math.max(7, left))}px`;
    this.tooltip.style.top = `${Math.max(7, top)}px`;
  }

  zoom(event) {
    event.preventDefault();
    const rect = this.canvas.getBoundingClientRect();
    const area = this.layout(rect.width, rect.height);
    const ratio = clamp((event.clientX - rect.left - area.plotLeft) / area.plotWidth, 0, 1);
    const oldSpan = this.view.maxX - this.view.minX;
    const newSpan = clamp(oldSpan * (event.deltaY > 0 ? 1.16 : .86), 180, 2400);
    const anchor = this.view.minX + ratio * oldSpan;
    let minX = anchor - ratio * newSpan;
    minX = Math.max(0, minX);
    this.view.minX = minX;
    this.view.maxX = minX + newSpan;
    this.userZoomed = true;
    this.draw();
  }
}

function drawSeries(ctx, items, x, y, color, width, view, dash = []) {
  ctx.save();
  ctx.strokeStyle = color;
  ctx.lineWidth = width;
  ctx.lineJoin = 'round';
  ctx.lineCap = 'round';
  ctx.setLineDash(dash);
  ctx.beginPath();
  let started = false;
  for (const point of items) {
    if (!Number.isFinite(point.value) || point.time < view.minX || point.time > view.maxX) continue;
    if (!started) { ctx.moveTo(x(point.time), y(point.value)); started = true; }
    else ctx.lineTo(x(point.time), y(point.value));
  }
  if (started) ctx.stroke();
  ctx.restore();
}

export function smoothRorForDisplay(samples) {
  const result = [];
  for (let index = 0; index < samples.length; index += 1) {
    const window = samples.slice(Math.max(0, index - 2), Math.min(samples.length, index + 3))
      .map(sample => sample.ror).filter(Number.isFinite).sort((a, b) => a - b);
    if (!window.length) continue;
    const median = window[Math.floor(window.length / 2)];
    const point = { time: samples[index].time, value: clamp(median, -10, 30) };
    if (result.length && point.time === result[result.length - 1].time) result[result.length - 1] = point;
    else result.push(point);
  }
  return result;
}
function niceTimeStep(span, width) {
  const desired = span / Math.max(3, Math.floor(width / 120));
  return [30, 60, 120, 180, 240, 300, 600].find(step => step >= desired) || 900;
}
function themeColor(name, fallback) { return getComputedStyle(document.documentElement).getPropertyValue(name).trim() || fallback; }
function nearest(samples, time) { return samples.length ? samples.reduce((best, sample) => Math.abs(sample.time - time) < Math.abs(best.time - time) ? sample : best, samples[0]) : null; }
function clamp(value, min, max) { return Math.max(min, Math.min(max, value)); }
export function formatTime(seconds) { seconds = Math.max(0, Math.round(seconds || 0)); return `${String(Math.floor(seconds / 60)).padStart(2, '0')}:${String(seconds % 60).padStart(2, '0')}`; }
function formatDecimal(value) { return Number.isFinite(value) ? Number(value).toFixed(1) : '—'; }
function formatSigned(value) { return Number.isFinite(value) ? `${value >= 0 ? '+' : ''}${Number(value).toFixed(1)}` : '—'; }
