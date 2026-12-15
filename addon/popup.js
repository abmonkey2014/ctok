// ctok pool exporter — auto-capture does the work in the background;
// this popup just lists stored accounts and exports the .tok bundle.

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

async function currentTab() {
  const tabs = await browser.tabs.query({ active: true, currentWindow: true });
  return tabs.length ? tabs[0] : null;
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
  if (!st.accounts.length) { msg("No accounts yet — visit a supported site first."); return; }
  msg("Encrypting… (PBKDF2 250k iterations)");
  try {
    const payload = { v: 1, accounts: st.accounts, sessions: st.sessions };
    const bytes = await ctokEncrypt(payload, pass);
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
}

async function addOpenAIProvider() {
  const p = providerById($("provider") ? $("provider").value : "");
  if (!p) { msg("Select a provider."); return; }
  const key = $("openai-key").value.trim();
  if (!key && p.env) { msg(`Paste an API key for ${p.name}.`); return; }
  const st = await store.get();
  const id = await shaId(p.id, key || `${p.id}|manual`);
  const acct = {
    id, type: "openai", providerId: p.id, baseUrl: p.baseUrl,
    uuid: "", email: p.env ? `${p.id}:key` : `${p.id}:anon`,
    name: p.name,
    cd: 0, cds: 0, cdSrc: "", usage: null, nc: 0,
  };
  if (key) acct.apiKey = key;
  if (p.defaultModel) acct.defaultModel = p.defaultModel;
  st.accounts = st.accounts.filter(a => a.id !== id);
  st.accounts.push(acct);
  await store.set(st);
  msg(`${p.name} added (${id}).`);
  render();
}

async function addOAuth() {
  const t = $("oauthtok").value.trim();
  if (!t) { msg("Paste a Claude OAuth token (sk-ant-oat01-…)."); return; }
  const st = await store.get();
  const id = await shaId("oauth", t);
  st.accounts = st.accounts.filter(a => a.id !== id);
  st.accounts.push({
    id, type: "oauth", uuid: "", email: "oauth:" + t.slice(0, 10) + "..." + t.slice(-4),
    name: "claude-oauth", token: t,
    cd: 0, cds: 0, cdSrc: "", usage: null, nc: 0,
  });
  await store.set(st);
  msg("OAuth token added (used as last-resort fallback).");
  render();
}

$("b-capture").onclick = async () => {
  const tab = await currentTab();
  if (!tab) { msg("No active tab."); return; }
  msg("Capturing…");
  try {
    await browser.tabs.sendMessage(tab.id, { type: "ctok:captureNow" });
    setTimeout(render, 800);
    msg("Capture requested — check Accounts below.");
  } catch (e) { msg("This page can't be captured (not a supported site)."); }
};
$("b-add-provider").onclick = () => addOpenAIProvider().catch(fail);
$("b-oauth").onclick = () => addOAuth().catch(fail);
$("b-export").onclick = () => doExport().catch(fail);
initProviders();
render();
