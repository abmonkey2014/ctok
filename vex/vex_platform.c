// vex_platform — offline platform shim for the VEX IQ build.
#include "vex_platform.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#ifndef CTOK_VEX_DEVICE
#include <time.h>
#endif

static char g_home[256];
static int g_home_set;

void ctok_vex_set_home(const char *dir) {
    if (!dir) { g_home[0] = 0; g_home_set = 0; return; }
    snprintf(g_home, sizeof g_home, "%s", dir);
    g_home_set = 1;
}

const char *ctok_vex_pool_home(void) {
    if (g_home_set) return g_home;
#ifdef CTOK_VEX_DEVICE
    // SD card FAT32 root: flat files (pool.tok / pool.salt / pool.key)
    g_home[0] = 0;
#else
    const char *v = getenv("CTOK_VEX_HOME");
    if (v && *v) {
        snprintf(g_home, sizeof g_home, "%s", v);
    } else {
        const char *h = getenv("HOME");
        if (h && *h) snprintf(g_home, sizeof g_home, "%s/%s", h, ".claude-pool");
        else snprintf(g_home, sizeof g_home, ".claude-pool");
    }
#endif
    g_home_set = 1;
    return g_home;
}

static char g_pass[128];
static int g_pass_set;

void ctok_vex_set_passphrase(const char *pass) {
    if (!pass) { g_pass[0] = 0; g_pass_set = 0; return; }
    snprintf(g_pass, sizeof g_pass, "%s", pass);
    g_pass_set = 1;
}

char *ctok_vex_prompt_pass(const char *prompt) {
    if (g_pass_set && g_pass[0]) return strdup(g_pass);
#ifdef CTOK_VEX_DEVICE
    (void)prompt;
    printf("no passphrase set (call ctok_vex_set_passphrase first)\n");
    return NULL;
#else
    const char *env = getenv("CTOK_VEX_PASS");
    if (env && *env) return strdup(env);
    printf("%s", prompt ? prompt : "Passphrase: ");
    fflush(stdout);
    char buf[256];
    if (!fgets(buf, sizeof buf, stdin)) { printf("\n"); return NULL; }
    buf[strcspn(buf, "\r\n")] = 0;
    if (!buf[0]) return NULL;
    return strdup(buf);
#endif
}

static uint64_t g_rng = 0x9e3779b97f4a7c15ULL;
static int g_rng_seeded;

static uint64_t rng_next(void) {
    uint64_t x = g_rng;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    g_rng = x;
    return x * 0x2545F4914F6CDD1DULL;
}

void ctok_vex_random(void *buf, size_t len) {
    if (!g_rng_seeded) {
#ifndef CTOK_VEX_DEVICE
        FILE *f = fopen("/dev/urandom", "rb");
        if (f) {
            uint64_t s = 0;
            if (fread(&s, 1, sizeof s, f) == sizeof s && s) g_rng = s;
            fclose(f);
        }
#endif
        g_rng ^= (uint64_t)(uintptr_t)&g_rng;
        g_rng ^= ((uint64_t)ctok_vex_now_ms() << 17) ^ 0x9e3779b97f4a7c15ULL;
        if (!g_rng) g_rng = 0x9e3779b97f4a7c15ULL;
        g_rng_seeded = 1;
    }
    unsigned char *p = (unsigned char *)buf;
    for (size_t i = 0; i < len; i++) p[i] = (unsigned char)(rng_next() >> 24);
}

static long g_time_ms;

void ctok_vex_set_time_ms(long ms) { g_time_ms = ms; }

long ctok_vex_now_ms(void) {
#ifdef CTOK_VEX_DEVICE
    return g_time_ms;
#else
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) == 0)
        return (long)ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
    return g_time_ms;
#endif
}

int ctok_vex_file_exists(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    fclose(f);
    return 1;
}

int ctok_vex_write_file(const char *path, const void *data, size_t len) {
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    int ok = fwrite(data, 1, len, f) == len;
    if (fclose(f) != 0) ok = 0;
    return ok ? 0 : -1;
}

int ctok_vex_rename(const char *from, const char *to) {
    return rename(from, to) == 0 ? 0 : -1;
}

int ctok_vex_remove(const char *path) {
    return remove(path) == 0 ? 0 : -1;
}

int guard_machine_id(char *out, size_t cap) {
    if (!out || cap == 0) return -1;
#ifdef CTOK_VEX_DEVICE
    snprintf(out, cap, "vex-iq-v2-brain");
#else
    const char *v = getenv("CTOK_VEX_MACHINE_ID");
    snprintf(out, cap, "%s", (v && *v) ? v : "vex-iq-v2-host");
#endif
    return 0;
}
