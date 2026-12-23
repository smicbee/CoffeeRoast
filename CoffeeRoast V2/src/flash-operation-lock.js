// One USB flash owner per page, including backup and the open installer dialog.
let active = false;
export async function withFlashOperation(host, operation) {
  if (active) return false;
  active = true;
  const trigger = host.querySelector('[slot="activate"]');
  const wasDisabled = trigger?.disabled;
  host.setAttribute('aria-busy', 'true');
  if (trigger) trigger.disabled = true;
  try {
    await operation();
    return true;
  } finally {
    if (trigger) trigger.disabled = wasDisabled;
    host.removeAttribute('aria-busy');
    active = false;
  }
}
export function flashPreparationError(error) {
  const stage = error.flashStage;
  const prefix = stage === 'config' ? 'Verbindung/Konfigurationssicherung fehlgeschlagen (noch kein Flash geschrieben)'
    : stage === 'backup' ? 'Vollständige Flash-Sicherung fehlgeschlagen (noch kein Flash geschrieben)'
    : 'Bootloader-Vorbereitung fehlgeschlagen (noch kein Flash geschrieben)';
  return `${prefix}: ${error.message}`;
}
