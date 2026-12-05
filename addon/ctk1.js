// CTK1 container — JS port of tok.c. PBKDF2-HMAC-SHA256 (250k iters) ->
// AES-256-CBC + HMAC-SHA256, encrypt-then-MAC.
// Layout (u32 little-endian):
//   "CTK1" | u8 v=1 | u8 kdf=1 | u16 flags=0
//   u32 salt_len | salt | u32 iv_len | iv | u32 ct_len | ct | hmac[32]
// dk[0:32] = AES key, dk[32:64] = HMAC key.

const CTK1_ITER = 250000;

function u32le(n) {
  const b = new Uint8Array(4);
  new DataView(b.buffer).setUint32(0, n, true);
  return b;
}
function concat(parts) {
  const n = parts.reduce((a, p) => a + p.length, 0);
  const out = new Uint8Array(n);
  let o = 0;
  for (const p of parts) { out.set(p, o); o += p.length; }
  return out;
}
function b64ToBytes(s) {
  const bin = atob(s);
  const b = new Uint8Array(bin.length);
  for (let i = 0; i < bin.length; i++) b[i] = bin.charCodeAt(i);
  return b;
}

async function deriveKey(pass, salt) {
  const base = await crypto.subtle.importKey("raw", new TextEncoder().encode(pass), "PBKDF2", false, ["deriveBits"]);
  const bits = await crypto.subtle.deriveBits(
    { name: "PBKDF2", hash: "SHA-256", salt, iterations: CTK1_ITER }, base, 512);
  return new Uint8Array(bits);   // 64 bytes
}

// payloadObj -> Uint8Array .tok file contents
async function ctokEncrypt(payloadObj, pass) {
  const salt = crypto.getRandomValues(new Uint8Array(16));
  const iv = crypto.getRandomValues(new Uint8Array(16));
  const dk = await deriveKey(pass, salt);

  const pt = new TextEncoder().encode(JSON.stringify(payloadObj));
  const aesKey = await crypto.subtle.importKey("raw", dk.slice(0, 32), { name: "AES-CBC" }, false, ["encrypt"]);
  const ct = new Uint8Array(await crypto.subtle.encrypt({ name: "AES-CBC", iv }, aesKey, pt));

  const macKey = await crypto.subtle.importKey("raw", dk.slice(32, 64), { name: "HMAC", hash: "SHA-256" }, false, ["sign"]);
  const head = concat([
    new TextEncoder().encode("CTK1"),
    new Uint8Array([1, 1, 0, 0]),
    u32le(16), salt,
    u32le(16), iv,
    u32le(ct.length), ct,
  ]);
  const mac = new Uint8Array(await crypto.subtle.sign("HMAC", macKey, head));
  return concat([head, mac]);
}

// download a .tok file (unused — popup.js uses an anchor click instead,
// which works in extension popups where browser.downloads blob URLs don't)
function saveTok(bytes, name) {
  const url = URL.createObjectURL(new Blob([bytes], { type: "application/octet-stream" }));
  const a = document.createElement("a");
  a.href = url; a.download = name || "ctok-export.tok";
  document.body.appendChild(a); a.click(); a.remove();
  setTimeout(() => URL.revokeObjectURL(url), 60000);
}
