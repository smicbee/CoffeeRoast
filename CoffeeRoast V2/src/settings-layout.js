// Presentation only: move existing controls without changing their identity or handlers.
export function arrangeRoasterSettings(root = document) {
  const panel = root.querySelector('.calibration-values-panel');
  if (!panel || panel.dataset.arranged) return;
  panel.dataset.arranged = 'true';
  panel.querySelector('h2').textContent = 'Maschineneinstellungen';
  const grid = panel.querySelector('.calibration-value-grid');
  if (grid) {
    for (const [title, ids] of [
      ['PID-Regelung', ['calibrationKp', 'calibrationKi', 'calibrationKd', 'calibrationFuture']],
      ['Lüfter und Ansteuerung', ['fanControlMode', 'calibrationMass', 'calibrationFan', 'minimumFanPercent', 'fallbackFanPercent']]
    ]) {
      const fields = ids.map(id => root.getElementById(id)?.closest('label')).filter(node => node && grid.contains(node));
      if (!fields.length) continue;
      const section = root.createElement('section'); section.className = 'settings-subgroup';
      const heading = root.createElement('h3'); heading.textContent = title;
      const target = root.createElement('div'); target.className = 'calibration-value-grid';
      target.append(...fields); section.append(heading, target); grid.before(section);
    }
    if (!grid.children.length) grid.remove();
  }
  const report = panel.querySelector('dl.calibration-report-grid');
  if (report) {
    const details = root.createElement('details'); details.className = 'settings-subgroup';
    const summary = root.createElement('summary'); summary.textContent = 'Kalibrierbericht';
    report.before(details); details.append(summary, report);
  }
  const system = root.querySelector('#system .system-grid');
  if (system) system.prepend(panel);
  const diagnostic = root.querySelector('.diagnostic-panel');
  if (diagnostic && !diagnostic.querySelector('details')) {
    const details = root.createElement('details');
    const summary = root.createElement('summary'); summary.textContent = 'PID-Kalibrierung durchführen';
    diagnostic.querySelector('h2')?.remove();
    details.append(summary, ...diagnostic.childNodes); diagnostic.append(details);
  }
}
arrangeRoasterSettings();
