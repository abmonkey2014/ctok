# ctok

Multi-provider account pool proxy and CLI for Claude Code.

> **ToS warning:** `ctok` proxies web sessions as an unofficial API. Use at your own risk.

## Features

- Encrypted multi-provider account pool (`~/.claude-pool/pool.tok`, CTK1)
- Automatic account rotation, cooldowns, and fallback routing (`order.json`)
- Tagged `<tool_call>Name key=value</tool_call>` DSL with silent self-healing retries
- Modular shared-library build (`libctok_core`, `libctok_tagged`, `libctok_providers`, `libctok_proxy`)
- Built-in MCP stdio server (`ctok mcp`)
- Requested models are honored when a pool provider can actually serve them; if none can, the normal fallback chain applies
- Background model/best-model warming so requests don't pay refresh or probing latency; `CTOK_FAST` / `ctok serve --fast` for low-latency mode

## Build & Install (macOS / Linux)

```sh
make
make install
```

Requires `curl-impersonate` (`brew install curl-impersonate` on macOS).

## CLI Usage

```sh
ctok serve [--port 8317] [--daemon] [--fast]
ctok status
ctok list
ctok refresh
ctok onboard                # guided setup: API keys + platforms
ctok setup                 # Claude Code
ctok setup-codex           # Codex CLI
ctok setup-aider           # Aider
ctok setup-continue        # Continue
ctok setup-goose           # Goose
ctok setup-zed             # Zed
ctok setup-cline           # Cline / Roo Code (VS Code)
ctok setup-llm             # Datasette llm CLI
ctok setup-openwebui       # Open WebUI
ctok setup-env             # Generic Anthropic/OpenAI env vars
```

## Model requests & speed

Clients can send any model id in `model` (including a provider prefix such as
`gemini:gemini-2.5-flash`). ctok first tries only providers whose cached model
catalogs list that exact model, then falls back to the normal `order.json`
chain if no provider can serve it. The real upstream model is still reported in
the response and `[ctok] served …` log.

Cooldown waits are capped at 2 s so an exhausted pool returns an error quickly
instead of holding the request for minutes. Use `CTOK_FAST=1` (or
`ctok serve --fast`) to skip cooldown waits entirely, prewarm every 30 s, and
abort stalled upstream streams (under 200 B/s for 30 s).

`GET /v1/teapot` returns 418, unknown routes return a longer 404 message, and
upstream transport failures return a longer 500 message. Normal requests are
unaffected.

## Releases

Tagged releases (`v*`) are built automatically via GitHub Actions for:
- **macOS (Darwin):** `arm64`, `x64`
- **Linux:** `x64`, `arm64`, `x86`
- **Windows:** `x64`, `arm64`, `x86`
- **Android:** `arm32` (armeabi-v7a), `arm64` (arm64-v8a), `x86`, `x64`

Each release archive (`.zip`) includes the compiled binary, shared libraries, `README.md`, and commit changelog. Android archives contain only the `ctok` binary and its `.so` libraries. Release notes list every commit and what changed.

Android cross-build with the NDK (uses curl-impersonate's prebuilt Android library in `deps/`):
```sh
make TARGET=android ANDROID_ABI=arm64 ANDROID_NDK_HOME=/path/to/ndk
```
`ANDROID_ABI` is one of `arm32`, `arm64`, `x86`, `x64`.

To cut a new release:
```sh
./release.sh v0.1.0
```

## VEX IQ (2nd gen) offline port

Branch `vex-iq-v2` adds a dependency-free, offline build of the core for the
VEX IQ (2nd gen) Brain: CTK1 decrypt/import, `list`, `routes`, `status` and
local `refresh` work, while network commands fail cleanly with
`no network access on VEX IQ brain`. See [VEX.md](VEX.md); host build is
`make TARGET=vex`.
