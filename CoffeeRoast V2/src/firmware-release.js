const host = document.getElementById('firmwareInstaller');
const version = document.getElementById('firmwareReleaseVersion');
const button = document.getElementById('firmwareFlashButton');
let pending;

export function refreshFirmwareRelease() {
  if (pending) return pending;
  if (!host || !version || !button) return Promise.resolve();
  button.disabled = true;
  version.textContent = 'Version wird geladen …';
  pending = (async () => {
    try {
      const url = new URL('../firmware/manifest-current.json', import.meta.url);
      url.searchParams.set('release', String(Date.now()));
      const response = await fetch(url, {cache: 'no-store'});
      if (!response.ok) throw new Error(`HTTP ${response.status}`);
      const manifest = await response.json();
      if (typeof manifest.version !== 'string' || !manifest.version ||
          !manifest.builds?.some(build => build.chipFamily === 'ESP32-S3' && build.parts?.length)) {
        throw new Error('Ungültiges Firmwarepaket');
      }
      host.manifest = url.href;
      host.setAttribute('manifest', url.href);
      version.textContent = manifest.version;
      button.disabled = false;
    } catch {
      version.textContent = 'Aktuelle Firmware nicht verfügbar';
      button.disabled = true;
    }
  })().finally(() => { pending = null; });
  return pending;
}

if (version) {
  void refreshFirmwareRelease();
  document.querySelector('[data-view="firmware"]')?.addEventListener('click', () => void refreshFirmwareRelease());
  document.addEventListener('visibilitychange', () => {
    if (!document.hidden && document.getElementById('firmware')?.classList.contains('active')) void refreshFirmwareRelease();
  });
}
