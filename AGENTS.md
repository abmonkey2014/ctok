# ctok — multi-provider account pool proxy for Claude Code

A C CLI + local proxy that lets Claude Code run on pooled accounts across
several providers: claude.ai free-tier web sessions, consumer Claude OAuth
tokens, Gemini API keys, agy/devin CLI backends, and ChatGPT web sessions.
Accounts are stored encrypted and rotated when one hits its limit.

> ToS warning: this proxies claude.ai web sessions as an unofficial API. It
> violates Anthropic's terms of service. Accounts can be banned. Use at your
> own risk.

## Locations

| What | Path |
|---|---|
| Source (this repo) | `~/.ctok/` |
| Built binary (repo) | `~/.ctok/ctok` |
| Deployed binary | `~/.claude-pool/bin/ctok` |
| Pool state (encrypted) | `~/.claude-pool/pool.tok` (CTK1) |
| Cached derived key | `~/.claude-pool/.key` (0600) |
| Cookie jars (per account) | `~/.claude-pool/jars/*.jar` |
| Claude Code profile dir | `~/.claude-pool/profile` (CLAUDE_CONFIG_DIR) |
| Claude wrapper | `~/.claude-pool/bin/claude` (installed over real `claude`) |
| LaunchAgent | `~/Library/LaunchAgents/com.ctok.serve.plist` |
| Proxy logs | `~/.claude-pool/serve.log` |
| Proxy port | `127.0.0.1:8317` |
| Freebuff shim | `~/.ctok/freebuff-shim/shim.mjs` (Bun, `127.0.0.1:8319`, gitignored — holds token+device key) |

## Freebuff backend

`freebuff-shim/` is an OpenAI-compatible proxy that drives Freebuff's
signed chat protocol (`www.codebuff.com/api/v1/*`): Ed25519 device key in
`device-key.json`, session admission (`cli:<uuid>` instance id, 5-slot cap,
release via `DELETE /api/v1/freebuff/session`), gzip `chat/completions`
with `fbm1.*` model handles from `/api/v1/freebuff/models`. It parses ctok's
tagged DSL prompt back into OpenAI messages (`parseHistory`), sends the
official 19-tool list upstream, and translates native `tool_calls` back
into `<tool_call>` DSL — internal Freebuff tools get canned results and the
loop continues (max 12 steps). Only 8 catalog models admit on the free tier
(DeepSeek V4.1 Flash/Fast 1M ctx, Solar Pro 4/Mini 4.5 500k, plus stealth
Glyph Cluster/Nemotron 3.5 Lightning/Beam 1.0/Flint 1.1 at 256k); everything
else returns `409 model_unavailable`. Anti-abuse: repeated near-identical
prompts earn `403 prompt_policy_refused` strikes (reset at midnight) — vary
prompts, don't retry loops. `FB_DEBUG=1` dumps `/tmp/fb-prompt.txt`,
`/tmp/fb-messages.json`, `/tmp/fb-upstream.sse`. Registered in ctok as
provider id `freebuff` (openai.c `kProviders`, order.json routes).

## Build & deploy

```sh
cd ~/.ctok
make                              # produces ./ctok + src/libctok_*.dylib + libs/libctok_prov_*.dylib
make calm                         # debug build: compiles out guard protections (-DCTOK_CALM)
make install                      # deploys to ~/.claude-pool/bin/
make gui                          # builds macos/libctok_gui.dylib (needs swiftc/Xcode CLT)
make app                          # assembles CtOk.app (self-contained GUI bundle)
./ctok refresh                    # reset account state + restart proxy
```

## macOS app / GUI

`ctok gui` dlopens `libctok_gui.dylib` (SwiftUI, `macos/CtOkGUI.swift`,
built via `swiftc -emit-library`) and runs the app interface — it is the
only path that shows a GUI; plain CLI commands never load it. `make app`
produces `CtOk.app`: `Contents/MacOS/ctok-gui` (tiny launcher, named so
to avoid the case-insensitive `ctok` collision) execs `ctok gui`, with
`ctok` + all libctok dylibs under `Contents/MacOS/{,src,libs}` so the
guard image audit accepts them wherever the app lives. `make install`
copies `libctok_gui.dylib` into `~/.claude-pool/bin/` when built.

Non-interactive secrets for agents/GUI: `CTOK_POOL_PASS` supplies the
pool passphrase to `unlock` (creates pool.tok if missing) and
`ensure_unlocked`; `CTOK_IMPORT_PASS` supplies the .tok password to
`import`. The GUI stores the passphrase in the login Keychain
(service `com.ctok.pool`) only on opt-in. Provisioning (Setup tab)
runs brew deps → bun shim symlink → repo pull/clone → make →
make install → LaunchAgents (embedded `@@HOME@@` plist templates) →
proxy start; freebuff `config.json`/`device-key.json` are flagged as
manual since they can't be invented.

## GitHub & Releases

Always keep GitHub (`origin`) updated after making changes:
- Commit and push changes to GitHub (`git push`).
- For versioned releases, run `./release.sh vX.Y.Z` to tag, show commits, and push — this triggers the GitHub Actions workflow (`.github/workflows/release.yml`) which verifies zero-warning compilation and builds `.zip` artifacts for Windows (`x64`, `arm64`, `x86`), Linux (`x64`, `arm64`, `x86`), macOS (`arm64`, `x64`), and Android (`arm32`/armeabi-v7a, `arm64`, `x86`, `x64`). Android archives hold only the `ctok` binary and its `.so` libs (`libcurl-impersonate.so`, `libc++_shared.so`, `libctok_*.so`, `libs/libctok_prov_*.so`); build with `make TARGET=android ANDROID_ABI=<arm32|arm64|x86|x64> ANDROID_NDK_HOME=<ndk>`. Release notes list every commit since the previous tag with its body.

Requires curl-impersonate: `brew install curl-impersonate` (headers in
`/opt/homebrew/include`, lib `-lcurl-impersonate`).

## CLI commands

| Command | Purpose |
|---|---|
| `ctok import <file.tok>` | Import addon `.tok` export (CTK1 encrypted). Merges accounts, refreshes cookies, restarts proxy. |
| `ctok list` | Accounts, status, cooldowns, plan, model count |
| `ctok models <idx\|id>` | Force model refresh for one account, print model ids (debug) |
| `ctok routes [model...]` | Show provider order resolved from order.json (debug) |
| `ctok add-gemini <key>...` | Add Gemini API key(s) |
| `ctok add-agy` / `add-devin` | Add agy/devin CLI backend |
| `ctok add-oauth <token>...` | Add Claude consumer OAuth tokens (`sk-ant-oat01-…`) — last-resort fallback |
| `ctok add-chatgpt <cred>` | Add ChatGPT web session: `a=b; c=d` cookie header or bare accessToken |
| `ctok remove <idx\|id>` | Remove an account |
| `ctok refresh` | Reset status/cooldowns/model cache on non-expired accounts, restart proxy |
| `ctok unlock` / `lock` | Manage cached pool key (`.key`) |
| `ctok serve [--port N] [--daemon] [--fast]` | Run proxy (LaunchAgent runs this at login); `--fast` sets `CTOK_FAST=1` |
| `ctok onboard` | Guided setup: fresh-install detect → pool passphrase → service picker (gemini/openai-compat/agy/devin api keys + deprecated session providers) → platform picker runs the matching `setup-*` |
| `ctok setup` | Install claude wrapper + profile; offers to replace `claude` on PATH |
| `ctok uninstall` | Restore real `claude` binary, remove wrapper |
| `ctok status` | Pool + proxy health |
| `ctok gui` | Open the macOS GUI (dlopens libctok_gui.dylib; see "macOS app / GUI") |
| `ctok mcp [--port N] [--http] [--toolbridge f]` | MCP server. When `DISPLAY` is set and xdotool+scrot/import exist, also exposes `desktop_*` tools (screenshot→MCP image+PNG path, click/move/type/key/scroll/active_window) for driving a virtual XFCE desktop. Used on the server for Unity/GUI agent work. | MCP server. stdio mode exposes `subagent_inf` — forwards prompts through the proxy's `gemini-web:` route (raw text mode), effectively unlimited requests; tools/call runs on threads so parallel calls work. `--http` serves the same dispatch over a minimal HTTP/1.1 JSON-RPC endpoint (for agy's http-only MCP support; prints `ctok-mcp-http <port>` banner). `--toolbridge <file>` swaps `tools/list` to the client's Anthropic `tools` array (input_schema→inputSchema) and executes `tools/call` locally via `toolbridge.c` (Read/Write/Edit/MultiEdit/Bash/Glob/Grep/LS/WebFetch/TodoWrite). |

## Architecture

```
Claude Code ──ANTHROPIC_BASE_URL=127.0.0.1:8317──> ctok proxy
                                                        │
              /v1/messages ──normalize──> tagged prompt │
                                                        ▼
                                   claude.ai web session (per account)
                                   warmup /new → /api/account →
                                   chat_conversations → completion SSE
                                                        │
              upstream SSE ──translate──> Anthropic SSE │
```

- **`json.c/h`** — minimal JSON parser/serializer (JVal tree)
- **`tok.c/h`** — CTK1 container: PBKDF2-SHA256 → AES-256-CBC + HMAC-SHA256
  (encrypt-then-MAC), CommonCrypto on macOS, OpenSSL elsewhere, or the
  self-contained `crypto_min.c` when built with `-DCTOK_MIN_CRYPTO` (Android
  NDK build, embedded ports). Same format the addon exports.
- **`guard.c/h`** — process hardening, `guard_init()` at top of `main()`:
  PT_DENY_ATTACH/prctl dumpable-off, env-var stripping (DYLD_*/LD_*),
  parent-exe check, P_TRACED/TracerPid watchdog, process scanner that
  SIGKILLs debugger/injector cmdlines referencing our pid (lldb, frida,
  dtrace, ghidra, proxies, etc — matched on exe name + pid token, never
  argv text of the parent), dyld image audit (foreign dylib = instant
  exit), self-integrity hash. `ctok serve --daemon` re-execs self so the
  watchdog survives (fork drops threads). `make calm` builds with
  `-DCTOK_CALM` to compile all of it out.
- **`pool.c/h`** — pool state (`pool.tok`), passphrase → derived key cache,
  account helpers (`acctj_*`)
- **`toolkit.c/h` + `toolkit_abi.h`** — plugin system for injecting new
  tool calls into ctok itself. Drop a `*.dylib`/`*.so` exporting
  `ctok_toolkit()` (see `toolkit_abi.h`, example `toolkit/sample.c`) into
  `~/.claude-pool/toolkit/` (or `CTOK_TOOLKIT_DIR`, `./toolkit`,
  `<exe>/../toolkit`; realpath-deduped, dlopen'd lazily on first request).
  Plugin tools are merged into the prompt's `tools` array (kept out of the
  upstream request's native tool list) — when the model emits a
  `<tool_call>` for one, `call()` runs locally, the result is fed back
  upstream as a user message, and generation continues: the client never
  sees a `tool_use` block, so apps get tools they don't natively have.
  Works in both stream and non-stream paths, capped at 8 exec
  round-trips/request.
- **`acct.c` + `acct_int.h`** — provider-agnostic `ClaudeAcct` wrapper
  (account JSON node, mutex, status/cooldown accessors, cookie-jar seeding)
  used for every account type regardless of translator
- **`prov.c/h`** — provider dylib loader. Each translator builds its own
  dylib under `libs/libctok_prov_<name>.<ext>` (`claude`, `gemini`
  [api+web], `acp` [agy+devin], `oauth`, `chatgpt`, `openai`), dlopen'd at
  runtime via `dlsym`. Missing dylib never crashes: calls fail with
  `no translater found can't be used`, routing skips those accounts, and
  `ctok list` tags them. `CTOK_PROV_DIR` overrides the search dir.
- **`claude.c/h`** — claude.ai translator (provider dylib):
  curl-impersonate `chrome146` TLS fingerprint, cookie jar per account,
  per-account `anthropic-anonymous-id`/`device-id` (deterministic from email),
  warmup, `/api/account` (org/models/plan), conversation create/delete,
  completion SSE, free-plan model gating (`claude-sonnet-*`/`haiku-*` only),
  paprika extended-mode toggle for thinking
- **`tagged.c/h`** — tagged tool-call DSL (`<think>`/`<tool_calls>`/`<final_answer>`)
  since claude.ai/chatgpt.com have no tool API; stream parser + tolerant
  non-stream parser. Tool-call JSON salvage ladder (models emit malformed
  JSON constantly): strict `jparse` → `json_repair_toolargs` (literal
  control chars in strings, ``` fences, trailing commas, stray `\` before
  invalid escapes like `\:`) → `json_salvage_stray_quote` (delete-one-`")
  → `TE_TOOL_FAIL`. `CTOK_DEBUG=1` dumps failures to
  `/tmp/ctok-toolraw.log`. Tag matching strips whitespace inside tag
  candidates (`<tool\n_calls>` seen in the wild); `<tool_call(s)>` also
  breaks out of an unclosed `<final_answer>`/`<think>` block.
  Unparseable blocks emit `TE_TOOL_FAIL` (never raw markup); proxy.c
  validates each call against the request's `tools` (name + required
  params, case-insensitive canonicalization) and on rejection retries
  upstream with the assistant attempt + reason appended to the prompt
  (max 2, even mid-stream — the retry's thinking blocks are suppressed
  so already-sent content isn't duplicated); exhausted retries surface
  `[tool call rejected: <why>]` as text.
  Lenient tool-call format: `<tool_call>` also accepts non-JSON args —
  `ToolName key=value`, `key: value` lines, or `key value` pairs
  (quoted values may contain spaces; numbers/bools/objects auto-coerced).
  A `key=` with empty value captures the rest verbatim (no unescape/coerce)
  until the next line-start `ident=` marker — how large args like Write
  `content` / Edit `old_string`+`new_string` survive intact.
  `parse_tool_lenient`/`kv_walk` is the last resort after the JSON salvage
  ladder, in both streaming and tolerant paths. Prompts steer single calls
  to the lenient form and `<tool_calls>` JSON only for parallel calls, and
  require the model to self-verify name/required-params/schema before
  emitting.
- **`gemini.c/h`** — Gemini Developer API (`generativelanguage.googleapis.com`)
  provider, native SSE translation via `GeminiCB`. Dispatches to geminiweb.c
  when the account has cookies instead of an `apiKey`. `gemini_best_model`
  trial-and-error picker: ranks catalog ids (pro>flash>lite>auto, skips
  preview/exp), probes top 8 with 1-token `generateContent` requests, caches
  winner in account `bestModel`; used for auto/pool picks.
- **`geminiweb.c/h`** — gemini.google.com **web session** provider (batchexecute
  `BardChatUi` protocol, curl-impersonate chrome146). Bootstrap `GET /app`
  extracts at-token (`SNlM0e`→renamed `thykhd`, fallback `AF…` value scan),
  `cfb2h`→`gwBl` (fallback `boq_…` scan), `FdrFJe`→`gwSid`, `TuX5cc`→`gwHl`
  (cached 30min; obfuscated keys rotate — prefer value-pattern fallbacks). `otAQ7b` batchexecute → model catalog (`payload[15]` rows:
  0=hash,17=mode,19/11/12=name; `payload[24]`=thinking levels; `payload[14]`=
  account status codes like 1016 appear on WORKING sessions — catalog rows
  are authoritative). `jSf9Qc` → tier→`gwTier`.
  `StreamGenerate` posts the 99-slot inner payload with
  `x-goog-ext-525001261/525005358/73010989/73010990-jspb` headers; wrb.fr frames
  are length-prefixed lines parsed incrementally — text `candidate[1][0]`,
  thinking `candidate[37][0][0]` (both cumulative snapshots → emit diffs),
  phase `candidate[8][0]` (2=done), quota notice `payload[52]`→429/-2.
  Accounts: `type:"gemini"` + `cookies` (no `apiKey`) ⇒ web; cookie jar
  `jars/<id>-gem.jar` seeded like chatgpt.c. Models get ids
  `gemini-<normalized-display>` + `hash`/`mode` fields; unknown model →
  `gwDefId` fallback.
- **`acp.c/h`** — agy/devin CLI ACP backends; emits Anthropic events into
  `ClaudeCB` so proxy.c translation is unchanged. For agy requests carrying
  `tools`, acp_complete spawns `ctok mcp --http --toolbridge <tools.json>`
  (ephemeral port, banner `ctok-mcp-http <port>` on stdout) and attaches it
  as an `{"type":"http"}` mcpServer in `session/new` — agy only supports
  http MCP (`mcpCapabilities:{http:true}`; stdio entries handshake but their
  tools never reach the model). `session/request_permission` is allowed only
  for tool names in the request's `tools` (bridged MCP calls); agy's own
  built-in tools stay cancelled. The tagged-DSL path remains the fallback
  when agy emits tool calls as text instead. Spawned+initialized ACP
  processes are pooled (`g_warm`, max 8, 5min idle reap) keyed by
  type|bin|model — each request still gets a fresh `session/new`, and
  `wait_rpc_id` filters `session/update`/permission traffic by sessionId so
  stale sessions on a reused process can't leak into a new response.
  Transport/session failures mark the proc bad so it is killed, not pooled.
- **`oauth.c/h`** — consumer OAuth tokens → `api.anthropic.com/v1/messages`
  with `anthropic-beta: oauth-2025-04-20`; native Anthropic SSE passes straight
  through `ClaudeCB`. Used as the last-resort provider when every other pool
  is exhausted.
- **`chatgpt.c/h`** — chatgpt.com web session: per-account cookie jar →
  `GET /api/auth/session` → `accessToken` (cached 12h, manual `accessToken`
  field supported for cookie-less accounts) → `POST /backend-api/conversation`
  SSE → translated to synthetic Anthropic events. One 401 retry with a fresh
  token; conversations deleted async (PATCH `is_visible:false`).
- **Requested-model routing**: explicit `model` values get a strict pass
  (`pick_account` → `pool_has_model` → `acct_has_model` → `try_route_entries`
  `strict=1`) that only considers providers whose cached catalogs list that id
  (prefix/`-thinking`/date normalized), then the original fallback pass. Pin
  mode (`CTOK_ONLY_PROVIDER`) keeps its old `auto` behavior.
- **Speed / prewarm**: `prewarm_thread` refreshes stale catalogs (gemini 10 min,
  agy/devin/chatgpt 6 h) and probes `gemini_best_probe` off the request path on
  a JSON snapshot (throttled by `bestTriedAt`, 10 min), so requests don't pay
  refresh/probe latency. Cooldown holds are capped at 2 s. `CTOK_FAST=1`
  (or `ctok serve --fast`) skips cooldown holds, prewarms every 30 s, and adds
  `CURLOPT_LOW_SPEED_LIMIT/TIME` (200 B/s, 30 s) to upstream handles.
- **Joke responses** (always on, off hot path): `GET /v1/teapot` → 418, unknown
  routes → longer 404 text, upstream transport failures → longer 500 text. No
  crashes, floods, or obfuscated payloads.
- **`order.c/h` + `order.json`** — data-driven model→provider routing.
  `order.json` is embedded into the binary at build time (Makefile generates
  `order_json.c`); edit it + `make` to change routing, no C changes needed.
  First-match-wins routes (`prefix:`/`exact:`/`default`); each route lists
  ordered provider ids (`claude`, `gemini_api`, `gemini_web`, `agy`, `devin`,
  `chatgpt`, `oauth`) with an optional upstream `model` override used only for
  `auto`/`pool` requests. Default chain: claude(sonnet-4-5) → gemini_api
  (2.5-flash) → agy → devin → chatgpt → oauth → gemini_web. Debug with
  `ctok routes [model ...]`. `CTOK_POOL_ALL` env override was removed.
- **Single-provider pinning**: env `CTOK_ONLY_PROVIDER=<id>` +
  `CTOK_PIN_MODEL=<model>` makes `pick_account` skip order.json entirely —
  used for the gemini-cli second port (`ctok serve --port 8318` with
  `gemini_web`/`gemini-auto`).
- **Gemini API shim** (`/v1beta/models/<m>:generateContent` and
  `:streamGenerateContent?alt=sse`, plus `GET /v1beta/models`): translates
  Gemini requests ↔ Anthropic `/v1/messages` over a loopback socket
  (`LB` client in proxy.c), so Google's gemini-cli can use ctok via
  `GOOGLE_GEMINI_BASE_URL`. Supports text/thinking/functionCall parts,
  functionDeclarations→tools, generationConfig passthrough, SSE streaming.
  Auth headers are ignored. Powers `~/.gemini-cli/gemini-cli` wrapper
  (see `~/.gemini-cli/AGENTS.md`; work lives on branch `gemini-cli`).
  bind/listen/accept, one thread per conn, header+body parse
  (content-length + chunked), `x-ctok-shim`/`x-ctok-priority` headers,
  docker-net taunt, `Client` IO helpers (`csend`/`http_json`/`sse_*`),
  and `hs_serve(port, bind, route_fn)` dispatch. proxy.c only supplies
  the route table (`proxy_route`) — transport changes never force a
  proxy rebuild.
- **`proxy.c/h`** — `/v1/messages` translation, rotation
  (round-robin, skips cooldowns/expired), 429 → cooldown from
  `message_limit.resets_at` else 1h, error → 2min backoff (`cdSrc` field:
  `"429"` vs `"error"`), exhaustion message with first-cooldown ETA.
  Consumes `order_resolve()` for provider order; `servedModel` reports the
  real upstream model in `message_start`/response `"model"` and logs
  `[ctok] served <req> -> <real> (<acct>)`. Gemini auto/pool picks call
  `gemini_best_model` first.
- **`main.c`** — CLI; daemon argv renamed to
  `ctok serve — breaking ToS by getting free claude code`

## API-key transition

Session/cookie providers (claude web, chatgpt, gemini web, aimode, oauth) are deprecated and being phased out in favor of API-key providers (gemini apiKey, openai-compatible). `acct_deprecated()` in main.c marks them; `ctok list` tags `[deprecated]`, `ctok serve` prints the transition notice + count. `pool_create()` makes a fresh pool without a .tok import (used by `ctok onboard`).

## Key behaviors / gotchas

- **Stateless upstream**: every request creates a fresh claude.ai
  conversation, streams one completion, then DELETEs it. Full history is
  re-serialized into the prompt each turn — that's the token cost.
- **`ensure_dir()` does NOT create the last path component** — callers must
  `mkdir()` the final dir themselves (bit us once: `jars/` never existed).
- **Never send requests with zero cookies** — always seed the jar from the
  account's full `cookies` array (stored at import), not just `sessionKey`.
- **UTF-8**: upstream SSE deltas can split multibyte chars AND contain invalid
  bytes. All client-bound deltas go through `emit_delta_text()` which buffers
  to char boundaries and drops malformed sequences. `utf8_clean_str()` does
  the same for non-stream bodies.
- **Parser UAF**: `on_char` must copy the matched tag before freeing
  `tagBuf` — `handle_tag` uses the pointer.
- **`sanitize_system`**: empty system prompt → NULL buffer crash (fixed);
  strips Claude Code/Codex boilerplate, collapses blank lines.
- **`refresh`/`import` restart the proxy** so the daemon reloads pool state.
  LaunchAgent `KeepAlive` respawns it regardless.
- **Debug**: run `CTOK_DEBUG=1 ./ctok serve` (foreground) → raw upstream
  display text to `/tmp/ctok-upstream.log`, parser events to
  `/tmp/ctok-tagged.log`.
- Account statuses: `active` / `error` (2min cd) / `expired` (dead
  sessionKey — re-export `.tok` from addon and `ctok import` to fix).

## Companion addon

Firefox extension "ctok Account Pool Exporter" v4.0.0 — source
`~/.ctok/addon/` (load unpacked via `about:debugging` → This Firefox → Load
Temporary Add-on → `manifest.json`).

- **Auto-capture** (`background.js`): content scripts announce every page load
  on supported hosts; the background grabs cookies + profile identity and
  stores accounts named by email/name — no buttons needed. Sites:
  claude.ai (`/api/account` → email_address), chatgpt.com
  (`/api/auth/session` → user + accessToken), gemini.google.com (Google
  cookies + `accounts.google.com/ListAccounts` identity), aistudio.google.com
  (DOM API-key scan → one account per key), plus all `CTOK_PROVIDERS` hosts
  (pattern scan → openai accounts). `tabs.onUpdated` re-captures on nav
  complete; popup "Capture this tab" forces a rescan.
- Popup is a plain account list + export; manual add remains for OAuth tokens
  and provider keys that can't be auto-detected.
- Export writes a CTK1 `.tok` via `ctk1.js` — a WebCrypto port of `tok.c`
  (PBKDF2-SHA256 250k iters → AES-256-CBC + HMAC-SHA256 encrypt-then-MAC).
  Verified roundtrip against the C decryptor.
- `.tok` payload: `{v:1, accounts:[{id,type,...}], sessions:{id:{cookies:[…]}}}`.
  `type` absent ⇒ claude; `gemini` needs `apiKey` (Developer API) or `cookies`
  (gemini.google.com web session), `oauth` needs `token`,
  `chatgpt` needs `cookies` and/or `accessToken`. `pool_import` preserves all
  of these (claude's `sessionKey` is derived from the cookies array).

## Repo

Private: `github.com/abmonkey2014/ctok`

## Commits

- NEVER add attribution trailers to commits: no "Generated with …", no
  "Co-Authored-By: …", no tool/agent branding of any kind. Plain subject +
  body only.

## Freebuff shim + LaunchAgents

`freebuff-shim/shim.mjs` (Bun, 127.0.0.1:8319) translates OpenAI chat
completions → Freebuff's signed agent-run API. Secrets (`config.json`,
`device-key.json`) stay local; shim sources + `template.json` are committed.
ctok provider id `freebuff`, default model `freebuff-solar-pro`.

LaunchAgents (all `RunAtLoad`+`KeepAlive` except autoupdate):
- `com.ctok.fb-shim` — the shim
- `com.ctok.serve` — `ctok serve --port 8317`
- `com.ctok.autoupdate` — `auto-update.sh` every 6h: ff-only pull, `make`,
  `make install`, `ctok refresh`; skips when the tree is dirty

Logs: `freebuff-shim/shim.log`, `~/.claude-pool/serve.log`,
`autoupdate.log`. Debug: `FB_DEBUG=1` dumps `/tmp/fb-*.txt|json|sse`.
