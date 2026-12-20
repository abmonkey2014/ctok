// vex_platform — tiny platform shim for the offline VEX IQ build.
// Host build (make TARGET=vex): stdio + /dev/urandom; no threads, no
// sockets, no dlopen, no curl/OpenSSL.
// Device build (-DCTOK_VEX_DEVICE): bare VEXos user program (no /dev, no
// tty, no POSIX clock; the C++ wrapper feeds time/passphrase in).
#ifndef CTOK_VEX_PLATFORM_H
#define CTOK_VEX_PLATFORM_H

#if !defined(CTOK_VEX) && (defined(__arm__) || defined(__thumb__)) && \
    !defined(__linux__) && !defined(__APPLE__) && !defined(_WIN32)
#define CTOK_VEX 1
#define CTOK_VEX_DEVICE 1
#define CTOK_MIN_CRYPTO 1
#endif

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// Pool directory. Host: $CTOK_VEX_HOME, else $HOME/.claude-pool.
// Device: "" = SD card root (flat files pool.tok / pool.salt / pool.key).
const char *ctok_vex_pool_home(void);
void ctok_vex_set_home(const char *dir);

// Passphrase: wrapper-set > $CTOK_VEX_PASS (host) > stdin prompt (host).
void ctok_vex_set_passphrase(const char *pass);
char *ctok_vex_prompt_pass(const char *prompt);

// Random bytes: /dev/urandom on host, xorshift fallback on device.
void ctok_vex_random(void *buf, size_t len);

// Milliseconds since epoch. Device returns the value set by
// ctok_vex_set_time_ms (default 0 = unknown clock).
long ctok_vex_now_ms(void);
void ctok_vex_set_time_ms(long ms);

// File helpers (stdio only) so the core avoids POSIX path calls.
int ctok_vex_file_exists(const char *path);
int ctok_vex_write_file(const char *path, const void *data, size_t len);
int ctok_vex_rename(const char *from, const char *to);
int ctok_vex_remove(const char *path);

// Stable per-device id used to bind pool keys (guard_machine_id stub).
int guard_machine_id(char *out, size_t cap);

// Always 0 on this build: the VEX port has no network stack.
int ctok_vex_net_available(void);

#ifdef __cplusplus
}
#endif

#endif
