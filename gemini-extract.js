// gemini-extract.js — paste into DevTools console.
// Run on aistudio.google.com to grab API keys, or gemini.google.com
// to grab session material. Then run GEMINI_DUMP().
//
// For the FULL cookie set (incl. HttpOnly) skip JS entirely:
//   DevTools → Network → reload → click any *.google.com request →
//   Headers → Request Headers → copy the whole `cookie:` value →
//   ctok add-gemini-web "<paste>"

(() => {
  const out = {
    url: location.href,
    ts: new Date().toISOString(),
    documentCookie: document.cookie,
    apiKeys: [],
    localStorageKeys: [],
    batchexecute: [],
  };

  const KEY_RE = /AIzaSy[A-Za-z0-9_-]{33}/g;
  const harvest = (s) => {
    if (!s) return;
    const m = String(s).match(KEY_RE);
    if (m) m.forEach((k) => { if (!out.apiKeys.includes(k)) out.apiKeys.push(k); });
  };

  for (let i = 0; i < localStorage.length; i++) {
    const k = localStorage.key(i);
    out.localStorageKeys.push(k);
    harvest(localStorage.getItem(k));
  }
  harvest(document.documentElement.innerHTML);

  const rec = (u, headers, body) => {
    try {
      if (!u || !String(u).includes('batchexecute')) return;
      out.batchexecute.push({
        url: String(u).slice(0, 300),
        at: (String(u).match(/[?&]at=([^&]+)/) || [])[1] || null,
        body: body ? String(body).slice(0, 2000) : null,
      });
    } catch (e) {}
  };

  const of = window.fetch;
  window.fetch = function (...a) {
    try {
      const u = typeof a[0] === 'string' ? a[0] : a[0] && a[0].url;
      let b = a[1] && a[1].body;
      if (b && typeof b !== 'string') { try { b = new URLSearchParams(b).toString(); } catch (e) {} }
      rec(u, null, b);
    } catch (e) {}
    return of.apply(this, a);
  };
  const oo = XMLHttpRequest.prototype.open, os = XMLHttpRequest.prototype.send;
  XMLHttpRequest.prototype.open = function (m, u, ...r) { this.__u = u; return oo.call(this, m, u, ...r); };
  XMLHttpRequest.prototype.send = function (b) { rec(this.__u, null, b); return os.call(this, b); };

  window.GEMINI_DUMP = () => {
    const j = JSON.stringify(out, null, 2);
    console.log('===GEMINI_EXTRACT===\n' + j + '\n===END===');
    if (out.apiKeys.length)
      console.log('API keys found — add with: ctok add-gemini ' + out.apiKeys.join(' '));
    return out;
  };
  console.log('%cGEMINI_EXTRACT armed', 'color:#0a0;font-weight:bold',
    '— use the page, then GEMINI_DUMP()');
})();
