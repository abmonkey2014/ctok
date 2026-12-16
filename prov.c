// prov.c - provider dylib loader + forwarding shims.
// aimode-only build: the single translator lives in
// libs/libctok_prov_aimode.<ext>, dlopen'd at runtime. Missing dylib or
// missing symbol -> wrapper fails cleanly, never crashes.
#include "claude.h"
#include "aimode.h"
#include "prov.h"
#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

#define PROV_ERR "no translater found can't be used"

typedef struct { const char *sym; void **slot; } Bind;

typedef struct {
    const char *name;
    const char *types;
    int loaded;
    void *handle;
    Bind *binds;
    size_t nbinds;
} Prov;

// ---------- resolved symbols ----------
static struct {
    int (*refresh)(JVal *, char *, size_t);
    char *(*pick)(const JVal *, const char *, int *);
    int (*complete)(JVal *, const char *, const char *, JVal *, ClaudeCB *, char *, size_t, long *, long *);
} S_aimode;

static Bind binds_aimode[] = {
    {"aimode_refresh_models", (void **)&S_aimode.refresh},
    {"aimode_pick_model", (void **)&S_aimode.pick},
    {"aimode_complete", (void **)&S_aimode.complete},
};

static Prov g_provs[] = {
    {"aimode", "aimode", 0, NULL, binds_aimode, sizeof binds_aimode / sizeof binds_aimode[0]},
};
#define NPROVS (sizeof g_provs / sizeof g_provs[0])

// ---------- loader ----------
static void exe_dir(char *out, size_t cap) {
    char p[4096];
#ifdef __APPLE__
    uint32_t n = sizeof p;
    if (_NSGetExecutablePath(p, &n) != 0) { out[0] = 0; return; }
#else
    ssize_t n = readlink("/proc/self/exe", p, sizeof p - 1);
    if (n <= 0) { out[0] = 0; return; }
    p[n] = 0;
#endif
    char *s = strrchr(p, '/');
    if (s) *s = 0; else p[0] = 0;
    snprintf(out, cap, "%s", p);
}

static int file_exists(const char *p) { return access(p, R_OK) == 0; }

static void prov_load_all(void) {
    char dir[4096], path[4400];
    exe_dir(dir, sizeof dir);
    const char *envdir = getenv("CTOK_PROV_DIR");
#ifdef __APPLE__
    const char *ext = "dylib";
#else
    const char *ext = "so";
#endif
    for (size_t i = 0; i < NPROVS; i++) {
        Prov *p = &g_provs[i];
        const char *cands[6];
        char c_env[4400], c_libs[4400], c_flat[4400], c_rel[4400], c_dot[4400];
        int nc = 0;
        if (envdir && *envdir) {
            snprintf(c_env, sizeof c_env, "%s/libctok_prov_%s.%s", envdir, p->name, ext);
            cands[nc++] = c_env;
        }
        if (dir[0]) {
            snprintf(c_libs, sizeof c_libs, "%s/libs/libctok_prov_%s.%s", dir, p->name, ext);
            cands[nc++] = c_libs;
            snprintf(c_flat, sizeof c_flat, "%s/libctok_prov_%s.%s", dir, p->name, ext);
            cands[nc++] = c_flat;
        }
        snprintf(c_rel, sizeof c_rel, "libs/libctok_prov_%s.%s", p->name, ext);
        cands[nc++] = c_rel;
        snprintf(c_dot, sizeof c_dot, "libctok_prov_%s.%s", p->name, ext);
        cands[nc++] = c_dot;
        for (int c = 0; c < nc; c++) {
            if (!file_exists(cands[c])) continue;
            snprintf(path, sizeof path, "%s", cands[c]);
            void *h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
            if (!h) {
                fprintf(stderr, "[ctok] provider %s: dlopen failed: %s\n", p->name, dlerror());
                break;
            }
            int ok = 1;
            for (size_t b = 0; b < p->nbinds; b++) {
                void *sym = dlsym(h, p->binds[b].sym);
                if (!sym) {
                    fprintf(stderr, "[ctok] provider %s: missing symbol %s\n", p->name, p->binds[b].sym);
                    ok = 0;
                    break;
                }
                *p->binds[b].slot = sym;
            }
            if (ok) {
                p->handle = h;
                p->loaded = 1;
            } else {
                dlclose(h);
            }
            break;
        }
        if (!p->loaded)
            fprintf(stderr, "[ctok] provider %s: %s (translator dylib not loaded)\n",
                    p->name, PROV_ERR);
    }
}

static void prov_ensure(void) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, prov_load_all);
}

static Prov *prov_for_type(const char *type) {
    prov_ensure();
    if (!type || !*type) return NULL;
    for (size_t i = 0; i < NPROVS; i++) {
        const char *tok = g_provs[i].types;
        while (tok && *tok) {
            const char *comma = strchr(tok, ',');
            size_t l = comma ? (size_t)(comma - tok) : strlen(tok);
            if (strlen(type) == l && !strncmp(type, tok, l)) return &g_provs[i];
            if (!comma) break;
            tok = comma + 1;
        }
    }
    return NULL;
}

int ctok_prov_available(const char *type) {
    Prov *p = prov_for_type(type);
    return p && p->loaded;
}

// ---------- forwarding shims ----------
int aimode_refresh_models(JVal *acctJson, char *err, size_t errlen) {
    prov_ensure();
    if (!S_aimode.refresh) { snprintf(err, errlen, "%s", PROV_ERR); return -1; }
    return S_aimode.refresh(acctJson, err, errlen);
}
char *aimode_pick_model(const JVal *acctJson, const char *clientModel, int *thinkOut) {
    prov_ensure();
    return S_aimode.pick ? S_aimode.pick(acctJson, clientModel, thinkOut) : NULL;
}
int aimode_complete(JVal *acctJson, const char *model, const char *promptText,
                    JVal *opts, ClaudeCB *cb, char *err, size_t errlen,
                    long *http_status, long *retryAfterMs) {
    prov_ensure();
    if (!S_aimode.complete) { snprintf(err, errlen, "%s", PROV_ERR); return -1; }
    return S_aimode.complete(acctJson, model, promptText, opts, cb, err, errlen,
                             http_status, retryAfterMs);
}
