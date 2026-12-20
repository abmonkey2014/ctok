#include "pool.h"
#include "guard.h"
#include "tok.h"
#include "gemini.h"
#include "acp.h"
#include "oauth.h"
#include "chatgpt.h"
#include "openai.h"
#include "aimode.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#ifdef CTOK_VEX
#include "vex/vex_platform.h"
#ifndef CTOK_VEX_DEVICE
#include <sys/stat.h>
#endif
#else
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include <termios.h>
#include <pthread.h>
#endif

#ifdef CTOK_VEX
static char g_home[256];
#else
static char g_home[1200];
#endif

static void home_init(void) {
#ifdef CTOK_VEX
    snprintf(g_home, sizeof g_home, "%s", ctok_vex_pool_home());
#ifndef CTOK_VEX_DEVICE
    if (g_home[0]) {
        ensure_dir(g_home);
        mkdir(g_home, 0755);
    }
#endif
#else
    const char *h = getenv("HOME");
    if (!h) h = "/tmp";
    snprintf(g_home, sizeof g_home, "%s/%s", h, POOL_DIR_NAME);
    ensure_dir(g_home);          // parents
    mkdir(g_home, 0755);         // the dir itself
#endif
}

const char *pool_home(void) {
#ifdef CTOK_VEX
    static int once;
    if (!once) { home_init(); once = 1; }
    return g_home;
#else
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, home_init);
    return g_home;
#endif
}

char *pool_file(const char *name) {
#ifdef CTOK_VEX
    if (!pool_home()[0]) {
        char *p = malloc(strlen(name) + 1);
        if (p) strcpy(p, name);
        return p;
    }
#endif
    char *p = malloc(strlen(pool_home()) + strlen(name) + 2);
    sprintf(p, "%s/%s", pool_home(), name);
    return p;
}

static void b64enc(const unsigned char *in, size_t n, char *out) {
    static const char *t = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t o = 0;
    for (size_t i = 0; i < n; i += 3) {
        unsigned v = in[i] << 16 | (i + 1 < n ? in[i+1] << 8 : 0) | (i + 2 < n ? in[i+2] : 0);
        out[o++] = t[(v >> 18) & 63]; out[o++] = t[(v >> 12) & 63];
        out[o++] = i + 1 < n ? t[(v >> 6) & 63] : '=';
        out[o++] = i + 2 < n ? t[v & 63] : '=';
    }
    out[o] = 0;
}
static int b64dec(const char *in, unsigned char *out, size_t outcap) {
    // minimal decoder for our own alphabet output
    int tbl[256]; for (int i = 0; i < 256; i++) tbl[i] = -1;
    const char *t = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    for (int i = 0; i < 64; i++) tbl[(unsigned char)t[i]] = i;
    size_t n = 0, acc = 0; int bits = 0;
    for (const char *p = in; *p && *p != '='; p++) {
        int v = tbl[(unsigned char)*p]; if (v < 0) continue;
        acc = (acc << 6) | v; bits += 6;
        if (bits >= 8) { bits -= 8; if (n < outcap) out[n++] = (unsigned char)(acc >> bits); }
    }
    return (int)n;
}

// atomic write (temp + rename) with mode bits; avoids torn files on crash
static int write_atomic(const char *path, const void *data, size_t len, int mode) {
#ifdef CTOK_VEX
    (void)mode;
    return ctok_vex_write_file(path, data, len);
#else
    size_t plen = strlen(path);
    char *tmp = malloc(plen + 32);
    if (!tmp) return -1;
    sprintf(tmp, "%s.tmp.%ld", path, (long)getpid());
    FILE *f = fopen(tmp, "wb");
    int ok = 0;
    if (f) {
        ok = fwrite(data, 1, len, f) == len;
        if (fclose(f) != 0) ok = 0;
        if (ok) chmod(tmp, (mode_t)mode);
        if (ok && rename(tmp, path) != 0) ok = 0;
    }
    if (!ok) unlink(tmp);
    free(tmp);
    return ok ? 0 : -1;
#endif
}

int pool_ensure_salt(unsigned char salt[16]) {
    char *sp = pool_file(POOL_SALT);
    size_t n = 0;
    unsigned char *b = slurp(sp, &n);
    if (b && n >= 16) { memcpy(salt, b, 16); free(b); free(sp); return 0; }
    free(b);
#ifdef CTOK_VEX
    ctok_vex_random(salt, 16);
#else
    arc4random_buf(salt, 16);
#endif
    write_atomic(sp, salt, 16, 0600);
    free(sp);
    return 0;
}

char *prompt_pass(const char *prompt) {
#ifdef CTOK_VEX
    return ctok_vex_prompt_pass(prompt);
#else
    fprintf(stderr, "%s", prompt);
    fflush(stderr);
    struct termios old, nw;
    int has_tty = isatty(STDIN_FILENO);
    if (has_tty) { tcgetattr(STDIN_FILENO, &old); nw = old; nw.c_lflag &= ~(ECHO | ECHONL); tcsetattr(STDIN_FILENO, TCSAFLUSH, &nw); }
    char buf[512];
    if (!fgets(buf, sizeof buf, stdin)) { if (has_tty) tcsetattr(STDIN_FILENO, TCSAFLUSH, &old); fprintf(stderr, "\n"); return NULL; }
    if (has_tty) tcsetattr(STDIN_FILENO, TCSAFLUSH, &old);
    fprintf(stderr, "\n");
    buf[strcspn(buf, "\r\n")] = 0;
    if (!buf[0]) return NULL;
    return strdup(buf);
#endif
}

void pool_derive(const char *pass, const unsigned char *salt, unsigned char dk[64]) {
    tok_derive(pass, salt, 16, dk);
}

// fold the machine id into the derived key so pool.tok only decrypts on
// the machine that created it (machine-id isn't secret — it just binds)
static void machine_fold(unsigned char dk[64]) {
    char mid[128] = {0};
    guard_machine_id(mid, sizeof mid - 1);
    uint64_t s = 1469598103934665603ULL;
    for (const unsigned char *p = (const unsigned char *)mid; *p; p++) {
        s ^= *p; s *= 1099511628211ULL;
    }
    for (int i = 0; i < 64; i += 8) {
        s += 0x9E3779B97F4A7C15ULL;
        uint64_t z = s;
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
        z ^= z >> 31;
        for (int j = 0; j < 8 && i + j < 64; j++) dk[i + j] ^= (unsigned char)(z >> (8 * j));
    }
}

void pool_derive_bound(const char *pass, const unsigned char *salt, unsigned char dk[64]) {
    pool_derive(pass, salt, dk);
    machine_fold(dk);
}

// ---------- canonical pool payload ----------
static long now_ms(void) {
#ifdef CTOK_VEX
    return ctok_vex_now_ms();
#else
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts); return ts.tv_sec * 1000L + ts.tv_nsec / 1000000;
#endif
}

JVal *pool_accounts(JVal *pool) {
    JVal *a = jget_mut(pool, "accounts");
    if (!a || a->t != J_ARR) { a = jarr_new(); jobj_set(pool, "accounts", a); }
    return a;
}
JVal *acct_by_id(JVal *pool, const char *id) {
    JVal *accs = pool_accounts(pool);
    for (size_t i = 0; i < accs->len; i++) {
        const char *aid = jstr(jget(accs->items[i], "id"));
        if (aid && !strcmp(aid, id)) return accs->items[i];
    }
    return NULL;
}
const char *acctj_type(const JVal *acct) {
    const char *t = jstr(jget(acct, "type"));
    return (t && *t) ? t : "claude";
}
const char *acctj_session_key(JVal *acct) { return jstr(jget(acct, "sessionKey")); }
long acctj_cd(JVal *acct) { return jnum(jget(acct, "cd"), 0); }
int acctj_ready(JVal *acct) { return acctj_cd(acct) <= now_ms(); }
void acctj_set_cd(JVal *acct, long ms) { jobj_set(acct, "cd", jnum_new((double)ms)); }
void pool_touch(JVal *pool) { jobj_set(pool, "updated", jnum_new((double)now_ms())); }

// ---------- import addon .tok ----------
static const char *find_session_key(const JVal *cookies) {
    if (!cookies || cookies->t != J_ARR) return NULL;
    for (size_t i = 0; i < cookies->len; i++) {
        JVal *c = cookies->items[i];
        const char *nm = jstr(jget(c, "name"));
        if (nm && !strcmp(nm, "sessionKey")) return jstr(jget(c, "value"));
    }
    return NULL;
}

int pool_import(const char *tokpath, const char *pass, char *err, size_t errlen) {
    JVal *src = tok_read(tokpath, pass, err, errlen);
    if (!src) return -1;
    if (jnum(jget(src, "v"), 0) != 1) { snprintf(err, errlen, "unsupported .tok version"); jfree(src); return -1; }
    const JVal *accounts = jget(src, "accounts");
    const JVal *sessions = jget(src, "sessions");
    if (!accounts || accounts->t != J_ARR) { snprintf(err, errlen, "no accounts in .tok"); jfree(src); return -1; }

    // load or create pool
    unsigned char salt[16];
    pool_ensure_salt(salt);
    unsigned char dk[64], dkU[64];
    pool_derive_bound(pass, salt, dk);   // writes + key cache are machine-bound
    pool_derive(pass, salt, dkU);        // legacy unbound fallback for old files

    char *pp = pool_file(POOL_TOK);
    JVal *pool = tok_read_dk(pp, dk, err, errlen);   // may not exist yet
    if (!pool) {
        char err2[256];
        pool = tok_read_dk(pp, dkU, err2, sizeof err2);  // pre-binding pool.tok
        if (!pool) snprintf(err, errlen, "%s", err2);
    }
    if (!pool) {
#ifdef CTOK_VEX
        if (ctok_vex_file_exists(pp)) {
            char *bak = malloc(strlen(pp) + 64);
            sprintf(bak, "%s.corrupt-%ld", pp, ctok_vex_now_ms());
            if (ctok_vex_rename(pp, bak) == 0)
                fprintf(stderr, "warning: existing pool.tok unreadable (%s); backed up to %s\n", err, bak);
            else
                fprintf(stderr, "warning: existing pool.tok unreadable (%s); backup failed\n", err);
            free(bak);
        }
#else
        struct stat st;
        if (stat(pp, &st) == 0) {
            // existing pool.tok exists but won't decrypt — back it up
            // instead of silently discarding its accounts
            char *bak = malloc(strlen(pp) + 64);
            sprintf(bak, "%s.corrupt-%ld", pp, (long)time(NULL));
            if (rename(pp, bak) == 0)
                fprintf(stderr, "warning: existing pool.tok unreadable (%s); backed up to %s\n", err, bak);
            else
                fprintf(stderr, "warning: existing pool.tok unreadable (%s); backup failed\n", err);
            free(bak);
        }
#endif
        pool = jobj_new();
    }
    if (pool->t != J_OBJ) {
        // decrypts but isn't a pool object — back up and start fresh
        char *bak = malloc(strlen(pp) + 64);
#ifdef CTOK_VEX
        sprintf(bak, "%s.corrupt-%ld", pp, ctok_vex_now_ms());
        int moved = ctok_vex_rename(pp, bak) == 0;
#else
        sprintf(bak, "%s.corrupt-%ld", pp, (long)time(NULL));
        int moved = rename(pp, bak) == 0;
#endif
        if (moved)
            fprintf(stderr, "warning: existing pool.tok has unexpected payload; backed up to %s\n", bak);
        else
            fprintf(stderr, "warning: existing pool.tok has unexpected payload; backup failed\n");
        free(bak);
        jfree(pool);
        pool = jobj_new();
    }
    free(pp);
    pool_accounts(pool);   // ensure array
    JVal *dst = jget_mut(pool, "accounts");

    int added = 0, updated = 0;
    for (size_t i = 0; i < accounts->len; i++) {
        JVal *a = accounts->items[i];
        const char *id = jstr(jget(a, "id"));
        if (!id) continue;
        // provider type: absent => claude (legacy exports)
        const char *tp = jstr(jget(a, "type"));
        int isClaude = !tp || !*tp || !strcmp(tp, "claude");
        const JVal *sess = sessions ? jget(sessions, id) : NULL;
        const JVal *cookies = sess ? jget(sess, "cookies") : NULL;
        const char *sk = find_session_key(cookies);
        // credential check per provider
        int hasCred;
        if (isClaude) hasCred = sk != NULL;
        else if (!strcmp(tp, "gemini")) {
            const char *ak = jstr(jget(a, "apiKey"));
            const JVal *gck = jget(sessions ? jget(sessions, id) : NULL, "cookies");
            hasCred = (ak && *ak) || (gck && gck->t == J_ARR && gck->len > 0);
        }
        else if (!strcmp(tp, "oauth")) hasCred = jstr(jget(a, "token")) != NULL;
        else if (!strcmp(tp, "openai")) {
            const OpenProvider *op = openai_provider(jstr(jget(a, "providerId")));
            hasCred = jstr(jget(a, "apiKey")) != NULL || (op && !op->authEnv) ||
                      (op && op->authEnv && getenv(op->authEnv) != NULL);
        }
        else hasCred = (cookies && cookies->t == J_ARR && cookies->len > 0) ||
                       jstr(jget(a, "accessToken")) != NULL;
        if (!hasCred) continue;
        JVal *ex = acct_by_id(pool, id);
        JVal *t = ex ? ex : jnew(J_OBJ);
        if (!ex) jarr_push(dst, t);
        else updated++;
        jobj_set(t, "id", jstr_new(id));
        jobj_set(t, "type", jstr_new(isClaude ? "claude" : tp));
        jobj_set(t, "uuid", jstr_new(jstr(jget(a, "uuid")) ? jstr(jget(a, "uuid")) : ""));
        jobj_set(t, "email", jstr_new(jstr(jget(a, "email")) ? jstr(jget(a, "email")) : ""));
        jobj_set(t, "name", jstr_new(jstr(jget(a, "name")) ? jstr(jget(a, "name")) : "account"));
        jobj_set(t, "cd", jnum_new(jnum(jget(a, "cd"), 0)));
        jobj_set(t, "cds", jnum_new(jnum(jget(a, "cds"), 0)));
        jobj_set(t, "cdSrc", jstr_new(jstr(jget(a, "cdSrc")) ? jstr(jget(a, "cdSrc")) : ""));
        const JVal *uv = jget(a, "usage");
        if (uv) { char *us = jdump(uv); JVal *up = us ? jparse(us, strlen(us)) : NULL; free(us); jobj_set(t, "usage", up ? up : jnull_new()); }
        else jobj_set(t, "usage", jnull_new());
        jobj_set(t, "nc", jnum_new(jnum(jget(a, "nc"), 0)));
        jobj_set(t, "sessionKey", jstr_new(sk ? sk : ""));
        // provider credential fields pass through when present
        const char *apiKey = jstr(jget(a, "apiKey"));
        if (apiKey) jobj_set(t, "apiKey", jstr_new(apiKey));
        const char *otok = jstr(jget(a, "token"));
        if (otok) jobj_set(t, "token", jstr_new(otok));
        const char *cat = jstr(jget(a, "accessToken"));
        if (cat) jobj_set(t, "accessToken", jstr_new(cat));
        // generic OpenAI-compatible provider fields
        const char *pid = jstr(jget(a, "providerId"));
        if (pid) jobj_set(t, "providerId", jstr_new(pid));
        const char *bu = jstr(jget(a, "baseUrl"));
        if (bu) jobj_set(t, "baseUrl", jstr_new(bu));
        const char *aid = jstr(jget(a, "accountId"));
        if (aid) jobj_set(t, "accountId", jstr_new(aid));
        const char *dm = jstr(jget(a, "defaultModel"));
        if (dm) jobj_set(t, "defaultModel", jstr_new(dm));
        // keep the full cookie set for the upstream jar
        if (cookies && cookies->t == J_ARR) {
            JVal *cp = jarr_new();
            for (size_t ci = 0; ci < cookies->len; ci++) {
                JVal *c = cookies->items[ci];
                const char *cn = jstr(jget(c, "name"));
                const char *cv = jstr(jget(c, "value"));
                const char *cd = jstr(jget(c, "domain"));
                const char *cpa = jstr(jget(c, "path"));
                if (!cn || !cv || !cd) continue;
                JVal *co = jobj_new();
                jobj_set(co, "name", jstr_new(cn));
                jobj_set(co, "value", jstr_new(cv));
                jobj_set(co, "domain", jstr_new(cd));
                jobj_set(co, "path", jstr_new(cpa && *cpa ? cpa : "/"));
                jobj_set(co, "secure", jbool_new(jbool(jget(c, "secure"), 1)));
                jarr_push(cp, co);
            }
            jobj_set(t, "cookies", cp);
        }
        jobj_set(t, "status", jstr_new("active"));
        jobj_set(t, "rr", jnum_new(0));
        if (!ex) added++;
    }
    jobj_set(pool, "v", jnum_new(1));
    jobj_set(pool, "app", jstr_new("claude-pool"));
    pool_touch(pool);

    char *pp2 = pool_file(POOL_TOK);
    int rc = tok_write_dk(pp2, salt, dk, pool, err, errlen);
    free(pp2);
    if (rc == 0) {
        // cache derived key so serve/ensure don't need the passphrase
        char kb[128];
        b64enc(dk, 64, kb);
        char *kp = pool_file(POOL_KEY);
        write_atomic(kp, kb, strlen(kb), 0600);
        free(kp);
        memset(dk, 0, sizeof dk);
    }
    jfree(src); jfree(pool);
    if (rc) return -1;
    fprintf(stderr, "Imported %d account%s (%d refreshed).\n", added + updated, (added + updated) == 1 ? "" : "s", updated);
    return 0;
}

// ---------- load / save / unlock ----------
static int read_cached_dk(unsigned char dk[64]) {
    char *kp = pool_file(POOL_KEY);
    size_t n = 0;
    unsigned char *b = slurp(kp, &n);
    free(kp);
    if (!b || n < 80) { free(b); return -1; }
    char tmp[128]; memcpy(tmp, b, n > 100 ? 100 : n); tmp[n > 100 ? 100 : n] = 0;
    int got = b64dec(tmp, dk, 64);
    free(b);
    return got == 64 ? 0 : -1;
}

JVal *pool_load_cached(char *err, size_t errlen) {
    unsigned char dk[64];
    if (read_cached_dk(dk)) { snprintf(err, errlen, "pool is locked (run: ctok unlock)"); return NULL; }
    return pool_load_dk(dk, err, errlen);
}

JVal *pool_load_dk(const unsigned char dk[64], char *err, size_t errlen) {
    char *pp = pool_file(POOL_TOK);
    JVal *p = tok_read_dk(pp, dk, err, errlen);
    free(pp);
    if (!p) return NULL;
    if (p->t != J_OBJ) { snprintf(err, errlen, "pool payload is not an object"); jfree(p); return NULL; }
    pool_accounts(p);   // normalize: ensure "accounts" array exists
    return p;
}

int pool_save_dk(const unsigned char dk[64], JVal *pool, char *err, size_t errlen) {
    unsigned char salt[16];
    pool_ensure_salt(salt);
    pool_touch(pool);
    char *pp = pool_file(POOL_TOK);
    int rc = tok_write_dk(pp, salt, dk, pool, err, errlen);
    free(pp);
    return rc;
}

int pool_save_current(JVal *pool) {
    unsigned char dk[64];
    if (read_cached_dk(dk)) return -1;
    char err[256];
    return pool_save_dk(dk, pool, err, sizeof err);
}

int pool_unlock(const char *pass, char *err, size_t errlen) {
    char *pp = pool_file(POOL_TOK);
    // verify passphrase against existing file by deriving with ITS salt
    size_t n = 0;
    unsigned char *buf = slurp(pp, &n);
    free(pp);
    if (!buf) { snprintf(err, errlen, "no pool yet — run: ctok import <file.tok>"); return -1; }
    // parse salt out of header
    if (n < 24 || memcmp(buf, "CTK1", 4)) { snprintf(err, errlen, "corrupt pool.tok"); free(buf); return -1; }
    uint32_t saltlen = (uint32_t)buf[8] | ((uint32_t)buf[9] << 8) | ((uint32_t)buf[10] << 16) | ((uint32_t)buf[11] << 24);
    if (saltlen > 4096 || 12 + saltlen > n) { snprintf(err, errlen, "corrupt pool.tok"); free(buf); return -1; }
    unsigned char dk[64], dkU[64];
    tok_derive(pass, buf + 12, saltlen, dk);
    machine_fold(dk);
    tok_derive(pass, buf + 12, saltlen, dkU);
    free(buf);
    // verify by attempting load — machine-bound first, legacy unbound second
    char *pp2 = pool_file(POOL_TOK);
    JVal *v = tok_read_dk(pp2, dk, err, errlen);
    int legacy = 0;
    if (!v) {
        char err2[256];
        v = tok_read_dk(pp2, dkU, err2, sizeof err2);
        legacy = v != NULL;
        if (!v) { free(pp2); return -1; }
    }
    free(pp2);
    // migrate a legacy unbound pool.tok to the machine-bound key
    if (legacy) {
        JVal *pv = tok_read_dk(pool_file(POOL_TOK), dkU, err, errlen);
        if (pv) {
            pool_save_dk(dk, pv, err, errlen);
            jfree(pv);
        }
    }
    jfree(v);
    // cache dk
    char kb[128]; b64enc(dk, 64, kb);
    char *kp = pool_file(POOL_KEY);
    write_atomic(kp, kb, strlen(kb), 0600);
    free(kp);
    memset(dk, 0, sizeof dk);
    return 0;
}

void pool_lock(void) {
    char *kp = pool_file(POOL_KEY);
#ifdef CTOK_VEX
    ctok_vex_remove(kp);
#else
    unlink(kp);
#endif
    free(kp);
}

// create a fresh empty pool (no .tok import) with the given passphrase;
// writes pool.tok and caches the derived key so the proxy can serve at once
int pool_create(const char *pass, char *err, size_t errlen) {
    if (!pass || !*pass) { snprintf(err, errlen, "empty passphrase"); return -1; }
    char *pp = pool_file(POOL_TOK);
#ifdef CTOK_VEX
    if (ctok_vex_file_exists(pp)) {
#else
    if (access(pp, F_OK) == 0) {
#endif
        snprintf(err, errlen, "pool already exists at %s", pp);
        free(pp);
        return -1;
    }
    free(pp);
    unsigned char salt[16];
    pool_ensure_salt(salt);
    unsigned char dk[64];
    pool_derive_bound(pass, salt, dk);
    JVal *pool = jobj_new();
    pool_accounts(pool);
    jobj_set(pool, "v", jnum_new(1));
    jobj_set(pool, "app", jstr_new("claude-pool"));
    pool_touch(pool);
    int rc = pool_save_dk(dk, pool, err, errlen);
    if (rc == 0) {
        char kb[128];
        b64enc(dk, 64, kb);
        char *kp = pool_file(POOL_KEY);
        write_atomic(kp, kb, strlen(kb), 0600);
        free(kp);
    }
    memset(dk, 0, sizeof dk);
    jfree(pool);
    return rc;
}

int pool_is_unlocked(void) {
    unsigned char dk[64];
    return read_cached_dk(dk) == 0;
}

int pool_upsert_gemini(JVal *pool, const char *apiKey, const char *name, char *err, size_t errlen) {
    if (!apiKey || !*apiKey) { snprintf(err, errlen, "empty API key"); return -1; }
    char id[48], label[64];
    gemini_key_meta(apiKey, id, sizeof id, label, sizeof label);
    JVal *accs = pool_accounts(pool);
    JVal *ex = acct_by_id(pool, id);
    JVal *t = ex ? ex : jobj_new();
    jobj_set(t, "type", jstr_new("gemini"));
    jobj_set(t, "id", jstr_new(id));
    jobj_set(t, "apiKey", jstr_new(apiKey));
    jobj_set(t, "email", jstr_new(label));
    if (name && *name) jobj_set(t, "name", jstr_new(name));
    else if (!ex || !jstr(jget(t, "name"))) jobj_set(t, "name", jstr_new("gemini"));
    jobj_set(t, "plan", jstr_new("gemini-api"));
    jobj_set(t, "cd", jnum_new(0));
    jobj_set(t, "cdSrc", jstr_new(""));
    jobj_set(t, "status", jstr_new("active"));
    int inv = 0;
    if (gemini_refresh_models(t, &inv, err, errlen)) {
        if (!ex) jfree(t);
        return -1;
    }
    if (!ex) jarr_push(accs, t);
    return 0;
}

int pool_upsert_openai(JVal *pool, const char *providerId, const char *apiKey,
                       const char *accountId, const char *baseUrlOverride,
                       const char *name, char *err, size_t errlen) {
    const OpenProvider *p = openai_provider(providerId);
    if (!p) { snprintf(err, errlen, "unknown provider: %s", providerId ? providerId : ""); return -1; }
    unsigned long long h = 1469598103934665603ULL;
    for (const unsigned char *s = (const unsigned char *)(apiKey ? apiKey : providerId); *s; s++) {
        h ^= *s; h *= 1099511628211ULL;
    }
    char id[80], label[96];
    snprintf(id, sizeof id, "%s-%08llx", providerId, (unsigned long long)(h & 0xffffffffULL));
    snprintf(label, sizeof label, "%s:%s", providerId, apiKey && *apiKey ? "key" : "anon");
    JVal *accs = pool_accounts(pool);
    JVal *ex = acct_by_id(pool, id);
    JVal *t = ex ? ex : jobj_new();
    jobj_set(t, "type", jstr_new("openai"));
    jobj_set(t, "id", jstr_new(id));
    jobj_set(t, "providerId", jstr_new(providerId));
    jobj_set(t, "baseUrl", jstr_new(baseUrlOverride && *baseUrlOverride ? baseUrlOverride : p->baseUrl));
    jobj_set(t, "apiKey", jstr_new(apiKey ? apiKey : ""));
    if (accountId && *accountId) jobj_set(t, "accountId", jstr_new(accountId));
    if (p->defaultModel) jobj_set(t, "defaultModel", jstr_new(p->defaultModel));
    jobj_set(t, "email", jstr_new(label));
    jobj_set(t, "name", jstr_new(name && *name ? name : providerId));
    jobj_set(t, "plan", jstr_new("openai-compatible"));
    jobj_set(t, "cd", jnum_new(0));
    jobj_set(t, "cds", jnum_new(0));
    jobj_set(t, "cdSrc", jstr_new(""));
    jobj_set(t, "status", jstr_new("active"));
    if (openai_refresh_models(t, err, errlen)) {
        if (!ex) jfree(t);
        return -1;
    }
    if (!ex) jarr_push(accs, t);
    return 0;
}

int pool_upsert_acp(JVal *pool, const char *type, const char *name, char *err, size_t errlen) {
    if (!type || (strcmp(type, "agy") && strcmp(type, "devin"))) {
        snprintf(err, errlen, "unknown ACP provider: %s", type ? type : "");
        return -1;
    }
    char id[32], email[32];
    snprintf(id, sizeof id, "%s-cli", type);
    snprintf(email, sizeof email, "%s-cli", type);
    JVal *accs = pool_accounts(pool);
    JVal *ex = acct_by_id(pool, id);
    JVal *t = ex ? ex : jobj_new();
    jobj_set(t, "type", jstr_new(type));
    jobj_set(t, "id", jstr_new(id));
    jobj_set(t, "email", jstr_new(email));
    jobj_set(t, "name", jstr_new((name && *name) ? name : type));
    jobj_set(t, "plan", jstr_new("cli-acp"));
    jobj_set(t, "cd", jnum_new(0));
    jobj_set(t, "cdSrc", jstr_new(""));
    jobj_set(t, "status", jstr_new("active"));
    if (acp_refresh_models(t, err, errlen)) {
        if (!ex) jfree(t);
        return -1;
    }
    if (!ex) jarr_push(accs, t);
    return 0;
}

static void hash_id(const char *seed, char *out, size_t cap, const char *prefix) {
    uint64_t h = 1469598103934665603ULL;
    for (const unsigned char *p = (const unsigned char *)(seed ? seed : ""); *p; p++) {
        h ^= *p; h *= 1099511628211ULL;
    }
    snprintf(out, cap, "%s-%012llx", prefix, (unsigned long long)(h & 0xffffffffffffULL));
}

int pool_upsert_oauth(JVal *pool, const char *token, const char *name, char *err, size_t errlen) {
    if (!token || !*token) { snprintf(err, errlen, "empty OAuth token"); return -1; }
    char id[48], label[96];
    hash_id(token, id, sizeof id, "oauth");
    size_t tl = strlen(token);
    if (tl > 14) snprintf(label, sizeof label, "oauth:%.*s...%s", 10, token, token + tl - 4);
    else snprintf(label, sizeof label, "oauth:%s", token);
    JVal *accs = pool_accounts(pool);
    JVal *ex = acct_by_id(pool, id);
    JVal *t = ex ? ex : jobj_new();
    jobj_set(t, "type", jstr_new("oauth"));
    jobj_set(t, "id", jstr_new(id));
    jobj_set(t, "token", jstr_new(token));
    jobj_set(t, "email", jstr_new(label));
    jobj_set(t, "name", jstr_new((name && *name) ? name : "claude-oauth"));
    jobj_set(t, "plan", jstr_new("consumer-oauth"));
    jobj_set(t, "cd", jnum_new(0));
    jobj_set(t, "cdSrc", jstr_new(""));
    jobj_set(t, "status", jstr_new("active"));
    char merr[256] = {0};
    if (oauth_refresh_models(t, merr, sizeof merr)) {
        // token may still work for completions even if /v1/models is unhappy;
        // keep the account but leave models empty (refreshed lazily)
        fprintf(stderr, "warning: oauth model refresh failed: %s\n", merr);
    }
    if (!ex) jarr_push(accs, t);
    return 0;
}

int pool_upsert_chatgpt(JVal *pool, const char *cred, const char *email, const char *name,
                        char *err, size_t errlen) {
    if (!cred || !*cred) { snprintf(err, errlen, "empty credential"); return -1; }
    char id[48];
    hash_id(cred, id, sizeof id, "chatgpt");
    JVal *accs = pool_accounts(pool);
    JVal *ex = acct_by_id(pool, id);
    JVal *t = ex ? ex : jobj_new();
    jobj_set(t, "type", jstr_new("chatgpt"));
    jobj_set(t, "id", jstr_new(id));
    jobj_set(t, "email", jstr_new((email && *email) ? email : "chatgpt"));
    jobj_set(t, "name", jstr_new((name && *name) ? name : "chatgpt"));
    jobj_set(t, "plan", jstr_new("chatgpt-web"));
    jobj_set(t, "cd", jnum_new(0));
    jobj_set(t, "cdSrc", jstr_new(""));
    jobj_set(t, "status", jstr_new("active"));
    // cookie header ("a=b; c=d") -> cookies array; bare token -> accessToken
    if (strchr(cred, '=') && strchr(cred, ';')) {
        JVal *ck = jarr_new();
        char *copy = strdup(cred), *save = NULL;
        for (char *part = strtok_r(copy, ";", &save); part; part = strtok_r(NULL, ";", &save)) {
            while (*part == ' ') part++;
            char *eq = strchr(part, '=');
            if (!eq) continue;
            *eq = 0;
            char *val = eq + 1;
            while (*val == ' ') val++;
            char *end = val + strlen(val);
            while (end > val && (end[-1] == ' ' || end[-1] == '\t')) *--end = 0;
            if (!*part || !*val) continue;
            JVal *c = jobj_new();
            jobj_set(c, "name", jstr_new(part));
            jobj_set(c, "value", jstr_new(val));
            jobj_set(c, "domain", jstr_new(".chatgpt.com"));
            jobj_set(c, "path", jstr_new("/"));
            jobj_set(c, "secure", jbool_new(1));
            jarr_push(ck, c);
        }
        free(copy);
        if (ck->len) jobj_set(t, "cookies", ck);
        else { jfree(ck); jobj_set(t, "accessToken", jstr_new(cred)); }
    } else {
        jobj_set(t, "accessToken", jstr_new(cred));
    }
    // best-effort model refresh; lazy refresh happens at pick time anyway
    char merr[256] = {0};
    chatgpt_refresh_models(t, merr, sizeof merr);   // failure tolerated
    if (!ex) jarr_push(accs, t);
    return 0;
}

// gemini.google.com web session: cred is a "name=value; name=value" cookie
// header (document.cookie + HttpOnly values pasted from DevTools). Cookies
// land on the account's "cookies" array which geminiweb.c seeds its jar from.
int pool_upsert_gemini_web(JVal *pool, const char *cred, const char *email,
                           const char *name, char *err, size_t errlen) {
    if (!cred || !*cred) { snprintf(err, errlen, "empty credential"); return -1; }
    if (!strchr(cred, '=') || !strchr(cred, ';')) {
        snprintf(err, errlen, "expected 'name=value; name=value' cookie header");
        return -1;
    }
    char id[48];
    hash_id(cred, id, sizeof id, "geminiweb");
    JVal *accs = pool_accounts(pool);
    JVal *ex = acct_by_id(pool, id);
    JVal *t = ex ? ex : jobj_new();
    jobj_set(t, "type", jstr_new("gemini"));
    jobj_set(t, "id", jstr_new(id));
    jobj_set(t, "email", jstr_new((email && *email) ? email : "gemini-web"));
    jobj_set(t, "name", jstr_new((name && *name) ? name : "gemini-web"));
    jobj_set(t, "plan", jstr_new("gemini-web"));
    jobj_set(t, "cd", jnum_new(0));
    jobj_set(t, "cdSrc", jstr_new(""));
    jobj_set(t, "status", jstr_new("active"));
    JVal *ck = jarr_new();
    char *copy = strdup(cred), *save = NULL;
    for (char *part = strtok_r(copy, ";", &save); part; part = strtok_r(NULL, ";", &save)) {
        while (*part == ' ') part++;
        char *eq = strchr(part, '=');
        if (!eq) continue;
        *eq = 0;
        char *val = eq + 1;
        while (*val == ' ') val++;
        char *end = val + strlen(val);
        while (end > val && (end[-1] == ' ' || end[-1] == '\t')) *--end = 0;
        if (!*part || !*val) continue;
        JVal *c = jobj_new();
        jobj_set(c, "name", jstr_new(part));
        jobj_set(c, "value", jstr_new(val));
        jobj_set(c, "domain", jstr_new(".google.com"));
        jobj_set(c, "path", jstr_new("/"));
        jobj_set(c, "secure", jbool_new(1));
        jarr_push(ck, c);
    }
    free(copy);
    if (!ck->len) { jfree(ck); snprintf(err, errlen, "no cookies parsed"); return -1; }
    jobj_set(t, "cookies", ck);
    if (!ex) jarr_push(accs, t);
    return 0;
}

// google.com AI Mode (udm=50) web session: same cookie-header shape as
// gemini_web but a distinct account type routed to the aimode provider.
int pool_upsert_aimode(JVal *pool, const char *cred, const char *email,
                       const char *name, const char *bridge,
                       char *err, size_t errlen) {
    if (!cred || !*cred) { snprintf(err, errlen, "empty credential"); return -1; }
    if (!strchr(cred, '=') || !strchr(cred, ';')) {
        snprintf(err, errlen, "expected 'name=value; name=value' cookie header");
        return -1;
    }
    char id[48];
    hash_id(cred, id, sizeof id, "aimode");
    JVal *accs = pool_accounts(pool);
    JVal *ex = acct_by_id(pool, id);
    JVal *t = ex ? ex : jobj_new();
    jobj_set(t, "type", jstr_new("aimode"));
    jobj_set(t, "id", jstr_new(id));
    jobj_set(t, "email", jstr_new((email && *email) ? email : "aimode"));
    jobj_set(t, "name", jstr_new((name && *name) ? name : "aimode"));
    jobj_set(t, "plan", jstr_new("aimode-web"));
    if (bridge && *bridge) jobj_set(t, "bridge", jstr_new(bridge));
    jobj_set(t, "cd", jnum_new(0));
    jobj_set(t, "cdSrc", jstr_new(""));
    jobj_set(t, "status", jstr_new("active"));
    JVal *ck = jarr_new();
    char *copy = strdup(cred), *save = NULL;
    for (char *part = strtok_r(copy, ";", &save); part; part = strtok_r(NULL, ";", &save)) {
        while (*part == ' ') part++;
        char *eq = strchr(part, '=');
        if (!eq) continue;
        *eq = 0;
        char *val = eq + 1;
        while (*val == ' ') val++;
        char *end = val + strlen(val);
        while (end > val && (end[-1] == ' ' || end[-1] == '\t')) *--end = 0;
        if (!*part || !*val) continue;
        JVal *c = jobj_new();
        jobj_set(c, "name", jstr_new(part));
        jobj_set(c, "value", jstr_new(val));
        jobj_set(c, "domain", jstr_new(".google.com"));
        jobj_set(c, "path", jstr_new("/"));
        jobj_set(c, "secure", jbool_new(1));
        jarr_push(ck, c);
    }
    free(copy);
    if (!ck->len) { jfree(ck); snprintf(err, errlen, "no cookies parsed"); return -1; }
    jobj_set(t, "cookies", ck);
    // best-effort bootstrap warms the shell-page token cache + validates session
    char merr[256] = {0};
    aimode_refresh_models(t, merr, sizeof merr);   // failure tolerated
    if (!ex) jarr_push(accs, t);
    return 0;
}
