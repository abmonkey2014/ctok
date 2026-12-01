# ctok — Claude account pool proxy for Claude Code

A C CLI + local proxy that lets Claude Code run on claude.ai **free-tier web
sessions** instead of the paid API. It pools multiple claude.ai accounts
(exported from the companion Firefox addon "Claude Account Switcher"), stores
them encrypted, and rotates across them when one hits its message limit.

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

## Build & deploy

```sh
cd ~/.ctok
make                              # produces ./ctok
cp ctok ~/.claude-pool/bin/ctok   # deploy
./ctok refresh                    # reset account state + restart proxy
```

Requires curl-impersonate: `brew install curl-impersonate` (headers in
`/opt/homebrew/include`, lib `-lcurl-impersonate`).

## CLI commands

| Command | Purpose |
|---|---|
| `ctok import <file.tok>` | Import addon `.tok` export (CTK1 encrypted). Merges accounts, refreshes cookies, restarts proxy. |
| `ctok list` | Accounts, status, cooldowns, plan, model count |
| `ctok refresh` | Reset status/cooldowns/model cache on non-expired accounts, restart proxy |
| `ctok unlock` / `lock` | Manage cached pool key (`.key`) |
| `ctok serve [--port N] [--daemon]` | Run proxy (LaunchAgent runs this at login) |
| `ctok setup` | Install claude wrapper + profile; offers to replace `claude` on PATH |
| `ctok uninstall` | Restore real `claude` binary, remove wrapper |
| `ctok status` | Pool + proxy health |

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
  (encrypt-then-MAC), CommonCrypto. Same format the addon exports.
- **`pool.c/h`** — pool state (`pool.tok`), passphrase → derived key cache,
  account helpers (`acctj_*`)
- **`claude.c/h`** — upstream client, one `ClaudeAcct` per account:
  curl-impersonate `chrome146` TLS fingerprint, cookie jar per account,
  per-account `anthropic-anonymous-id`/`device-id` (deterministic from email),
  warmup, `/api/account` (org/models/plan), conversation create/delete,
  completion SSE, free-plan model gating (`claude-sonnet-*`/`haiku-*` only),
  paprika extended-mode toggle for thinking
- **`tagged.c/h`** — tagged tool-call DSL (`<think>`/`<tool_calls>`/`<final_answer>`)
  since claude.ai has no tool API; stream parser + tolerant non-stream parser
- **`proxy.c/h`** — HTTP server + `/v1/messages` translation, rotation
  (round-robin, skips cooldowns/expired), 429 → cooldown from
  `message_limit.resets_at` else 1h, error → 2min backoff (`cdSrc` field:
  `"429"` vs `"error"`), exhaustion message with first-cooldown ETA
- **`main.c`** — CLI; daemon argv renamed to
  `ctok serve — breaking ToS by getting free claude code`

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

Firefox extension "Claude Account Switcher" v2.8.0 (packed at
`~/Downloads/claude-switcher-2.8.0.xpi`, source `~/Downloads/addon-src/`)
exports the encrypted `.tok` pool bundle that `ctok import` consumes.

## Repo

Private: `github.com/abmonkey2014/ctok`
