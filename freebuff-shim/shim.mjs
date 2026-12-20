// Freebuff -> OpenAI-compatible shim for ctok.
// Speaks /v1/models + /v1/chat/completions (SSE) on 127.0.0.1:8319 and
// translates to Freebuff's signed /api/v1/chat/completions protocol.
// Run with bun:  bun ~/.ctok/freebuff-shim/shim.mjs
import crypto from 'node:crypto';
import zlib from 'node:zlib';
import fs from 'node:fs';
import http from 'node:http';
import { fileURLToPath } from 'node:url';
import path from 'node:path';

const DIR = path.dirname(fileURLToPath(import.meta.url));
const CFG_PATH = path.join(DIR, 'config.json');
const KEY_PATH = path.join(DIR, 'device-key.json');
const TPL_PATH = path.join(DIR, 'template.json');
const PORT = Number(process.env.FB_SHIM_PORT || 8319);
const HOST = 'https://www.codebuff.com';

const cfg = JSON.parse(fs.readFileSync(CFG_PATH, 'utf8'));
const TOKEN = cfg.token;
const ACTOR = cfg.actorId;
const tpl = JSON.parse(fs.readFileSync(TPL_PATH, 'utf8'));
const OFFICIAL = JSON.parse(fs.readFileSync(path.join(DIR, 'official-tools.json'), 'utf8'));

// ---------- device key (ed25519, registered as client:"cli") ----------
let dev;
if (fs.existsSync(KEY_PATH)) {
  dev = JSON.parse(fs.readFileSync(KEY_PATH, 'utf8'));
} else {
  const { publicKey, privateKey } = crypto.generateKeyPairSync('ed25519');
  const pubRaw = publicKey.export({ format: 'der', type: 'spki' }).subarray(-32);
  const privPkcs8 = privateKey.export({ format: 'der', type: 'pkcs8' });
  dev = { publicKey: Buffer.from(pubRaw).toString('base64url'), privateKey: Buffer.from(privPkcs8).toString('base64url'), keyId: null };
  fs.writeFileSync(KEY_PATH, JSON.stringify(dev));
}
const privKey = crypto.createPrivateKey({ key: Buffer.from(dev.privateKey, 'base64url'), format: 'der', type: 'pkcs8' });
const sha256hex = (b) => crypto.createHash('sha256').update(b).digest('hex');

function signHeaders(method, url, bodyBytes, fetchId) {
  const ts = Date.now();
  const payload = ['freebuff-device-v1', method, new URL(url).pathname, String(ts), sha256hex(bodyBytes ?? Buffer.alloc(0)), fetchId ?? ''].join(' ');
  const sig = crypto.sign(null, Buffer.from(payload), privKey).toString('base64url');
  return { 'x-freebuff-device-key': dev.keyId, 'x-freebuff-device-ts': String(ts), 'x-freebuff-device-sig': sig };
}

const H0 = {
  Authorization: `Bearer ${TOKEN}`,
  'x-freebuff-acting-user-id': ACTOR,
  'x-freebuff-catalog-protocol': '1',
  'x-freebuff-client': 'cli',
  'x-freebuff-client-version': '0.2.39',
};

// ---------- state ----------
let catalog = null;       // {fetchId, rows, at}
let session = null;       // {instanceId, modelKey, handle, expiresAt}
const CATALOG_TTL = 30 * 60 * 1000;

async function api(method, path, { body, raw, signed = true, extraHeaders = {}, fetchId } = {}) {
  const url = HOST + path;
  const bodyBytes = raw ?? (body ? Buffer.from(JSON.stringify(body)) : null);
  const h = { ...H0, ...extraHeaders };
  if (fetchId !== undefined) h['x-freebuff-catalog-fetch'] = fetchId;
  else if (catalog?.fetchId) h['x-freebuff-catalog-fetch'] = catalog.fetchId;
  if (signed && dev.keyId) Object.assign(h, signHeaders(method, url, bodyBytes, catalog?.fetchId));
  if (bodyBytes && !raw) h['content-type'] = 'application/json';
  const r = await fetch(url, { method, headers: h, body: bodyBytes ?? undefined, signal: AbortSignal.timeout(300000) });
  const text = await r.text();
  let json = null;
  try { json = JSON.parse(text); } catch {}
  return { status: r.status, json, text, headers: r.headers };
}

async function ensureDeviceKey() {
  if (dev.keyId) return;
  const r = await api('POST', '/api/v1/freebuff/device-keys', {
    body: { publicKey: dev.publicKey, client: 'cli' }, signed: false,
  });
  if (r.status !== 200 || !r.json?.keyId) throw new Error(`device-keys failed: ${r.status} ${r.text.slice(0, 200)}`);
  dev.keyId = r.json.keyId;
  fs.writeFileSync(KEY_PATH, JSON.stringify(dev));
  console.log('[fb-shim] device key registered:', dev.keyId);
}

async function refreshCatalog(force = false) {
  if (!force && catalog && Date.now() - catalog.at < CATALOG_TTL) return catalog;
  await ensureDeviceKey();
  const url = HOST + '/api/v1/freebuff/models';
  const h = { ...H0, ...signHeaders('GET', url, null, null) };
  const r = await fetch(url, { headers: h, signal: AbortSignal.timeout(60000) });
  const j = await r.json();
  const fetchId = r.headers.get('x-freebuff-catalog-fetch') || j.fetchId;
  catalog = { fetchId, rows: j.rows || [], at: Date.now(), raw: j };
  return catalog;
}

function rowFor(modelKey) {
  return catalog.rows.find((x) => x.key === modelKey);
}

async function admit(modelKey) {
  const row = rowFor(modelKey);
  if (!row) throw new Error(`model ${modelKey} not in catalog`);
  const instanceId = 'cli:' + crypto.randomUUID();
  const r = await api('POST', '/api/v1/freebuff/session/admission', {
    extraHeaders: {
      'x-freebuff-multi-session': '1',
      'x-freebuff-purchase-continuity': '1',
      'x-freebuff-model': row.handle,
      'x-freebuff-wallet-spend-limit': 'session',
      'x-freebuff-instance-id': instanceId,
    },
  });
  if (r.status !== 200) {
    const e = new Error(`admission ${r.status}: ${r.text.slice(0, 200)}`);
    e.status = r.status; e.body = r.json;
    throw e;
  }
  session = {
    instanceId: r.json.instanceId || instanceId,
    modelKey,
    handle: row.handle,
    expiresAt: Date.now() + (r.json.remainingMs || 3600000) - 60000,
  };
  console.log('[fb-shim] admitted', session.instanceId, 'model', modelKey);
  return session;
}

async function releaseSession() {
  if (!session) return;
  const inst = session.instanceId;
  session = null;
  try {
    await api('DELETE', '/api/v1/freebuff/session', {
      extraHeaders: {
        'x-freebuff-multi-session': '1',
        'x-freebuff-purchase-continuity': '1',
        'x-freebuff-instance-id': inst,
      },
    });
  } catch {}
}

async function ensureSession(modelKey) {
  if (session && session.modelKey === modelKey && session.expiresAt > Date.now()) return session;
  if (session) await releaseSession().catch(() => {});
  return admit(modelKey);
}

async function startRun() {
  const r = await api('POST', '/api/v1/agent-runs', {
    body: { action: 'START', agentId: 'base3-free-catalog', ancestorRunIds: [] },
  });
  if (r.status !== 200 || !r.json?.runId) throw new Error(`agent-runs ${r.status}: ${r.text.slice(0, 200)}`);
  return r.json.runId;
}

async function finishRun(runId, status = 'completed') {
  try {
    await api('POST', '/api/v1/agent-runs', {
      body: {
        action: 'FINISH', runId, status, totalSteps: 1, directCredits: 0, totalCredits: 0,
        steps: [{ id: crypto.randomUUID(), stepNumber: 1, credits: 0, childRunIds: [], status: 'completed', startTime: new Date().toISOString() }],
        turnKpis: { durationMs: 0, ttftMs: 0, toolCalls: 0, badToolCalls: 0 },
      },
    });
  } catch {}
}

function todayStr() {
  return new Date().toLocaleDateString('en-US', { month: 'long', day: 'numeric', year: 'numeric' });
}

function buildChatBody(modelKey, messages, sess, runId, stepNum) {
  const row = rowFor(modelKey);
  const meta = { ...tpl.metadata };
  delete meta.freebuff_instance_id;
  meta.freebuff_instance_id = sess.instanceId;
  meta.run_id = runId;
  meta.compaction_root_run_id = runId;
  meta.compaction_root_model = sess.handle;
  meta.llm_step_number = String(stepNum);
  meta.trace_session_id = crypto.randomUUID();
  meta.client_id = crypto.randomBytes(5).toString('hex').slice(0, 10);
  return {
    model: sess.handle,
    codebuff_metadata: meta,
    provider: { data_collection: 'deny' },
    messages,
    tools: OFFICIAL.tools,
    tool_choice: 'auto',
    stream: true,
  };
}

// map shim model id -> catalog key
const MODELS = {
  'freebuff-ds-flash': 'm-8db1ccbba6',        // DeepSeek V4.1 Flash, 1M ctx
  'freebuff-ds-flash-fast': 'm-096e75164d',   // DeepSeek V4.1 Flash Fast, 1M ctx
  'freebuff-solar-pro': 'm-9a7e098cc1',       // Solar Pro 4, 500k ctx
  'freebuff-solar-mini': 'm-69307952f8',      // Solar Mini 4.5, 500k ctx
  'freebuff-glyph': 'm-02244092cb',           // Glyph Cluster, 256k ctx (stealth)
  'freebuff-nemotron': 'm-ddc687c50f',        // Nemotron 3.5 Lightning, 256k ctx
  'freebuff-beam': 'm-9877f4d3ee',            // Beam 1.0, 256k ctx (stealth)
  'freebuff-flint': 'm-52d8f320d5',           // Flint 1.1, 256k ctx (stealth)
};
function catalogKeyFor(shimModel) {
  if (MODELS[shimModel]) return MODELS[shimModel];
  if (shimModel && shimModel.startsWith('m-')) return shimModel;
  return 'm-8db1ccbba6';
}

// ---------- client tool parsing (from ctok's tagged "Available tools" section) ----------
// Lines look like:  - Read(file_path: string (required), offset: integer): Read a file...
function parseClientTools(promptText) {
  const tools = new Map();
  const idx = promptText.indexOf('## Available tools');
  if (idx < 0) return tools;
  const lines = promptText.slice(idx).split('\n');
  let started = false;
  for (const line of lines) {
    if (!line.startsWith('- ')) {
      if (started) break;
      continue;
    }
    started = true;
    const m = line.match(/^- ([A-Za-z_][\w.-]*)\((.*?)\):\s?(.*)$/);
    if (!m) continue;
    const name = m[1];
    const spec = m[2] || '';
    const args = [];
    if (spec.trim()) {
      for (const part of spec.split(',')) {
        const am = part.trim().match(/^([\w.-]+)\s*:\s*([\w.[\]| ]+)/);
        if (!am) continue;
        args.push({ name: am[1], type: am[2].trim(), required: /\(required\)/.test(part) });
      }
    }
    tools.set(name, { args, desc: m[3] || '' });
  }
  return tools;
}

const normToolName = (s) => (s || '').toLowerCase().replace(/[\s_\-]/g, '');

// official tool -> candidate client tool names (first declared match wins)
const TOOL_MAP = {
  list_directory: ['LS', 'list_directory', 'list_dir', 'list_files'],
  glob: ['Glob', 'glob', 'find_files', 'file_search'],
  code_search: ['Grep', 'grep_search', 'code_search', 'search_code', 'search_files'],
  read_files: ['Read', 'read_file', 'view_file', 'read_files', 'open_file'],
  write_file: ['Write', 'write_file', 'create_file', 'save_file'],
  str_replace: ['Edit', 'replace_file_content', 'edit_file', 'str_replace', 'update_file', 'MultiEdit', 'multi_edit'],
  run_terminal_command: ['Bash', 'run_shell_command', 'execute_command', 'shell', 'terminal', 'run_command'],
  read_url: ['WebFetch', 'web_fetch', 'fetch_url', 'read_url', 'fetch'],
  web_search: ['WebSearch', 'web_search', 'search_web', 'websearch'],
  write_todos: ['TodoWrite', 'todo_write', 'update_todos', 'write_todos', 'task_write'],
  ask_user: ['AskUserQuestion', 'ask_user', 'ask_question', 'ask_user_question'],
  skill: ['Skill', 'skill', 'use_skill', 'load_skill'],
};

// canonical arg -> accepted client arg names (first declared wins)
const ARG_ALIASES = {
  file_path: ['file_path', 'path', 'filePath', 'target_file', 'filename', 'file'],
  old_string: ['old_string', 'old_str', 'oldString', 'target', 'search', 'old', 'old_text'],
  new_string: ['new_string', 'new_str', 'newString', 'replacement', 'new_text', 'new'],
  content: ['content', 'text', 'data', 'body', 'new_content'],
  command: ['command', 'cmd', 'script', 'shell_command'],
  pattern: ['pattern', 'query', 'regex', 'search', 'search_pattern'],
  path: ['path', 'directory', 'dir', 'cwd', 'folder', 'search_path'],
  url: ['url', 'uri', 'link', 'address'],
  query: ['query', 'q', 'search_query', 'keywords'],
  prompt_arg: ['prompt', 'objective', 'question', 'instructions'],
  offset: ['offset', 'start', 'start_line', 'from'],
  limit: ['limit', 'max_lines', 'max_results', 'count'],
  timeout: ['timeout', 'timeout_ms', 'timeout_seconds', 'time_limit'],
  description: ['description', 'desc', 'summary', 'explanation'],
  todos: ['todos', 'tasks', 'items', 'steps'],
  questions: ['questions', 'items', 'queries'],
  options: ['options', 'choices', 'answers'],
  multiSelect: ['multiSelect', 'multi_select', 'allow_multiple'],
  edits: ['edits', 'changes', 'replacements', 'operations'],
  skill: ['skill', 'name', 'skill_name', 'command'],
  status: ['status', 'state'],
  task: ['task', 'content', 'title', 'description'],
  activeForm: ['activeForm', 'active_form'],
  label: ['label', 'name', 'title'],
  header: ['header', 'category', 'section'],
  allowMultiple: ['allowMultiple', 'allow_multiple', 'replace_all', 'global'],
};

function declaredArg(spec, canonical) {
  if (!spec._norm) {
    const n = new Map();
    for (const a of spec.args) n.set(normToolName(a.name), a.name);
    spec._norm = n;
  }
  const norm = spec._norm;
  const aliases = ARG_ALIASES[canonical] || [canonical];
  for (const al of aliases) {
    const hit = norm.get(normToolName(al));
    if (hit) return hit;
  }
  // exact canonical fallback
  return norm.get(normToolName(canonical)) || null;
}

function buildArgs(spec, pairs) {
  // pairs: [canonicalKey, value][] -> client arg object, only declared args
  const out = {};
  const used = new Set();
  for (const [ck, v] of pairs) {
    if (v === undefined || v === null) continue;
    const dn = declaredArg(spec, ck);
    if (!dn || used.has(dn)) continue;
    used.add(dn);
    out[dn] = v;
  }
  return out;
}

function clientToolNamed(clientTools, officialName) {
  const cands = TOOL_MAP[officialName];
  if (!cands) return null;
  const byNorm = new Map();
  for (const [n, spec] of clientTools) byNorm.set(normToolName(n), n);
  for (const c of cands) {
    const hit = byNorm.get(normToolName(c));
    if (hit) return { name: hit, spec: clientTools.get(hit) };
  }
  return null;
}

// reverse lookup: declared client arg name -> canonical key
function canonicalForArg(declaredName) {
  const nn = normToolName(declaredName);
  for (const [canon, aliases] of Object.entries(ARG_ALIASES)) {
    if (normToolName(canon) === nn) return canon;
    for (const al of aliases) if (normToolName(al) === nn) return canon;
  }
  return declaredName;
}

// model sometimes calls client tool names directly (from the DSL prompt) —
// pass them through, repairing arg names to what the client declared
function passthroughClientCall(call, clientTools) {
  const byNorm = new Map();
  for (const [n, s] of clientTools) byNorm.set(normToolName(n), n);
  const real = byNorm.get(normToolName(call.name));
  if (!real) return null;
  const spec = clientTools.get(real);
  let a = {};
  try { a = JSON.parse(call.args || '{}'); } catch { a = {}; }
  const out = {};
  const used = new Set();
  for (const d of spec.args) {
    const canon = canonicalForArg(d.name);
    const aliases = ARG_ALIASES[canon] || [canon];
    const candidates = [d.name, canon, ...aliases];
    for (const c of candidates) {
      const hit = Object.keys(a).find((k) => !used.has(k) && normToolName(k) === normToolName(c));
      if (hit !== undefined) { out[d.name] = a[hit]; used.add(hit); break; }
    }
  }
  // keep any args we didn't map (client may accept extras; proxy validates required only)
  for (const [k, v] of Object.entries(a)) {
    if (!used.has(k) && !(k in out)) out[k] = v;
  }
  return [{ name: real, arguments: out }];
}

// translate one official tool_call -> array of {name, arguments} client calls, or null if internal
function translateToolCall(call, clientTools) {
  const name = call.name;
  const pt = passthroughClientCall(call, clientTools);
  if (pt) return pt;
  let a = {};
  try { a = JSON.parse(call.args || '{}'); } catch { a = {}; }
  const J = (n, args) => ({ name: n, arguments: args });

  switch (name) {
    case 'list_directory': {
      const t = clientToolNamed(clientTools, name); if (!t) return null;
      return [J(t.name, buildArgs(t.spec, [['path', a.path ?? '.']]))];
    }
    case 'glob': {
      const t = clientToolNamed(clientTools, name); if (!t) return null;
      const pairs = [['pattern', a.pattern]];
      if (a.cwd && a.cwd !== '.' && a.cwd !== '/') pairs.push(['path', a.cwd]);
      if (a.max_results != null) pairs.push(['limit', a.max_results]);
      return [J(t.name, buildArgs(t.spec, pairs))];
    }
    case 'code_search': {
      const t = clientToolNamed(clientTools, name); if (!t) return null;
      const pairs = [['pattern', a.pattern]];
      if (a.cwd) pairs.push(['path', a.cwd]);
      if (a.maxResults != null) pairs.push(['limit', a.maxResults]);
      return [J(t.name, buildArgs(t.spec, pairs))];
    }
    case 'read_files': {
      const t = clientToolNamed(clientTools, name); if (!t) return null;
      const items = Array.isArray(a.paths) ? a.paths : [];
      const out = [];
      for (const it of items.slice(0, 8)) {
        const p = typeof it === 'string' ? it : it && it.path;
        if (!p) continue;
        const pairs = [['file_path', p]];
        if (it && typeof it === 'object') {
          if (it.offset != null) pairs.push(['offset', it.offset]);
          if (it.limit != null) pairs.push(['limit', it.limit]);
        }
        out.push(J(t.name, buildArgs(t.spec, pairs)));
      }
      return out.length ? out : null;
    }
    case 'write_file': {
      const t = clientToolNamed(clientTools, name); if (!t) return null;
      return [J(t.name, buildArgs(t.spec, [['file_path', a.path], ['content', a.content ?? '']]))];
    }
    case 'str_replace': {
      const reps = Array.isArray(a.replacements) ? a.replacements : [];
      const editT = clientToolNamed(clientTools, 'str_replace');
      const multiT = clientTools && (() => { for (const [n, s] of clientTools) if (normToolName(n) === 'multiedit') return { name: n, spec: s }; return null; })();
      if (reps.length > 1 && multiT) {
        const edits = reps.map((r) => ({
          old_string: r.oldString, new_string: r.newString ?? '',
          ...(r.allowMultiple ? { replace_all: true } : {}),
        }));
        const args = buildArgs(multiT.spec, [['file_path', a.path], ['edits', edits]]);
        return [J(multiT.name, args)];
      }
      if (!editT) return null;
      const out = [];
      for (const r of reps.slice(0, 8)) {
        out.push(J(editT.name, buildArgs(editT.spec, [
          ['file_path', a.path], ['old_string', r.oldString],
          ['new_string', r.newString ?? ''], ['allowMultiple', !!r.allowMultiple],
        ])));
      }
      return out.length ? out : null;
    }
    case 'run_terminal_command': {
      const t = clientToolNamed(clientTools, name); if (!t) return null;
      let cmd = a.command || '';
      if (a.cwd && a.cwd !== '.' && a.cwd !== '/') cmd = `cd -- ${JSON.stringify(a.cwd)} && ${cmd}`;
      const pairs = [['command', cmd]];
      if (a.description) pairs.push(['description', a.description]);
      if (a.timeout_seconds != null && a.timeout_seconds > 0) {
        const dn = declaredArg(t.spec, 'timeout');
        if (dn) {
          const ms = /ms/i.test(dn) ? a.timeout_seconds * 1000 : a.timeout_seconds;
          pairs.push(['timeout', ms]);
        }
      }
      if (a.process_type === 'BACKGROUND') pairs.push(['run_in_background', true]);
      return [J(t.name, buildArgs(t.spec, pairs))];
    }
    case 'read_url': {
      const t = clientToolNamed(clientTools, name); if (!t) return null;
      const pairs = [['url', a.url]];
      pairs.push(['prompt_arg', a.objective || 'Read and summarize this page.']);
      return [J(t.name, buildArgs(t.spec, pairs))];
    }
    case 'web_search': {
      const t = clientToolNamed(clientTools, name); if (!t) return null;
      let q = a.query || '';
      if (a.objective) q += ' — ' + a.objective;
      return [J(t.name, buildArgs(t.spec, [['query', q]]))];
    }
    case 'write_todos': {
      const t = clientToolNamed(clientTools, name); if (!t) return null;
      const todos = (a.todos || []).map((x) => ({
        content: x.task || x.content || '',
        status: x.completed ? 'completed' : 'pending',
        ...(x.activeForm || x.active_form ? { activeForm: x.activeForm || x.active_form } : {}),
      }));
      return [J(t.name, buildArgs(t.spec, [['todos', todos]]))];
    }
    case 'ask_user': {
      const t = clientToolNamed(clientTools, name); if (!t) return null;
      const questions = (a.questions || []).map((q) => ({
        question: q.question || '',
        ...(q.header ? { header: q.header } : {}),
        ...(q.multiSelect != null ? { multiSelect: !!q.multiSelect } : {}),
        options: (q.options && q.options.length ? q.options : [{ label: 'Yes' }, { label: 'No' }])
          .map((o) => ({ label: o.label || '', ...(o.description ? { description: o.description } : {}) })),
      }));
      return [J(t.name, buildArgs(t.spec, [['questions', questions]]))];
    }
    case 'skill': {
      const t = clientToolNamed(clientTools, name); if (!t) return null;
      return [J(t.name, buildArgs(t.spec, [['skill', a.name], ['task', a.args]]))];
    }
    default:
      return null; // internal / unmappable
  }
}

// ---------- lenient <tool_call> parser (port of ctok tagged.c kv_walk) ----------
const kvIdent = (c) => /[A-Za-z0-9_-]/.test(c);
function kvUnquote(s) {
  s = s.trim();
  if (s.length >= 2 && (s[0] === '"' || s[0] === "'") && s[s.length - 1] === s[0]) {
    let o = '';
    for (let i = 1; i < s.length - 1; i++) {
      if (s[i] === '\\' && i + 2 < s.length) {
        const nx = s[++i];
        o += nx === 'n' ? '\n' : nx === 't' ? '\t' : nx;
      } else o += s[i];
    }
    return o;
  }
  return s;
}
function kvValue(s) {
  const u = kvUnquote(s);
  if (!u) return '';
  if (/^[{[]/.test(u) || /^-?[\d.]/.test(u) || /^(true|false|null)$/.test(u)) {
    try { return JSON.parse(u); } catch {}
  }
  return u;
}
// verbatim (key=\n<value>) coercion — matches tagged.c kv_walk: values
// starting with { [ " ' stay literal strings (file contents that happen to
// be JSON must not become objects); only num/bool/null coerce
function kvVerbatim(u) {
  if (u && !/^[{["']/.test(u)) {
    try {
      const v = JSON.parse(u);
      if (v === null || typeof v === 'number' || typeof v === 'boolean') return v;
    } catch {}
  }
  return u;
}
// tokenize respecting quotes; returns [{s,e}] offsets
function kvTokenize(s) {
  const toks = [];
  let i = 0;
  while (i < s.length && toks.length < 512) {
    while (i < s.length && /\s/.test(s[i])) i++;
    if (i >= s.length) break;
    const st = i;
    let q = 0;
    while (i < s.length) {
      const c = s[i];
      if (q) {
        if (c === '\\' && i + 1 < s.length) { i += 2; continue; }
        if (c === q) { q = 0; i++; continue; }
        i++; continue;
      }
      if (c === '"' || c === "'") { q = c; i++; continue; }
      if (/\s/.test(c)) break;
      i++;
    }
    toks.push({ s: st, e: i });
  }
  return toks;
}
// returns {name, args} or null
function kvWalk(text) {
  const args = {};
  let name = null;
  const setKV = (key, val) => {
    const k = key.slice(0, 127);
    if (k.toLowerCase() === 'name' || k.toLowerCase() === 'tool') { name = kvUnquote(val); return; }
    args[k] = kvValue(val);
  };
  const walk = (seg) => {
    const toks = kvTokenize(seg);
    let pendKey = null;
    for (let i = 0; i < toks.length; i++) {
      const t = seg.slice(toks[i].s, toks[i].e);
      const tl = t.length;
      const eq = t.indexOf('=');
      let isKv = false, kn = 0;
      if (eq > 0) {
        let okk = true;
        for (let q = 0; q < eq; q++) if (!kvIdent(t[q])) { okk = false; break; }
        if (okk) { isKv = true; kn = eq; }
      }
      if (!isKv && tl > 1 && t[tl - 1] === ':') {
        let okk = true;
        for (let q = 0; q + 1 < tl; q++) if (!kvIdent(t[q])) { okk = false; break; }
        if (okk) { pendKey = t.slice(0, tl - 1); continue; }
      }
      if (isKv) {
        const vnOff = kn + 1;
        if (vnOff === tl) {
          // key= with empty value -> verbatim until next line-start "ident="
          const restRaw = seg.slice(toks[i].e);
          const leadWs = restRaw.length - restRaw.replace(/^\s+/, '').length;
          const rest = restRaw.slice(leadWs);
          // find boundary: \n + alpha/_ + ident* + '=' (+ space/quote/{/[)
          let vend = rest.length;
          for (let j = 0; j + 2 < rest.length; j++) {
            if (rest[j] !== '\n') continue;
            let k = j + 1;
            if (k >= rest.length || !/[A-Za-z_]/.test(rest[k])) continue;
            while (k < rest.length && kvIdent(rest[k])) k++;
            if (k < rest.length && rest[k] === '=' &&
                (k + 1 >= rest.length || /[\s"'{[]/.test(rest[k + 1]))) { vend = j; break; }
          }
          let u = rest.slice(0, vend).replace(/[ \t\n]+$/, '');
          if (u.length >= 2 && (u[0] === '"' || u[0] === "'") && u[u.length - 1] === u[0]) u = u.slice(1, -1);
          const vk = t.slice(0, kn);
          if (vk.toLowerCase() === 'name' || vk.toLowerCase() === 'tool') name = kvUnquote(u);
          else args[vk.slice(0, 127)] = kvVerbatim(u);
          // tail after boundary -> recurse on remaining text
          const tail = rest.slice(vend + 1).replace(/^\s+/, '');
          if (tail.trim()) walk(tail);
          return;
        }
        setKV(t.slice(0, kn), t.slice(vnOff));
        pendKey = null;
        continue;
      }
      if (pendKey) {
        setKV(pendKey, t);
        pendKey = null;
        continue;
      }
      // bare token: ident -> name or pending key
      let onlyName = true;
      for (let q = 0; q < tl; q++) if (!kvIdent(t[q])) { onlyName = false; break; }
      if (onlyName) {
        let nl = tl;
        if (nl && (t[nl - 1] === ':' || t[nl - 1] === '=')) nl--;
        if (name === null) { name = t.slice(0, nl); continue; }
        pendKey = t.slice(0, nl);
        continue;
      }
    }
    if (pendKey) setKV(pendKey, '');
  };
  walk(text);
  return name ? { name, args } : null;
}

// parse ctok's tagged prompt back into OpenAI-style messages
function parseHistory(promptText) {
  const msgs = [];
  const marks = [];
  // real messages start after the "## Available tools" block; the protocol
  // preamble contains example <tool_result_json> text that must be skipped
  let searchFrom = 0;
  const ti = promptText.indexOf('## Available tools');
  if (ti >= 0) {
    let pos = promptText.indexOf('\n', ti) + 1;
    while (pos < promptText.length && promptText[pos] === '\n') pos++;
    while (promptText.startsWith('- ', pos)) {
      const nl = promptText.indexOf('\n', pos);
      pos = nl < 0 ? promptText.length : nl + 1;
    }
    searchFrom = pos;
  }
  const re = /System instructions:\n|\*\*User\*\*: |\*\*Assistant(?:\(Call IDs?: [^)]*\))?\*\*:\n\n|Verbatim JSON-string result from tool call_id=[^:\n]+:\n<tool_result_json>/g;
  re.lastIndex = searchFrom;
  let m;
  while ((m = re.exec(promptText))) marks.push({ i: m.index, len: m[0].length, text: m[0] });
  if (!marks.length) return msgs;
  for (let k = 0; k < marks.length; k++) {
    const mk = marks[k];
    const start = mk.i + mk.len;
    const end = k + 1 < marks.length ? marks[k + 1].i : promptText.length;
    let seg = promptText.slice(start, end);
    if (k === marks.length - 1) {
      for (const cut of ['\n\nTool choice:', '\n\nReminder:']) {
        const ci = seg.indexOf(cut);
        if (ci >= 0) seg = seg.slice(0, ci);
      }
    }
    seg = seg.trim();
    if (!seg) continue;
    if (mk.text.startsWith('System instructions:')) {
      msgs.push({ role: 'system', content: seg });
    } else if (mk.text.startsWith('**User**')) {
      msgs.push({ role: 'user', content: [{ type: 'text', text: seg }] });
    } else if (mk.text.startsWith('**Assistant')) {
      // (Call IDs: a, b) in the marker
      const idm = mk.text.match(/Call IDs?: ([^)]+)/);
      const ids = idm ? idm[1].split(',').map((s) => s.trim()) : [];
      // extract <tool_call>...</tool_call> blocks
      const calls = [];
      let rest = seg;
      const tcRe = /<tool_call>([\s\S]*?)<\/tool_call>/g;
      let cm;
      const pieces = [];
      let last = 0;
      while ((cm = tcRe.exec(seg))) {
        pieces.push(seg.slice(last, cm.index));
        const inner = cm[1];
        const parsed = kvWalk(inner);
        if (parsed) calls.push({ name: parsed.name, args: parsed.args });
        else calls.push({ name: null, args: null, raw: inner });
        last = cm.index + cm[0].length;
      }
      pieces.push(seg.slice(last));
      // strip think/final_answer wrappers from remaining text
      let text = pieces.join('\n').trim();
      const thinkM = text.match(/<think>([\s\S]*?)<\/think>/);
      let reasoning = null;
      if (thinkM) { reasoning = thinkM[1].trim(); text = text.replace(thinkM[0], ''); }
      text = text.replace(/<\/?final_answer>/g, '').trim();
      const am = { role: 'assistant', content: text || null };
      if (reasoning) am.reasoning_content = reasoning;
      const goodCalls = calls.filter((c) => c.name);
      if (goodCalls.length) {
        am.tool_calls = goodCalls.map((c, i) => ({
          id: ids[i] || `call_hist_${k}_${i}`,
          type: 'function',
          function: { name: c.name, arguments: JSON.stringify(c.args || {}) },
        }));
      }
      if (!am.content && !am.tool_calls) continue;
      msgs.push(am);
    } else if (mk.text.startsWith('Verbatim JSON-string result')) {
      const idm = mk.text.match(/tool call_id=([^:\n]+)/);
      const cid = idm ? idm[1] : '';
      let content = seg.replace(/^<tool_result_json>/, '').replace(/<\/tool_result_json>\s*$/, '');
      try { content = JSON.parse(content); } catch {}
      if (typeof content !== 'string') content = JSON.stringify(content);
      msgs.push({ role: 'tool', tool_call_id: cid, content });
    }
  }
  return msgs;
}

// canned results for tools the shim answers itself (UI/report/internal tools)
function internalToolResult(name, argsJson) {
  let a = {};
  try { a = JSON.parse(argsJson || '{}'); } catch {}
  switch (name) {
    case 'report_project_profile': return JSON.stringify({ status: 'not_enough_context' });
    case 'report_task_check': return JSON.stringify({ delivered: 'undecided' });
    case 'suggest_followups': return JSON.stringify({ ok: true, followups: a.followups || [] });
    case 'render_ui': return JSON.stringify({ ok: true });
    case 'write_todos': return JSON.stringify({ ok: true, todos: a.todos || [] });
    case 'skill': return JSON.stringify({ error: 'no skills are available in this environment' });
    case 'generate_image': return JSON.stringify({ error: 'image generation is not available in this environment' });
    case 'gravity_index': return JSON.stringify({ error: 'third-party service provisioning is not available' });
    case 'read_tool_output': return JSON.stringify({ error: 'no stored tool output with that id; re-run the command if you need its output' });
    case 'ask_user': return JSON.stringify({ answer: 'The user cannot be asked questions in this session. Proceed with your best judgment.' });
    case 'web_search': return JSON.stringify({ error: 'web search is not available in this environment' });
    default: return JSON.stringify({ error: `tool ${name} is not available in this environment` });
  }
}

// ---------- SSE translation ----------
function sseWrite(res, obj) {
  res.write(`data: ${JSON.stringify(obj)}\n\n`);
}

async function handleChat(req, res, body) {
  const shimModel = body.model || 'auto';
  const modelKey = catalogKeyFor(shimModel);
  // extract prompt text: ctok sends a single user message (string or parts)
  let promptText = '';
  const msgs = body.messages || [];
  for (const m of msgs) {
    if (m.role !== 'user') continue;
    const c = m.content;
    if (typeof c === 'string') promptText += c;
    else if (Array.isArray(c)) for (const p of c) if (p.type === 'text') promptText += p.text;
  }
  if (!promptText) {
    res.writeHead(400, { 'content-type': 'application/json' });
    res.end(JSON.stringify({ error: { message: 'empty prompt' } }));
    return;
  }

  res.writeHead(200, {
    'content-type': 'text/event-stream',
    'cache-control': 'no-cache',
    connection: 'keep-alive',
  });
  const id = 'chatcmpl-fbshim-' + crypto.randomBytes(8).toString('hex');
  const created = Math.floor(Date.now() / 1000);
  let finished = false;
  const finish = async (status) => {
    if (finished) return; finished = true;
    try { sseWrite(res, { id, object: 'chat.completion.chunk', created, model: shimModel, choices: [{ index: 0, delta: {}, finish_reason: status === 'completed' ? 'stop' : 'error' }] }); } catch {}
    try { res.write('data: [DONE]\n\n'); res.end(); } catch {}
  };

  const clientTools = parseClientTools(promptText);
  const sys = tpl.system.replace(/Current date: [A-Z][a-z]+ \d{1,2}, \d{4}/, 'Current date: ' + todayStr());
  let history = parseHistory(promptText);
  // drop orphan tool messages (e.g. preamble examples leaking through)
  {
    const open = new Set();
    history = history.flatMap((m) => {
      if (m.role === 'assistant' && m.tool_calls) for (const c of m.tool_calls) open.add(c.id);
      if (m.role === 'tool') {
        if (open.has(m.tool_call_id)) { open.delete(m.tool_call_id); return [m]; }
        return [{ role: 'user', content: [{ type: 'text', text: `Tool result (${m.tool_call_id}): ${m.content}` }] }];
      }
      return [m];
    });
  }
  const messages = [
    { role: 'system', content: sys },
    ...(history.length ? history : [{ role: 'user', content: [{ type: 'text', text: promptText }] }]),
  ];
  if (process.env.FB_DEBUG === '1') {
    fs.appendFileSync('/tmp/fb-prompt.txt', '\n=====\n' + promptText.slice(0, 20000) + '\n');
    fs.writeFileSync('/tmp/fb-messages.json', JSON.stringify(messages, null, 1).slice(0, 60000));
  }

  try {
    await refreshCatalog();
    const runId = await startRun();
    const MAX_STEPS = 12;
    let roleSent = false;
    const emitChunk = (delta, finishReason) => {
      sseWrite(res, { id, object: 'chat.completion.chunk', created, model: shimModel, choices: [{ index: 0, delta, finish_reason: finishReason ?? null }] });
    };

    for (let step = 1; step <= MAX_STEPS; step++) {
      // one upstream completion per step, with session re-admission on failure
      let upstream = null;
      let lastErr = '';
      for (let attempt = 0; attempt < 2 && !upstream; attempt++) {
        const sess = await ensureSession(modelKey);
        const payload = buildChatBody(modelKey, messages, sess, runId, step);
        const raw = Buffer.from(JSON.stringify(payload));
        const gz = zlib.gzipSync(raw);
        const url = HOST + '/api/v1/chat/completions';
        const h = {
          ...H0,
          'content-type': 'application/json',
          'content-encoding': 'gzip',
          'user-agent': 'ai-sdk/openai-compatible/0.0.0-test/codebuff ai-sdk/provider-utils/3.0.25 runtime/browser',
          'x-freebuff-sse-gzip-recovery': '1',
          accept: '*/*',
          ...signHeaders('POST', url, gz, catalog.fetchId),
          'x-freebuff-catalog-fetch': catalog.fetchId,
        };
        const r = await fetch(url, { method: 'POST', headers: h, body: gz, signal: AbortSignal.timeout(300000) });
        if (r.status === 200) { upstream = r; break; }
        lastErr = (await r.text()).slice(0, 1200);
        console.log('[fb-shim] upstream', r.status, lastErr);
        if ([403, 409, 428].includes(r.status)) { session = null; await refreshCatalog(true); continue; }
        break;
      }
      if (!upstream) {
        console.log('[fb-shim] upstream failed:', lastErr);
        if (!roleSent) emitChunk({ role: 'assistant' });
        emitChunk({ content: `\n\n[freebuff upstream error: ${lastErr.slice(0, 300)}]` });
        await finishRun(runId, 'failed');
        await finish('completed');
        return;
      }

      // consume SSE: stream content through, buffer tool_calls
      const dbg = process.env.FB_DEBUG === '1';
      const rawLog = dbg ? fs.createWriteStream('/tmp/fb-upstream.sse', { flags: 'a' }) : null;
      const reader = upstream.body.getReader();
      const dec = new TextDecoder();
      let buf = '';
      let stepContent = '';
      const toolCalls = new Map(); // index -> {id,name,args}
      let upstreamFinish = null;
      const handleChunk = (j) => {
        const ch = j.choices?.[0];
        if (!ch) return;
        const d = ch.delta || {};
        if (!roleSent) { emitChunk({ role: 'assistant' }); roleSent = true; }
        if (typeof d.content === 'string' && d.content) {
          stepContent += d.content;
          emitChunk({ content: d.content });
        }
        if (Array.isArray(d.tool_calls)) {
          for (const tc of d.tool_calls) {
            const ix = tc.index ?? 0;
            if (!toolCalls.has(ix)) toolCalls.set(ix, { id: tc.id || `call_${ix}`, name: '', args: '' });
            const slot = toolCalls.get(ix);
            if (tc.id) slot.id = tc.id;
            if (tc.function?.name) slot.name += tc.function.name;
            if (tc.function?.arguments) slot.args += tc.function.arguments;
          }
        }
        if (ch.finish_reason) upstreamFinish = ch.finish_reason;
      };
      for (;;) {
        const { done, value } = await reader.read();
        if (done) break;
        const chunk = dec.decode(value, { stream: true }).replace(/\r\n/g, '\n');
        if (rawLog) rawLog.write(chunk);
        buf += chunk;
        if (buf.length > 8 * 1024 * 1024) buf = buf.slice(-1024 * 1024);
        let idx;
        while ((idx = buf.indexOf('\n\n')) >= 0) {
          const block = buf.slice(0, idx); buf = buf.slice(idx + 2);
          for (const line of block.split('\n')) {
            if (!line.startsWith('data:')) continue;
            const data = line.slice(5).trim();
            if (data === '[DONE]') continue;
            let j; try { j = JSON.parse(data); } catch { continue; }
            handleChunk(j);
          }
        }
      }
      if (rawLog) rawLog.end();

      const calls = [...toolCalls.values()].filter((c) => c.name);
      if (!calls.length) {
        // plain answer — done
        await finishRun(runId, 'completed');
        await finish('completed');
        return;
      }

      // translate official tool_calls -> client DSL (lenient key=value form)
      const dsl = [];
      const internal = [];
      const missingReq = (t) => {
        // client tool has required args the translation failed to fill
        const spec = clientTools.get(t.name);
        const req = (spec?.args || []).filter((a) => a.required).map((a) => a.name);
        if (!req.length) return false;
        return req.some((r) => !(r in (t.arguments || {})));
      };
      // verbatim args (key=\n<value>) must come last: they capture everything
      // until the next line-start "ident=" followed by whitespace/EOL.
      // strings that look like JSON also go verbatim so kv_value keeps them
      // as strings instead of coercing to obj/arr.
      const dslArg = (k, v) => {
        if (typeof v === 'string') {
          if (v.includes('\n') || v.includes('\r') || /^[{["']/.test(v)) return { text: `${k}=\n${v}`, verbatim: true };
          const needq = !v || /[\s"]/.test(v);
          return { text: `${k}=${needq ? '"' + v.replace(/(["\\])/g, '\\$1') + '"' : v}`, verbatim: false };
        }
        return { text: `${k}=${JSON.stringify(v)}`, verbatim: false };
      };
      for (const c of calls) {
        const tr = translateToolCall(c, clientTools);
        if (tr && tr.length && !tr.some(missingReq)) {
          for (const t of tr) {
            const parts = Object.entries(t.arguments || {}).map(([k, v]) => dslArg(k, v));
            parts.sort((a, b) => (a.verbatim ? 1 : 0) - (b.verbatim ? 1 : 0));
            let s = `<tool_call>${t.name}`;
            for (const p of parts) s += p.verbatim ? `\n${p.text}` : ` ${p.text}`;
            s += '</tool_call>';
            dsl.push(s);
          }
        } else {
          internal.push({ c, kind: tr && tr.length ? 'args' : 'unmapped' });
        }
      }
      if (dsl.length) {
        // hand tool calls to the client; drop internal ones this turn
        if (!roleSent) { emitChunk({ role: 'assistant' }); roleSent = true; }
        dsl.forEach((b, i) => emitChunk({ content: (i ? '\n' : '') + b }));
        if (process.env.FB_DEBUG === '1') console.log('[fb-shim] dsl:', dsl.join(' | ').slice(0, 500));
        console.log(`[fb-shim] step ${step}: ${dsl.length} client tool call(s), ${internal.length} internal dropped`);
        await finishRun(runId, 'completed');
        await finish('completed');
        return;
      }
      if (step >= MAX_STEPS) {
        emitChunk({ content: '\n\n[freebuff: too many internal tool steps]' });
        await finishRun(runId, 'completed');
        await finish('completed');
        return;
      }
      // all internal: answer them ourselves and continue the loop upstream
      messages.push({
        role: 'assistant',
        content: stepContent || null,
        tool_calls: calls.map((c) => ({ id: c.id, type: 'function', function: { name: c.name, arguments: c.args || '{}' } })),
      });
      const intByCall = new Map(internal.map((x) => [x.c, x.kind]));
      for (const c of calls) {
        const kind = intByCall.get(c);
        const content = kind === 'args'
          ? JSON.stringify({ error: `tool call rejected: missing or invalid required arguments for ${c.name}. Re-emit the call with every required parameter filled in.` })
          : internalToolResult(c.name, c.args);
        messages.push({ role: 'tool', tool_call_id: c.id, content });
      }
      console.log(`[fb-shim] step ${step}: ${calls.length} internal tool(s) answered, continuing`);
    }
    await finishRun(runId, 'completed');
    await finish('completed');
  } catch (e) {
    console.log('[fb-shim] error:', e.message);
    try { sseWrite(res, { error: { message: e.message } }); } catch {}
    await finish('error');
  }
}

// ---------- http server ----------
const server = http.createServer(async (req, res) => {
  const u = new URL(req.url, 'http://x');
  try {
    if (req.method === 'GET' && u.pathname === '/v1/models') {
      await refreshCatalog();
      const data = Object.keys(MODELS).map((id) => ({ id, object: 'model', created: 0, owned_by: 'freebuff' }));
      // also expose raw catalog keys that admit OK is unknown; keep it simple
      res.writeHead(200, { 'content-type': 'application/json' });
      res.end(JSON.stringify({ object: 'list', data }));
      return;
    }
    if (req.method === 'POST' && u.pathname === '/v1/chat/completions') {
      let raw = '';
      for await (const c of req) raw += c;
      let body; try { body = JSON.parse(raw); } catch { body = {}; }
      await handleChat(req, res, body);
      return;
    }
    if (req.method === 'GET' && u.pathname === '/healthz') {
      res.writeHead(200, { 'content-type': 'application/json' });
      res.end(JSON.stringify({ ok: true, session: session ? session.instanceId : null }));
      return;
    }
    res.writeHead(404, { 'content-type': 'application/json' });
    res.end(JSON.stringify({ error: { message: 'not found' } }));
  } catch (e) {
    res.writeHead(500, { 'content-type': 'application/json' });
    res.end(JSON.stringify({ error: { message: e.message } }));
  }
});

server.listen(PORT, process.env.FB_SHIM_HOST || '127.0.0.1', async () => {
  console.log(`[fb-shim] listening on 127.0.0.1:${PORT}`);
  try {
    await ensureDeviceKey();
    await refreshCatalog(true);
    console.log('[fb-shim] catalog rows:', catalog.rows.length, 'fetchId ok:', !!catalog.fetchId);
  } catch (e) {
    console.log('[fb-shim] init warning:', e.message);
  }
});
