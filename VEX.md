# ctok on VEX IQ (2nd gen) Brain (branch `vex-iq-v2`)

An offline port of ctok's core that runs as a VEX IQ (2nd gen) user program:
it decrypts CTK1 files, inspects pools, and resolves routes, while every
network path is stripped out and fails cleanly. This is a side branch to see
how far the core can be pushed on the Brain.

## The hardware (why this port looks like this)

- **Not Linux.** The IQ (2nd gen) Brain runs VEXos, a closed real-time OS.
  User programs are native 32-bit Arm EABI `.elf` images built with the
  VEXcode IQ / VEX VS Code extension toolchain (Clang + arm-none-eabi, C/C++,
  one program per slot, downloaded over USB-C or Bluetooth).
- **No shell or processes.** There is no way to launch an arbitrary binary,
  no `dlopen`, no pthread, no `fork`/`exec`, no filesystem outside the SD card.
- **No network sockets.** The Brain has Bluetooth/VEXnet for the Controller
  and VEXcode connections, but no Wi-Fi and no socket API. Everything that
  talks to an upstream provider is therefore stubbed out.
- **Tight RAM.** VEX quotes ~96 KB for user code and variables (12x gen 1).
  PBKDF2-HMAC-SHA256 (250,000 iterations) fits, but keep `pool.tok` small
  (a few accounts); decrypting needs roughly 3x the file size at peak.
- **Storage.** microSD card, FAT32, files in the root directory only, names
  case-sensitive. Standard C `fopen`/`fread`/`fwrite` work against the SD
  root. Output goes to the Console with `printf` (VEXcode Monitor window
  after connecting to the Console Serial Port, or the VS Code terminal).

## What works offline

- **CTK1 decrypt/encrypt** — `crypto_min.c` implements SHA-256, HMAC-SHA256,
  PBKDF2-HMAC-SHA256 and AES-256-CBC (PKCS7) with no external libraries. It
  reads and writes the same CTK1 format as the desktop build (verified
  against independently generated files).
- `import <file.tok> [pass]` — decrypt an addon-exported `.tok`, build
  `pool.tok` bound to this device, cache the derived key.
- `unlock [passphrase]` / `lock` — decrypt `pool.tok` and cache/remove the key.
- `list` — print accounts (type, email/id, status, cooldowns, plan, model
  count) tagged `[offline: no translater]`.
- `routes [model...]` — provider order resolved from the embedded `order.json`.
- `status` — pool files, lock state, offline/network status.
- `refresh` — reset cooldowns/status locally and save (no proxy restart).
- `remove <idx|id|email>` — remove an account from the pool.
- `add-oauth`, `add-chatgpt`, `add-gemini-web`, `add-aimode` — store
  credentials offline (model discovery fails, requests will fail later).

## What fails cleanly (needs the network)

`serve`, `mcp`, `models <idx|id>`, `add-gemini`, `add-openai`, `add-agy`,
`add-devin`, `providers`, `setup*`, `onboard`, `keygen`, `keys`, `log`,
`uninstall` all return an error such as:

```
serve failed: no network access on VEX IQ brain (the proxy needs TCP sockets)
gemini-abc refresh failed: no network access on VEX IQ brain
```

## What is stripped

No curl / libcurl-impersonate, no OpenSSL, no CommonCrypto, no provider
`.so`/`.dylib` translators, no `dlopen`, no pthread, no sockets, no
`fork`/`exec`/`system`/`popen`, no guard anti-debug code, no HTTP/HTTPS proxy
or TLS server, no launchd/daemon logic. One program image, stdio only.

## Files

| File | Role |
|---|---|
| `vex/vex_platform.{h,c}` | Pool home path, passphrase input, random bytes, file helpers, device id, time hook. Host uses `$CTOK_VEX_HOME` / `$HOME/.claude-pool`; device uses SD root (flat names `pool.tok`, `pool.salt`, `pool.key`). |
| `vex/vex_stubs.c` | Provider stubs: every translator call fails with `no network access on VEX IQ brain`. |
| `vex/vex_main.c` | Offline CLI engine (`ctok_vex_main`) plus host `main()`. |
| `vex/main.cpp` | VEXcode IQ / VS Code VEX extension C++ wrapper example. |
| `crypto_min.{c,h}`, `json.c`, `tok.c`, `order.c`, `order_json.c`, `pool.c` | Reused ctok core, with `#ifdef CTOK_VEX` paths for flat files, no threads, chunked reads, direct writes. |

Bare-metal Arm targets (`__arm__`/`__thumb__`, not Linux/Apple/Windows)
auto-define `CTOK_VEX`, `CTOK_VEX_DEVICE`, `CTOK_MIN_CRYPTO`, so no custom
compiler flags are needed in VEXcode.

## Host build and test (macOS / Linux)

The host target compiles the exact VEX source set with no curl, OpenSSL,
CommonCrypto, dlopen or pthread linkage:

```sh
make TARGET=vex          # -> ./ctok-vex  (alias: make vex-host)
```

Linkage check (macOS):

```sh
otool -L ctok-vex        # only /usr/lib/libSystem.B.dylib
nm -u ctok-vex | grep -Ei 'curl|ssl|crypto|dlopen|pthread|socket|fork|exec|popen|system'
# no matches
```

Quick functional check with an isolated pool directory:

```sh
export CTOK_VEX_HOME=/tmp/vex-home
./ctok-vex import demo.tok testpass   # decrypts CTK1, writes pool.tok/key/salt
./ctok-vex list                       # shows decrypted accounts
./ctok-vex status
./ctok-vex routes
./ctok-vex models 2                   # fails: no network access on VEX IQ brain
./ctok-vex serve                      # fails: no network access on VEX IQ brain
./ctok-vex refresh                    # local cooldown reset works
./ctok-vex lock
./ctok-vex unlock testpass
```

`CTOK_VEX_PASS` can supply the passphrase non-interactively on the host.
On the device the wrapper supplies it with `ctok_vex_set_passphrase()`.

## Running on the VEX IQ (2nd gen) Brain

1. Install the **VEX Visual Studio Code Extension** (C++ project for
   IQ 2nd gen) or use VEXcode IQ with a C++ text project. Create a blank
   IQ (2nd gen) C++ project.
2. Copy the engine sources into the project `src/` folder:
   - `json.c`, `tok.c`, `crypto_min.c`, `order.c`, `order_json.c`, `pool.c`
   - `vex/vex_platform.c`, `vex/vex_stubs.c`, `vex/vex_main.c`
   - keep the relative layout for `vex/vex_platform.h` (i.e. `src/vex/`)
3. Copy the headers they include into `include/` (or `src/`):
   `json.h`, `tok.h`, `crypto_min.h`, `order.h`, `pool.h`, `guard.h`,
   `claude.h`, `gemini.h`, `acp.h`, `oauth.h`, `chatgpt.h`, `aimode.h`,
   `openai.h`, `prov.h`.
4. Replace the project's `src/main.cpp` with `vex/main.cpp` (if your
   template calls `vexcodeInit()`, uncomment that call in `main()`).
   Edit `kCommands` and `kPassphrase` at the top of `main.cpp`.
5. Build and download to the Brain. Open the Console (VEXcode Monitor
   window, or the VS Code terminal) to read the output.
6. Put files in the **root of a FAT32 microSD card**:
   - `demo.tok` — addon-exported CTK1 file to `import demo.tok pass`
   - `pool.tok` / `pool.salt` / `pool.key` — created by `import`/`unlock`
   - file names are case-sensitive; no subdirectories are used.

Do **not** add `main.c`, `proxy.c`, `httpserver/`, provider files
(`claude.c`, `gemini*.c`, `acp.c`, `oauth.c`, `chatgpt.c`, `openai.c`,
`aimode.c`), `mcp.c`, `toolbridge.c`, `toolkit.c`, `guard.c`, `acct.c`,
`tagged.c` or the prebuilt `.dylib` files — the offline engine replaces
them with `vex_stubs.c` and `vex_main.c`.

## Limits and notes

- The VEX toolchain is not available on the desktop, so the device build
  was verified by compiling the exact C sources in device mode
  (`-DCTOK_VEX -DCTOK_VEX_DEVICE -DCTOK_MIN_CRYPTO`) with `-Wall -Wextra
  -Werror` and syntax-checking `vex/main.cpp` against a stubbed `vex.h`.
  It was not run on physical Brain hardware.
- Passphrase entry on the Brain is via the wrapper constant or a command
  argument (`run_line("unlock mypass")`); there is no on-Brain keyboard input
  path in this port.
- `ctok_vex_set_time_ms()` is optional. With 0 (default) the engine treats
  the clock as unknown and skips cooldown countdowns in `list`.
- Pools created on a desktop are key-bound to that machine; use the addon
  `.tok` export with `import` on the Brain instead (or a legacy unbound
  `pool.tok`, which `unlock` still accepts as a fallback).
- PBKDF2 (250k iterations) is the slow part on the Brain: expect the
  decrypt step to take noticeably longer than on a desktop.
