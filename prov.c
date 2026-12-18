// prov.c - provider dylib loader + forwarding shims.
// Each translator is a separate dylib (libs/libctok_prov_<name>.<ext>)
// exporting the same symbols its .c file always did. This file resolves
// them with dlsym and re-exports same-named wrappers so proxy.c/pool.c/
// main.c keep calling e.g. gemini_complete() unchanged. Missing dylib or
// missing symbol -> wrapper fails cleanly with the "no translater" error.
#include "claude.h"
#include "gemini.h"
#include "geminiweb.h"
#include "acp.h"
#include "oauth.h"
#include "chatgpt.h"
#include "openai.h"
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
    const char *name;      // dylib suffix: libctok_prov_<name>.<ext>
    const char *types;     // comma-separated account types ("" = name only)
    int loaded;
    void *handle;
    Bind *binds;
    size_t nbinds;
} Prov;

// ---------- resolved symbols ----------
static struct {
    int (*ready)(ClaudeAcct *, char *, size_t);
    char *(*pick)(ClaudeAcct *, const char *, int *);
    int (*complete)(ClaudeAcct *, const char *, int, const char *, JVal *, ClaudeCB *, char *, size_t, long *);
    void (*del_conv)(ClaudeAcct *, const char *);
} S_claude;

static struct {
    int (*refresh)(JVal *, int *, char *, size_t);
    char *(*pick)(const JVal *, const char *, int *, char *, size_t);
    char *(*best_probe)(const JVal *, char *, size_t);
    char *(*best_model)(JVal *, char *, size_t);
    int (*complete)(const JVal *, const char *, int, const char *, const JVal *, const char *, GeminiCB *, char *, size_t, long *, long *, int *);
    void (*key_meta)(const char *, char *, size_t, char *, size_t);
    int (*web_is_web)(const JVal *);
} S_gemini;

static struct {
    int (*refresh)(JVal *, char *, size_t);
    char *(*pick)(const JVal *, const char *, int *);
    int (*complete)(const JVal *, const char *, int, const char *, const JVal *, ClaudeCB *, char *, size_t, long *);
    int (*delegate)(const JVal *, const char *, int, const char *, ClaudeCB *, char *, size_t, long *);
    char *(*resolve_bin)(const JVal *);
} S_acp;

static struct {
    int (*refresh)(JVal *, char *, size_t);
    char *(*pick)(const char *);
    int (*complete)(JVal *, const char *, const char *, JVal *, ClaudeCB *, char *, size_t, long *, long *, int *);
} S_oauth;

static struct {
    int (*ensure_token)(JVal *, char *, size_t);
    int (*refresh)(JVal *, char *, size_t);
    char *(*pick)(const JVal *, const char *, int *);
    int (*complete)(JVal *, const char *, const char *, JVal *, ClaudeCB *, char *, size_t, long *, long *);
} S_chatgpt;

static struct {
    int (*count)(void);
    const OpenProvider *(*at)(int);
    const OpenProvider *(*provider)(const char *);
    char *(*base_url)(const JVal *);
    int (*refresh)(JVal *, char *, size_t);
    char *(*pick)(const JVal *, const char *);
    int (*complete)(const JVal *, const char *, const char *, JVal *, ClaudeCB *, char *, size_t, long *, long *, int *);
} S_openai;

static struct {
    int (*refresh)(JVal *, char *, size_t);
    char *(*pick)(const JVal *, const char *, int *);
    int (*complete)(JVal *, const char *, const char *, JVal *, ClaudeCB *, char *, size_t, long *, long *);
} S_aimode;

static Bind binds_claude[] = {
    {"acct_ready_upstream", (void **)&S_claude.ready},
    {"acct_pick_model", (void **)&S_claude.pick},
    {"acct_complete", (void **)&S_claude.complete},
    {"acct_delete_conv", (void **)&S_claude.del_conv},
};
static Bind binds_gemini[] = {
    {"gemini_refresh_models", (void **)&S_gemini.refresh},
    {"gemini_pick_model", (void **)&S_gemini.pick},
    {"gemini_best_probe", (void **)&S_gemini.best_probe},
    {"gemini_best_model", (void **)&S_gemini.best_model},
    {"gemini_complete", (void **)&S_gemini.complete},
    {"gemini_key_meta", (void **)&S_gemini.key_meta},
    {"geminiweb_is_web", (void **)&S_gemini.web_is_web},
};
static Bind binds_acp[] = {
    {"acp_refresh_models", (void **)&S_acp.refresh},
    {"acp_pick_model", (void **)&S_acp.pick},
    {"acp_complete", (void **)&S_acp.complete},
    {"acp_delegate", (void **)&S_acp.delegate},
    {"acp_resolve_bin", (void **)&S_acp.resolve_bin},
};
static Bind binds_oauth[] = {
    {"oauth_refresh_models", (void **)&S_oauth.refresh},
    {"oauth_pick_model", (void **)&S_oauth.pick},
    {"oauth_complete", (void **)&S_oauth.complete},
};
static Bind binds_chatgpt[] = {
    {"chatgpt_ensure_token", (void **)&S_chatgpt.ensure_token},
    {"chatgpt_refresh_models", (void **)&S_chatgpt.refresh},
    {"chatgpt_pick_model", (void **)&S_chatgpt.pick},
    {"chatgpt_complete", (void **)&S_chatgpt.complete},
};
static Bind binds_openai[] = {
    {"openai_provider_count", (void **)&S_openai.count},
    {"openai_provider_at", (void **)&S_openai.at},
    {"openai_provider", (void **)&S_openai.provider},
    {"openai_base_url", (void **)&S_openai.base_url},
    {"openai_refresh_models", (void **)&S_openai.refresh},
    {"openai_pick_model", (void **)&S_openai.pick},
    {"openai_complete", (void **)&S_openai.complete},
};
static Bind binds_aimode[] = {
    {"aimode_refresh_models", (void **)&S_aimode.refresh},
    {"aimode_pick_model", (void **)&S_aimode.pick},
    {"aimode_complete", (void **)&S_aimode.complete},
};

static Prov g_provs[] = {
    {"claude", "claude", 0, NULL, binds_claude, sizeof binds_claude / sizeof binds_claude[0]},
    {"gemini", "gemini", 0, NULL, binds_gemini, sizeof binds_gemini / sizeof binds_gemini[0]},
    {"acp", "agy,devin", 0, NULL, binds_acp, sizeof binds_acp / sizeof binds_acp[0]},
    {"oauth", "oauth", 0, NULL, binds_oauth, sizeof binds_oauth / sizeof binds_oauth[0]},
    {"chatgpt", "chatgpt", 0, NULL, binds_chatgpt, sizeof binds_chatgpt / sizeof binds_chatgpt[0]},
    {"openai", "openai", 0, NULL, binds_openai, sizeof binds_openai / sizeof binds_openai[0]},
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
    if (!type || !*type || !strcmp(type, "claude")) return &g_provs[0];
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

// ---------- forwarding shims (same signatures as the provider headers) ----------
int acct_ready_upstream(ClaudeAcct *a, char *err, size_t errlen) {
    prov_ensure();
    if (!S_claude.ready) { snprintf(err, errlen, "%s", PROV_ERR); return -1; }
    return S_claude.ready(a, err, errlen);
}
char *acct_pick_model(ClaudeAcct *a, const char *clientModel, int *think) {
    prov_ensure();
    return S_claude.pick ? S_claude.pick(a, clientModel, think) : NULL;
}
int acct_complete(ClaudeAcct *a, const char *model, int think, const char *promptText,
                  JVal *opts, ClaudeCB *cb, char *err, size_t errlen, long *http_status) {
    prov_ensure();
    if (!S_claude.complete) { snprintf(err, errlen, "%s", PROV_ERR); return -1; }
    return S_claude.complete(a, model, think, promptText, opts, cb, err, errlen, http_status);
}
void acct_delete_conv(ClaudeAcct *a, const char *convId) {
    prov_ensure();
    if (S_claude.del_conv) S_claude.del_conv(a, convId);
}

int gemini_refresh_models(JVal *acctJson, int *invalid_key, char *err, size_t errlen) {
    prov_ensure();
    if (!S_gemini.refresh) { snprintf(err, errlen, "%s", PROV_ERR); return -1; }
    return S_gemini.refresh(acctJson, invalid_key, err, errlen);
}
char *gemini_pick_model(const JVal *acctJson, const char *clientModel, int *wantThink,
                        char *thinkLevel, size_t tlCap) {
    prov_ensure();
    return S_gemini.pick ? S_gemini.pick(acctJson, clientModel, wantThink, thinkLevel, tlCap) : NULL;
}
char *gemini_best_probe(const JVal *acctJson, char *err, size_t errlen) {
    prov_ensure();
    if (!S_gemini.best_probe) { snprintf(err, errlen, "%s", PROV_ERR); return NULL; }
    return S_gemini.best_probe(acctJson, err, errlen);
}
char *gemini_best_model(JVal *acctJson, char *err, size_t errlen) {
    prov_ensure();
    if (!S_gemini.best_model) { snprintf(err, errlen, "%s", PROV_ERR); return NULL; }
    return S_gemini.best_model(acctJson, err, errlen);
}
int gemini_complete(const JVal *acctJson, const char *model, int wantThink, const char *thinkLevel,
                    const JVal *anthReq, const char *promptText, GeminiCB *cb, char *err, size_t errlen,
                    long *http_status, long *retryAfterMs, int *invalid_key) {
    prov_ensure();
    if (!S_gemini.complete) { snprintf(err, errlen, "%s", PROV_ERR); return -1; }
    return S_gemini.complete(acctJson, model, wantThink, thinkLevel, anthReq, promptText, cb,
                             err, errlen, http_status, retryAfterMs, invalid_key);
}
void gemini_key_meta(const char *apiKey, char *idOut, size_t idCap, char *labelOut, size_t lblCap) {
    prov_ensure();
    if (S_gemini.key_meta) { S_gemini.key_meta(apiKey, idOut, idCap, labelOut, lblCap); return; }
    unsigned long h = 1469598103934665603UL;
    for (const unsigned char *s = (const unsigned char *)(apiKey ? apiKey : ""); *s; s++) {
        h ^= *s; h *= 1099511628211UL;
    }
    snprintf(idOut, idCap, "gemini-%08lx", h & 0xffffffffUL);
    snprintf(labelOut, lblCap, "gemini:unavailable");
}
int geminiweb_is_web(const JVal *acctJson) {
    prov_ensure();
    return S_gemini.web_is_web ? S_gemini.web_is_web(acctJson) : 0;
}

int acp_refresh_models(JVal *acctJson, char *err, size_t errlen) {
    prov_ensure();
    if (!S_acp.refresh) { snprintf(err, errlen, "%s", PROV_ERR); return -1; }
    return S_acp.refresh(acctJson, err, errlen);
}
char *acp_pick_model(const JVal *acctJson, const char *clientModel, int *thinkOut) {
    prov_ensure();
    return S_acp.pick ? S_acp.pick(acctJson, clientModel, thinkOut) : NULL;
}
int acp_complete(const JVal *acctJson, const char *model, int think, const char *promptText,
                 const JVal *tools, ClaudeCB *cb, char *err, size_t errlen, long *retryAfterMs) {
    prov_ensure();
    if (!S_acp.complete) { snprintf(err, errlen, "%s", PROV_ERR); return -1; }
    return S_acp.complete(acctJson, model, think, promptText, tools, cb, err, errlen, retryAfterMs);
}
int acp_delegate(const JVal *acctJson, const char *model, int think, const char *promptText,
                 ClaudeCB *cb, char *err, size_t errlen, long *retryAfterMs) {
    prov_ensure();
    if (!S_acp.delegate) { snprintf(err, errlen, "%s", PROV_ERR); return -1; }
    return S_acp.delegate(acctJson, model, think, promptText, cb, err, errlen, retryAfterMs);
}
char *acp_resolve_bin(const JVal *acctJson) {
    prov_ensure();
    return S_acp.resolve_bin ? S_acp.resolve_bin(acctJson) : NULL;
}

int oauth_refresh_models(JVal *acctJson, char *err, size_t errlen) {
    prov_ensure();
    if (!S_oauth.refresh) { snprintf(err, errlen, "%s", PROV_ERR); return -1; }
    return S_oauth.refresh(acctJson, err, errlen);
}
char *oauth_pick_model(const char *clientModel) {
    prov_ensure();
    return S_oauth.pick ? S_oauth.pick(clientModel) : NULL;
}
int oauth_complete(JVal *acctJson, const char *model, const char *promptText,
                   JVal *opts, ClaudeCB *cb, char *err, size_t errlen,
                   long *http_status, long *retryAfterMs, int *invalid_key) {
    prov_ensure();
    if (!S_oauth.complete) { snprintf(err, errlen, "%s", PROV_ERR); return -1; }
    return S_oauth.complete(acctJson, model, promptText, opts, cb, err, errlen,
                            http_status, retryAfterMs, invalid_key);
}

int chatgpt_ensure_token(JVal *acctJson, char *err, size_t errlen) {
    prov_ensure();
    if (!S_chatgpt.ensure_token) { snprintf(err, errlen, "%s", PROV_ERR); return -1; }
    return S_chatgpt.ensure_token(acctJson, err, errlen);
}
int chatgpt_refresh_models(JVal *acctJson, char *err, size_t errlen) {
    prov_ensure();
    if (!S_chatgpt.refresh) { snprintf(err, errlen, "%s", PROV_ERR); return -1; }
    return S_chatgpt.refresh(acctJson, err, errlen);
}
char *chatgpt_pick_model(const JVal *acctJson, const char *clientModel, int *thinkOut) {
    prov_ensure();
    return S_chatgpt.pick ? S_chatgpt.pick(acctJson, clientModel, thinkOut) : NULL;
}
int chatgpt_complete(JVal *acctJson, const char *model, const char *promptText,
                     JVal *opts, ClaudeCB *cb, char *err, size_t errlen,
                     long *http_status, long *retryAfterMs) {
    prov_ensure();
    if (!S_chatgpt.complete) { snprintf(err, errlen, "%s", PROV_ERR); return -1; }
    return S_chatgpt.complete(acctJson, model, promptText, opts, cb, err, errlen,
                              http_status, retryAfterMs);
}

int openai_provider_count(void) { prov_ensure(); return S_openai.count ? S_openai.count() : 0; }
const OpenProvider *openai_provider_at(int i) {
    prov_ensure();
    return S_openai.at ? S_openai.at(i) : NULL;
}
const OpenProvider *openai_provider(const char *id) {
    prov_ensure();
    return S_openai.provider ? S_openai.provider(id) : NULL;
}
char *openai_base_url(const JVal *acctJson) {
    prov_ensure();
    return S_openai.base_url ? S_openai.base_url(acctJson) : NULL;
}
int openai_refresh_models(JVal *acctJson, char *err, size_t errlen) {
    prov_ensure();
    if (!S_openai.refresh) { snprintf(err, errlen, "%s", PROV_ERR); return -1; }
    return S_openai.refresh(acctJson, err, errlen);
}
char *openai_pick_model(const JVal *acctJson, const char *clientModel) {
    prov_ensure();
    return S_openai.pick ? S_openai.pick(acctJson, clientModel) : NULL;
}
int openai_complete(const JVal *acctJson, const char *model, const char *promptText,
                    JVal *opts, ClaudeCB *cb, char *err, size_t errlen,
                    long *http_status, long *retryAfterMs, int *invalid_key) {
    prov_ensure();
    if (!S_openai.complete) { snprintf(err, errlen, "%s", PROV_ERR); return -1; }
    return S_openai.complete(acctJson, model, promptText, opts, cb, err, errlen,
                             http_status, retryAfterMs, invalid_key);
}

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
