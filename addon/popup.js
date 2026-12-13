// ctok pool exporter — collects credentials from the current site and
// exports them as a CTK1-encrypted .tok bundle for `ctok import`.

const $ = (id) => document.getElementById(id);
const store = {
  async get() { return (await browser.storage.local.get("ctok")).ctok || { accounts: [], sessions: {} }; },
  async set(s) { await browser.storage.local.set({ ctok: s }); },
};

function msg(t) { $("msg").textContent = t; }
function fail(e) { msg("Error: " + (e && e.message ? e.message : e)); }

async function shaId(prefix, seed) {
  const d = await crypto.subtle.digest("SHA-256", new TextEncoder().encode(seed));
  const h = [...new Uint8Array(d)].map(b => b.toString(16).padStart(2, "0")).join("");
  return prefix + "-" + h.slice(0, 12);
}

// strip browser.cookies objects down to what pool_import reads
function slimCookies(cookies) {
  return cookies.map(c => ({
    name: c.name, value: c.value, domain: c.domain,
    path: c.path || "/", secure: !!c.secure,
  }));
}

async function currentTab() {
  const tabs = await browser.tabs.query({ active: true, currentWindow: true });
  return tabs.length ? tabs[0] : null;
}
async function currentHost() {
  const t = await currentTab();
  return t && t.url ? new URL(t.url).hostname : "";
}

async function addClaude() {
  const host = await currentHost();
  if (!/(^|\.)claude\.ai$/.test(host)) { msg("Open claude.ai first."); return; }
  const raw = await browser.cookies.getAll({ domain: "claude.ai" });
  const cookies = slimCookies(raw);
  if (!cookies.some(c => c.name === "sessionKey")) { msg("No sessionKey cookie — log in to claude.ai first."); return; }
  const st = await store.get();
  const email = $("email").value.trim();
  const id = email || await shaId("claude", cookies.find(c => c.name === "sessionKey").value);
  st.accounts = st.accounts.filter(a => a.id !== id);
  st.accounts.push({
    id, type: "claude", uuid: "", email, name: $("label").value.trim() || "claude",
    cd: 0, cds: 0, cdSrc: "", usage: null, nc: 0,
  });
  st.sessions[id] = { cookies };
  await store.set(st);
  msg(`Claude account added (${id}).`);
  render();
}

async function addChatGPT() {
  const host = await currentHost();
  if (!/(^|\.)chatgpt\.com$/.test(host)) { msg("Open chatgpt.com first."); return; }
  const raw = await browser.cookies.getAll({ domain: "chatgpt.com" });
  const cookies = slimCookies(raw);
  const st = await store.get();
  let email = $("email").value.trim(), name = $("label").value.trim() || "chatgpt", accessToken = "";
  try {
    const r = await fetch("https://chatgpt.com/api/auth/session", { credentials: "include" });
    const j = await r.json();
    if (j && j.accessToken) accessToken = j.accessToken;
    if (j && j.user) { email = email || j.user.email || ""; name = j.user.name || name; }
  } catch (e) { /* cookie-only account still works; token refreshes lazily */ }
  if (!cookies.length && !accessToken) { msg("No chatgpt.com cookies found — log in first."); return; }
  const id = email || await shaId("chatgpt", cookies.map(c => c.name + "=" + c.value).join(";"));
  st.accounts = st.accounts.filter(a => a.id !== id);
  const acct = {
    id, type: "chatgpt", uuid: "", email, name,
    cd: 0, cds: 0, cdSrc: "", usage: null, nc: 0,
  };
  if (accessToken) acct.accessToken = accessToken;
  st.accounts.push(acct);
  if (cookies.length) st.sessions[id] = { cookies };
  await store.set(st);
  msg(`ChatGPT account added (${id}).`);
  render();
}

// try to pull Gemini API keys out of the current page (AI Studio renders
// them in the DOM); falls back to whatever is in the key field.
async function extractGeminiKeys() {
  const host = await currentHost();
  if (!/(^|\.)aistudio\.google\.com$/.test(host)) return [];
  const tab = await currentTab();
  try {
    const res = await browser.tabs.sendMessage(tab.id, { type: "ctok:findGeminiKeys" });
    return (res && res.keys) || [];
  } catch (e) { return []; }
}

// gemini.google.com web session -> cookies; aistudio.google.com -> API keys
async function addGeminiWeb() {
  const host = await currentHost();
  if (!/(^|\.)gemini\.google\.com$/.test(host)) { msg("Open gemini.google.com first."); return; }
  const raw = await browser.cookies.getAll({ domain: "google.com" });
  const cookies = slimCookies(raw.filter(c =>
    /(^|\.)google\.com$/.test(c.domain) || c.domain === ".google.com"));
  if (!cookies.some(c => /PSID|SID$/.test(c.name))) {
    msg("No Google session cookies — log in to gemini.google.com first.");
    return;
  }
  const st = await store.get();
  const email = $("email").value.trim();
  const id = email || await shaId("gemini", cookies.map(c => c.name + "=" + c.value).join(";"));
  st.accounts = st.accounts.filter(a => a.id !== id);
  st.accounts.push({
    id, type: "gemini", uuid: "", email, name: $("label").value.trim() || "gemini-web",
    cd: 0, cds: 0, cdSrc: "", usage: null, nc: 0,
  });
  st.sessions[id] = { cookies };
  await store.set(st);
  msg(`Gemini web account added (${id}).`);
  render();
}

async function addGemini() {
  const host = await currentHost();
  if (/(^|\.)gemini\.google\.com$/.test(host)) return addGeminiWeb();
  let keys = [];
  try { keys = await extractGeminiKeys(); } catch (e) {}
  const manual = $("gemkey").value.trim();
  if (manual) keys.push(manual);
  keys = [...new Set(keys.filter(k => /^AIza[0-9A-Za-z_\-]{20,}$/.test(k)))];
  if (!keys.length) {
    msg("No Gemini key found — open gemini.google.com (web session) or aistudio.google.com, or paste a key.");
    return;
  }
  const st = await store.get();
  for (const k of keys) {
    const id = await shaId("gemini", k);
    st.accounts = st.accounts.filter(a => a.id !== id);
    st.accounts.push({
      id, type: "gemini", uuid: "", email: "gemini:" + k.slice(0, 8) + "..." + k.slice(-6),
      name: $("label").value.trim() || "gemini", apiKey: k,
      cd: 0, cds: 0, cdSrc: "", usage: null, nc: 0,
    });
  }
  await store.set(st);
  msg(`Added ${keys.length} Gemini key(s).`);
  render();
}

async function addOAuth() {
  const t = $("oauthtok").value.trim();
  if (!t) { msg("Paste a Claude OAuth token (sk-ant-oat01-…) in the field."); return; }
  const st = await store.get();
  const id = await shaId("oauth", t);
  st.accounts = st.accounts.filter(a => a.id !== id);
  st.accounts.push({
    id, type: "oauth", uuid: "", email: "oauth:" + t.slice(0, 10) + "..." + t.slice(-4),
    name: $("label").value.trim() || "claude-oauth", token: t,
    cd: 0, cds: 0, cdSrc: "", usage: null, nc: 0,
  });
  await store.set(st);
  msg("OAuth token added (used as last-resort fallback).");
  render();
}

async function remove(id) {
  const st = await store.get();
  st.accounts = st.accounts.filter(a => a.id !== id);
  delete st.sessions[id];
  await store.set(st);
  render();
}

async function render() {
  const st = await store.get();
  $("count").textContent = `(${st.accounts.length})`;
  const ul = $("list");
  ul.innerHTML = "";
  for (const a of st.accounts) {
    const li = document.createElement("li");
    const span = document.createElement("span");
    span.textContent = `[${a.type || "claude"}] ${a.email || a.name || a.id}`;
    const b = document.createElement("button");
    b.textContent = "rm";
    b.onclick = () => remove(a.id);
    li.appendChild(span); li.appendChild(b);
    ul.appendChild(li);
  }
}

async function doExport() {
  const pass = $("pass").value;
  if (!pass) { msg("Enter an export passphrase."); return; }
  const st = await store.get();
  if (!st.accounts.length) { msg("No accounts yet."); return; }
  msg("Encrypting… (PBKDF2 250k iterations)");
  try {
    const payload = { v: 1, accounts: st.accounts, sessions: st.sessions };
    const bytes = await ctokEncrypt(payload, pass);
    // anchor download — blob URLs don't work with browser.downloads in a popup
    const url = URL.createObjectURL(new Blob([bytes], { type: "application/octet-stream" }));
    const a = document.createElement("a");
    a.href = url; a.download = "ctok-export.tok";
    document.body.appendChild(a); a.click(); a.remove();
    setTimeout(() => URL.revokeObjectURL(url), 60000);
    msg(`Exported ${st.accounts.length} account(s) → ctok-export.tok\nImport with: ctok import ctok-export.tok`);
  } catch (e) {
    fail(e);
  }
}

function providerById(id) {
  return (typeof CTOK_PROVIDERS !== "undefined" ? CTOK_PROVIDERS : []).find(p => p.id === id) || null;
}

function initProviders() {
  const sel = $("provider");
  if (!sel || typeof CTOK_PROVIDERS === "undefined") return;
  sel.innerHTML = "";
  for (const p of CTOK_PROVIDERS) {
    const opt = document.createElement("option");
    opt.value = p.id;
    opt.textContent = `${p.name} (${p.id})`;
    sel.appendChild(opt);
  }
  const show = () => {
    const p = providerById(sel.value);
    const url = $("provider-url");
    if (url) url.textContent = p ? `Base URL: ${p.baseUrl}` : "";
  };
  sel.onchange = show;
  show();
  currentHost().then(host => {
    const match = (typeof CTOK_PROVIDERS !== "undefined" ? CTOK_PROVIDERS : []).find(p => (p.hosts || []).some(h => host === h || host.endsWith("." + h)));
    if (match) { sel.value = match.id; show(); msg(`Detected ${match.name} for ${host}.`); }
  }).catch(() => {});
}

async function detectProviderByHost(host) {
  const list = (typeof CTOK_PROVIDERS !== "undefined" ? CTOK_PROVIDERS : []);
  return list.find(p => (p.hosts || []).some(h => host === h || host.endsWith("." + h)));
}

async function captureProviderKey(p) {
  const host = await currentHost();
  const tab = await currentTab();
  if (!tab) return [];
  const hostMatch = (p.hosts || []).some(h => host === h || host.endsWith("." + h));
  if (!hostMatch && (p.patterns || []).length === 0) return [];
  try {
    const res = await browser.tabs.sendMessage(tab.id, { type: "ctok:findKeys", patterns: p.patterns || [] });
    return (res && res.keys) || [];
  } catch (e) { return []; }
}

async function addOpenAIProvider(autoCapture) {
  const sel = $("provider");
  const p = providerById(sel ? sel.value : "");
  if (!p) { msg("Select a provider."); return; }
  let key = $("openai-key").value.trim();
  if (!key && autoCapture) {
    const keys = await captureProviderKey(p);
    if (keys.length === 1) key = keys[0];
    else if (keys.length > 1) { $("openai-key").value = keys[0]; msg(`Found ${keys.length} candidate keys; first filled in field — review then click Add provider.`); return; }
  }
  const host = await currentHost();
  const hostMatch = (p.hosts || []).some(h => host === h || host.endsWith("." + h));
  if (!key && p.env && !hostMatch) {
    msg(`Paste an API key for ${p.name} (or open its site and click Capture current site).`);
    return;
  }
  const st = await store.get();
  const seed = key || `${p.id}|${host || "anon"}`;
  const id = await shaId(p.id, seed);
  const acct = {
    id, type: "openai", providerId: p.id, baseUrl: p.baseUrl,
    uuid: "", email: p.env ? `${p.id}:key` : `${p.id}:anon`,
    name: $("label").value.trim() || p.name,
    cd: 0, cds: 0, cdSrc: "", usage: null, nc: 0,
  };
  if (key) acct.apiKey = key;
  const cf = $("cf-account").value.trim();
  if (cf) acct.accountId = cf;
  if (p.defaultModel) acct.defaultModel = p.defaultModel;
  st.accounts = st.accounts.filter(a => a.id !== id);
  st.accounts.push(acct);
  await store.set(st);
  msg(`${p.name} ${key ? "key" : "account"} added (${id}).`);
  render();
}

$("b-claude").onclick = () => addClaude().catch(fail);
$("b-chatgpt").onclick = () => addChatGPT().catch(fail);
$("b-gemini").onclick = () => addGemini().catch(fail);
$("b-oauth").onclick = () => addOAuth().catch(fail);
$("b-capture").onclick = () => addOpenAIProvider(true).catch(fail);
$("b-add-provider").onclick = () => addOpenAIProvider(false).catch(fail);
$("b-export").onclick = () => doExport().catch(fail);
initProviders();
render();
