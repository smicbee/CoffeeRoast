let transferredTransport = null;
export function takeViewTransport() {
  const result = transferredTransport;
  transferredTransport = null;
  return result;
}

// Keep the Document (and Firefox's document-scoped serial permission) alive.
export async function openRoasterView(transfer, {view} = {}) {
  const target = new URL('roaster.html', location.href);
  if (view === 'system') target.searchParams.set('view', view);
  const response = await fetch(target, {cache: 'no-store'});
  if (!response.ok) throw new Error('Röstansicht konnte nicht geladen werden.');
  const next = new DOMParser().parseFromString(await response.text(), 'text/html');
  const scripts = [...next.querySelectorAll('script[src]')].map(script => ({src: new URL(script.getAttribute('src'), target).href, type: script.type}));
  if (!next.getElementById('usbConnectBtn') || !scripts.some(script => script.src.includes('/roaster-usb-bridge.js?v=core251'))) throw new Error('Röstansicht ist unvollständig.');
  next.querySelectorAll('script').forEach(script => script.remove());
  const owned = transfer();
  if (!owned?.connected) throw new Error('USB-Verbindung wurde inzwischen getrennt.');
  transferredTransport = owned;
  history.pushState({coffeeRoastView: true}, '', target);
  document.head.replaceChildren(...[...next.head.childNodes].map(node => document.importNode(node, true)));
  document.body.replaceChildren(...[...next.body.childNodes].map(node => document.importNode(node, true)));
  for (const script of scripts) {
    await new Promise((resolve, reject) => {
      const node = document.createElement('script');
      node.type = script.type || 'text/javascript';
      node.src = script.src;
      node.async = false;
      node.onload = resolve;
      node.onerror = () => reject(new Error('Röstansicht konnte nicht gestartet werden.'));
      document.head.append(node);
    });
  }
  window.dispatchEvent(new Event('coffeeroast-view-ready'));
  if (view === 'system') document.querySelector('[data-view="system"]')?.click();
}
window.addEventListener('popstate', () => location.reload());
