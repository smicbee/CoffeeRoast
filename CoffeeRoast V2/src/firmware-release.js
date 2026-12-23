const host = document.getElementById('firmwareInstaller');
const version = document.getElementById('firmwareReleaseVersion') || document.getElementById('firmwareVersion');
const button = document.getElementById('firmwareFlashButton');
const select = document.getElementById('firmwareVersionSelect');
const download = document.getElementById('firmwareVersionDownload');
const note = document.getElementById('firmwareVersionNote');
let pending, catalog, generation = 0, selectedVersion = '';
function busy() { return host?.getAttribute('aria-busy') === 'true'; }
function assetUrl(value) {
  if (typeof value !== 'string' || !value.startsWith('/firmware/')) throw new Error('Ungültiger Archivpfad');
  const url = new URL(value, location.origin);
  if (url.origin !== location.origin || !url.pathname.startsWith('/firmware/')) throw new Error('Ungültiger Archivpfad');
  return url.href;
}
async function applySelection() {
  if (busy()) { select.value = selectedVersion; return; }
  const current = ++generation;
  selectedVersion = select.value;
  const release = catalog.releases.find(item => item.version === selectedVersion);
  button.disabled = true;
  host.removeAttribute('manifest'); host.manifest = '';
  download.removeAttribute('href'); download.hidden = true;
  version.textContent = selectedVersion;
  note.textContent = '';
  if (!release) return;
  try {
    download.href = assetUrl(release.downloadUrl);
    download.hidden = false;
    const defaultNote = release.version === catalog.defaultVersion ? 'Aktuell angebotene Standardversion. ' : 'Archivversion. ';
    note.textContent = defaultNote + (release.note || '') + ' Vor einem Versionswechsel Einstellungen und Protokolle sichern. Alte Firmware kann neuere Einstellungen anders behandeln.';
    if (!release.installable || !release.manifestUrl) {
      note.textContent += ' Nur Download: kein geprüftes USB-Installationspaket vorhanden.';
      return;
    }
    const url = assetUrl(release.manifestUrl);
    const response = await fetch(url, {cache: 'no-store'});
    if (!response.ok) throw new Error(`HTTP ${response.status}`);
    const manifest = await response.json();
    if (current !== generation || busy()) return;
    if (manifest.version !== release.version || !manifest.builds?.some(build => build.chipFamily === 'ESP32-S3' && build.parts?.length)) throw new Error('Versionspaket stimmt nicht mit der Auswahl überein');
    host.manifest = url; host.setAttribute('manifest', url);
    button.textContent = `${release.version} installieren`;
    button.disabled = false;
  } catch (error) {
    if (current !== generation) return;
    note.textContent = `Installation nicht verfügbar: ${error.message}`;
    button.disabled = true;
  }
}
export function refreshFirmwareRelease() {
  if (pending) return pending;
  if (!host || !version || !button || !select || busy()) return Promise.resolve();
  button.disabled = true; select.disabled = true;
  pending = (async () => {
    try {
      const response = await fetch(new URL('../firmware/releases.json', import.meta.url), {cache: 'no-store'});
      if (!response.ok) throw new Error(`HTTP ${response.status}`);
      const data = await response.json();
      if (data.schemaVersion !== 1 || !Array.isArray(data.releases) || !data.releases.length || !data.releases.some(r => r.version === data.defaultVersion)) throw new Error('Ungültiger Versionskatalog');
      const ids = data.releases.map(r => r.version);
      if (new Set(ids).size !== ids.length || ids.some(id => typeof id !== 'string' || !/^[0-9]+\.[0-9]+\.[0-9]+(?:-core[0-9]+)?$/.test(id))) throw new Error('Ungültige Versionen');
      if (busy()) return;
      catalog = data;
      select.replaceChildren();
      for (const release of data.releases) {
        const option = document.createElement('option'); option.value = release.version;
        option.textContent = release.version + (release.version === data.defaultVersion ? ' – Standard' : ' – Archiv') + (release.installable ? '' : ' – nur Download');
        select.append(option);
      }
      select.value = ids.includes(selectedVersion) ? selectedVersion : data.defaultVersion;
      select.disabled = false;
      await applySelection();
    } catch (error) {
      version.textContent = 'Versionskatalog nicht verfügbar';
      note.textContent = error.message; button.disabled = true; select.disabled = true;
      host.manifest = ''; host.removeAttribute('manifest');
      download.hidden = true; download.removeAttribute('href');
    }
  })().finally(() => { pending = null; });
  return pending;
}
if (host && select) {
  select.addEventListener('change', () => void applySelection());
  new MutationObserver(() => { select.disabled = busy() || !catalog; }).observe(host, {attributes: true, attributeFilter: ['aria-busy']});
  void refreshFirmwareRelease();
  document.querySelector('[data-view="firmware"]')?.addEventListener('click', () => void refreshFirmwareRelease());
  document.addEventListener('visibilitychange', () => { if (!document.hidden) void refreshFirmwareRelease(); });
}
