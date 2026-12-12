# ctok

Multi-provider account pool proxy and CLI for Claude Code.

> **ToS warning:** `ctok` proxies web sessions as an unofficial API. Use at your own risk.

## Features

- Encrypted multi-provider account pool (`~/.claude-pool/pool.tok`, CTK1)
- Automatic account rotation, cooldowns, and fallback routing (`order.json`)
- Tagged `<tool_call>Name key=value</tool_call>` DSL with silent self-healing retries
- Modular shared-library build (`libctok_core`, `libctok_tagged`, `libctok_providers`, `libctok_proxy`)
- Built-in MCP stdio server (`ctok mcp`)

## Build & Install (macOS / Linux)

```sh
make
make install
```

Requires `curl-impersonate` (`brew install curl-impersonate` on macOS).

## CLI Usage

```sh
ctok serve [--port 8317] [--daemon]
ctok status
ctok list
ctok refresh
ctok setup                 # Claude Code
ctok setup-opencode        # OpenCode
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

## Releases

Tagged releases (`v*`) are built automatically via GitHub Actions for:
- **macOS (Darwin):** `arm64`, `x64`
- **Linux:** `x64`, `arm64`, `x86`
- **Windows:** `x64`, `arm64`, `x86`

Each release archive (`.zip`) includes the compiled binary, shared libraries, `README.md`, and commit changelog.

To cut a new release:
```sh
./release.sh v0.1.0
```
