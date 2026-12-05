// content script: scan the page for Gemini API keys (AIza…) — used on
// aistudio.google.com where keys are rendered in the DOM.
browser.runtime.onMessage.addListener((msg, sender, sendResponse) => {
  if (!msg || msg.type !== "ctok:findGeminiKeys") return false;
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
});
