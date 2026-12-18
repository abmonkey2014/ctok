// ctok auto-capture: visiting a supported site silently collects everything
// ctok needs, names the account from the site's own profile, and stores it
// for one-click .tok export. No buttons required.

const store = {
  async get() { return (await browser.storage.local.get("ctok")).ctok || { accounts: [], sessions: {} }; },
  async set(s) { await browser.storage.local.set({ ctok: s }); },
};

async function shaId(prefix, seed) {
  const d = await crypto.subtle.digest("SHA-256", new TextEncoder().encode(seed));
  const h = [...new Uint8Array(d)].map(b => b.toString(16).padStart(2, "0")).join("");
  return prefix + "-" + h.slice(0, 12);
}

function slimCookies(cookies) {
  return cookies.map(c => ({
    name: c.name, value: c.value, domain: c.domain,
    path: c.path || "/", secure: !!c.secure,
  }));
}

async function upsert(st, acct, cookies) {
  st.accounts = st.accounts.filter(a => a.id !== acct.id);
  st.accounts.push(acct);
  if (cookies && cookies.length) st.sessions[acct.id] = { cookies };
  else delete st.sessions[acct.id];
}

const base = { cd: 0, cds: 0, cdSrc: "", usage: null, nc: 0 };

// ---------- profile lookups (email + display name) ----------

async function googleIdentity() {
  // accounts.google.com ListAccounts returns every signed-in Google account
  try {
    const r = await fetch("https://accounts.google.com/ListAccounts?gpsia=1&source=ChromiumBrowser&json=standard", { credentials: "include" });
    const j = await r.json();
    if (Array.isArray(j) && j[0]) {
      const acc = j.find(a => a[2]) || j[0];
      return { email: acc[1] || "", name: acc[0] || "" };
    }
  } catch (_) {}
  try {
    const r = await fetch("https://myaccount.google.com/", { credentials: "include" });
    const t = await r.text();
    const m = t.match(/[A-Za-z0-9._%+-]+@[A-Za-z0-9.-]+\.[A-Za-z]{2,}/);
    if (m) return { email: m[0], name: "" };
  } catch (_) {}
  return { email: "", name: "" };
}

async function claudeIdentity() {
  try {
    const r = await fetch("https://claude.ai/api/account", { credentials: "include" });
    const j = await r.json();
    return { email: j.email_address || "", name: j.name || j.full_name || "" };
  } catch (_) { return { email: "", name: "" }; }
}

async function chatgptIdentity() {
  try {
    const r = await fetch("https://chatgpt.com/api/auth/session", { credentials: "include" });
    const j = await r.json();
    if (j && j.user) return { email: j.user.email || "", name: j.user.name || "", token: j.accessToken || "" };
  } catch (_) {}
  return { email: "", name: "" };
}

// ---------- per-site capture ----------

async function captureClaude(tab) {
  const cookies = slimCookies(await browser.cookies.getAll({ domain: "claude.ai" }));
  if (!cookies.some(c => c.name === "sessionKey")) return null;
  const idn = await claudeIdentity();
  const st = await store.get();
  const id = idn.email || await shaId("claude", cookies.find(c => c.name === "sessionKey").value);
  await upsert(st, {
    id, type: "claude", uuid: "",
    email: idn.email, name: idn.name || "claude",
    ...base,
  }, cookies);
  await store.set(st);
  return `claude.ai → ${idn.email || id}`;
}

async function captureChatGPT(tab) {
  const cookies = slimCookies(await browser.cookies.getAll({ domain: "chatgpt.com" }));
  const idn = await chatgptIdentity();
  if (!cookies.length && !idn.token) return null;
  const st = await store.get();
  const id = idn.email || await shaId("chatgpt", cookies.map(c => c.name + "=" + c.value).join(";"));
  const acct = {
    id, type: "chatgpt", uuid: "",
    email: idn.email, name: idn.name || "chatgpt",
    ...base,
  };
  if (idn.token) acct.accessToken = idn.token;
  await upsert(st, acct, cookies);
  await store.set(st);
  return `chatgpt.com → ${idn.email || id}`;
}

async function captureGeminiWeb(tab) {
  const cookies = slimCookies((await browser.cookies.getAll({ domain: "google.com" }))
    .filter(c => /(^|\.)google\.com$/.test(c.domain) || c.domain === ".google.com"));
  if (!cookies.some(c => /PSID|SID$/.test(c.name))) return null;
  const idn = await googleIdentity();
  const st = await store.get();
  const id = idn.email || await shaId("gemini", cookies.map(c => c.name + "=" + c.value).join(";"));
  await upsert(st, {
    id, type: "gemini", uuid: "",
    email: idn.email, name: idn.name ? `${idn.name} (gemini web)` : "gemini-web",
    ...base,
  }, cookies);
  await store.set(st);
  return `gemini.google.com → ${idn.email || id}`;
}

async function captureAIStudio(tab) {
  let keys = [];
  try {
    const res = await browser.tabs.sendMessage(tab.id, { type: "ctok:findGeminiKeys" });
    keys = (res && res.keys) || [];
  } catch (_) {}
  if (!keys.length) return null;
  const idn = await googleIdentity();
  const who = idn.email || "google";
  const st = await store.get();
  let added = 0;
  for (const k of keys) {
    const id = await shaId("gemini", k);
    if (st.accounts.some(a => a.id === id)) continue;
    st.accounts.push({
      id, type: "gemini", uuid: "",
      email: `gemini:${k.slice(0, 6)}...${k.slice(-4)}`,
      name: `${who} · AI Studio key ${added + 1}`,
      apiKey: k, ...base,
    });
    added++;
  }
  if (added) await store.set(st);
  return added ? `aistudio.google.com → ${added} key(s) (${who})` : null;
}

async function captureProvider(tab, host) {
  const p = (typeof CTOK_PROVIDERS !== "undefined" ? CTOK_PROVIDERS : [])
    .find(x => (x.hosts || []).some(h => host === h || host.endsWith("." + h)));
  if (!p || !(p.patterns || []).length) return null;
  let keys = [];
  try {
    const res = await browser.tabs.sendMessage(tab.id, { type: "ctok:findKeys", patterns: p.patterns });
    keys = (res && res.keys) || [];
  } catch (_) {}
  if (!keys.length) return null;
  const st = await store.get();
  let added = 0;
  for (const k of keys.slice(0, 5)) {
    const id = await shaId(p.id, k);
    if (st.accounts.some(a => a.id === id)) continue;
    const acct = {
      id, type: "openai", providerId: p.id, baseUrl: p.baseUrl,
      uuid: "", email: `${p.id}:key`, name: `${p.name} · ${host}`,
      apiKey: k, ...base,
    };
    if (p.defaultModel) acct.defaultModel = p.defaultModel;
    st.accounts.push(acct);
    added++;
  }
  if (added) await store.set(st);
  return added ? `${host} → ${added} ${p.name} key(s)` : null;
}

// ---------- wiring ----------

async function autoCapture(tab) {
  try {
    const host = new URL(tab.url).hostname;
    let msg = null;
    if (/(^|\.)claude\.ai$/.test(host)) msg = await captureClaude(tab);
    else if (/(^|\.)chatgpt\.com$/.test(host)) msg = await captureChatGPT(tab);
    else if (/(^|\.)gemini\.google\.com$/.test(host)) msg = await captureGeminiWeb(tab);
    else if (/(^|\.)aistudio\.google\.com$/.test(host)) msg = await captureAIStudio(tab);
    else msg = await captureProvider(tab, host);
    if (msg) console.log("[ctok]", msg);
  } catch (e) {
    console.warn("[ctok] auto-capture failed:", e);
  }
}

// content scripts announce page loads; also catch completed navigations
browser.runtime.onMessage.addListener((msg, sender, sendResponse) => {
  if (msg && msg.type === "ctok:auto" && sender.tab) {
    autoCapture(sender.tab);
    sendResponse({ ok: true });
    return false;
  }
  if (msg && msg.type === "ctok:captureNow") {
    const doCap = async (tab) => { if (tab) { await autoCapture(tab); sendResponse({ ok: true }); } };
    if (sender.tab) { doCap(sender.tab); return true; }
    browser.tabs.query({ active: true, currentWindow: true })
      .then(ts => doCap(ts[0])).catch(() => sendResponse({ ok: false }));
    return true;
  }
  return false;
});

browser.tabs && browser.tabs.onUpdated && browser.tabs.onUpdated.addListener((tabId, info, tab) => {
  if (info.status === "complete" && tab && tab.url && /^https?:/.test(tab.url)) {
    // give the page a beat to render keys into the DOM
    setTimeout(() => {
      browser.tabs.get(tabId).then(t => { if (t) autoCapture(t); }).catch(() => {});
    }, 2500);
  }
});
