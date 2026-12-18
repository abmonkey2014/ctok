#include "gemini.h"
#include "geminiweb.h"
#include "json.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <stdint.h>
#include <pthread.h>
#include <time.h>
#include <curl-impersonate/curl/curl.h>

#define GEMINI_BASE "https://generativelanguage.googleapis.com/v1beta"

static long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000;
}

// ---------- small string buffer ----------
typedef struct { char *b; size_t n, cap; } SB;
static void sb_init(SB *s) { s->b = NULL; s->n = s->cap = 0; }
static void sb_putn(SB *s, const char *p, size_t n) {
    if (!n) return;
    if (s->n + n + 1 > s->cap) {
        while (s->n + n + 1 > s->cap) s->cap = s->cap ? s->cap * 2 : 256;
        s->b = realloc(s->b, s->cap);
    }
    memcpy(s->b + s->n, p, n);
    s->n += n;
    s->b[s->n] = 0;
}
static void sb_puts(SB *s, const char *p) { if (p) sb_putn(s, p, strlen(p)); }
static char *sb_steal(SB *s) {
    if (!s->b) return strdup("");
    char *r = s->b; s->b = NULL; s->n = s->cap = 0;
    return r;
}
static void sb_free(SB *s) { free(s->b); s->b = NULL; s->n = s->cap = 0; }

// ---------- thoughtSignature cache (tool_use_id -> thoughtSignature) ----------
#define TSIG_CAP 256
typedef struct { char id[64]; char *sig; } TSigEntry;
static TSigEntry g_tsig[TSIG_CAP];
static size_t g_tsig_next;
static pthread_mutex_t g_tsig_mu = PTHREAD_MUTEX_INITIALIZER;

static void tsig_put(const char *id, const char *sig) {
    if (!id || !*id || !sig || !*sig) return;
    pthread_mutex_lock(&g_tsig_mu);
    size_t idx = g_tsig_next++ % TSIG_CAP;
    free(g_tsig[idx].sig);
    snprintf(g_tsig[idx].id, sizeof g_tsig[idx].id, "%s", id);
    g_tsig[idx].sig = strdup(sig);
    pthread_mutex_unlock(&g_tsig_mu);
}

static const char *tsig_get_dup(const char *id, char **owned) {
    *owned = NULL;
    if (!id || !*id) return "skip_thought_signature_validator";
    pthread_mutex_lock(&g_tsig_mu);
    for (size_t i = 0; i < TSIG_CAP; i++) {
        if (g_tsig[i].sig && !strcmp(g_tsig[i].id, id)) {
            *owned = strdup(g_tsig[i].sig);
            pthread_mutex_unlock(&g_tsig_mu);
            return *owned;
        }
    }
    pthread_mutex_unlock(&g_tsig_mu);
    return "skip_thought_signature_validator";
}

// ---------- key metadata ----------
void gemini_key_meta(const char *apiKey, char *idOut, size_t idCap, char *labelOut, size_t lblCap) {
    uint64_t h = 1469598103934665603ULL;
    for (const unsigned char *p = (const unsigned char *)(apiKey ? apiKey : ""); *p; p++) {
        h ^= *p;
        h *= 1099511628211ULL;
    }
    if (idOut && idCap) snprintf(idOut, idCap, "gemini-%012llx", (unsigned long long)(h & 0xffffffffffffULL));
    if (labelOut && lblCap) {
        size_t n = apiKey ? strlen(apiKey) : 0;
        if (n >= 14) snprintf(labelOut, lblCap, "gemini:%.6s...%s", apiKey, apiKey + n - 6);
        else snprintf(labelOut, lblCap, "gemini:key");
    }
}

// ---------- curl helpers ----------
static CURLSH *g_share;
static pthread_mutex_t g_share_mu = PTHREAD_MUTEX_INITIALIZER;
static void share_lock(CURL *e, curl_lock_data d, curl_lock_access a, void *u) {
    (void)e; (void)d; (void)a; (void)u; pthread_mutex_lock(&g_share_mu);
}
static void share_unlock(CURL *e, curl_lock_data d, curl_lock_access a, void *u) {
    (void)e; (void)d; (void)a; (void)u; pthread_mutex_unlock(&g_share_mu);
}
static CURL *gemini_curl(const char *url) {
    if (!g_share) {
        pthread_mutex_lock(&g_share_mu);
        if (!g_share) {
            g_share = curl_share_init();
            curl_share_setopt(g_share, CURLSHOPT_LOCKFUNC, share_lock);
            curl_share_setopt(g_share, CURLSHOPT_UNLOCKFUNC, share_unlock);
            curl_share_setopt(g_share, CURLSHOPT_SHARE, CURL_LOCK_DATA_CONNECT);
        }
        pthread_mutex_unlock(&g_share_mu);
    }
    CURL *h = curl_easy_init();
    if (!h) return NULL;
    curl_easy_setopt(h, CURLOPT_URL, url);
    curl_easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(h, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(h, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(h, CURLOPT_CONNECTTIMEOUT, 30L);
    curl_easy_setopt(h, CURLOPT_TIMEOUT, 300L);
    if (getenv("CTOK_FAST")) {
        curl_easy_setopt(h, CURLOPT_LOW_SPEED_LIMIT, 200L);
        curl_easy_setopt(h, CURLOPT_LOW_SPEED_TIME, 30L);
    }
    if (g_share) curl_easy_setopt(h, CURLOPT_SHARE, g_share);
    return h;
}

typedef struct {
    SB raw;
    SB sse;
    int is_sse;
    int aborted;
    long status;
    GeminiCB *cb;
    long inTok;
    long outTok;
    char stopReason[32];
    char errMsg[512];
    long retryMs;
    int seenRateLimit;
    int seenInvalidKey;
} GResp;

static JVal *jclone(const JVal *v) {
    if (!v) return NULL;
    char *s = jdump(v);
    if (!s) return NULL;
    JVal *cp = jparse(s, strlen(s));
    free(s);
    return cp;
}

static long parse_retry_delay_ms(const char *s) {
    if (!s || !*s) return 0;
    double sec = atof(s);
    if (sec <= 0) return 0;
    return (long)(sec * 1000.0);
}

static void check_gemini_error_obj(GResp *r, const JVal *errObj) {
    if (!errObj || errObj->t != J_OBJ) return;
    long code = jnum(jget(errObj, "code"), 0);
    const char *msg = jstr(jget(errObj, "message"));
    const char *st = jstr(jget(errObj, "status"));
    if (msg && *msg) snprintf(r->errMsg, sizeof r->errMsg, "%s", msg);
    if (code == 429 || (st && (!strcmp(st, "RESOURCE_EXHAUSTED") || !strcmp(st, "RATE_LIMIT_EXCEEDED"))) ||
        (msg && (strstr(msg, "Quota exceeded") || strstr(msg, "rate limit") || strstr(msg, "RESOURCE_EXHAUSTED")))) {
        r->seenRateLimit = 1;
    }
    if (msg && (strstr(msg, "API key not valid") || strstr(msg, "API_KEY_INVALID"))) {
        r->seenInvalidKey = 1;
    }
    const JVal *details = jget(errObj, "details");
    if (details && details->t == J_ARR) {
        for (size_t i = 0; i < details->len; i++) {
            const JVal *d = details->items[i];
            const char *rd = jstr(jget(d, "retryDelay"));
            long ms = parse_retry_delay_ms(rd);
            if (ms > r->retryMs) r->retryMs = ms;
            const char *reason = jstr(jget(d, "reason"));
            if (reason && !strcmp(reason, "API_KEY_INVALID")) r->seenInvalidKey = 1;
        }
    }
}

static void handle_gemini_chunk(GResp *r, JVal *ev) {
    const JVal *errObj = jget(ev, "error");
    if (errObj) {
        check_gemini_error_obj(r, errObj);
        r->aborted = 1;
        return;
    }
    const JVal *um = jget(ev, "usageMetadata");
    if (um && um->t == J_OBJ) {
        long pt = jnum(jget(um, "promptTokenCount"), -1);
        long ct = jnum(jget(um, "candidatesTokenCount"), -1);
        long tt = jnum(jget(um, "thoughtsTokenCount"), 0);
        if (pt >= 0) r->inTok = pt;
        if (ct >= 0) r->outTok = ct + (tt > 0 ? tt : 0);
        if (r->cb && r->cb->on_usage && (r->inTok > 0 || r->outTok > 0))
            r->cb->on_usage(r->cb->ctx, r->inTok, r->outTok);
    }
    const JVal *cands = jget(ev, "candidates");
    if (!cands || cands->t != J_ARR || !cands->len) return;
    const JVal *c0 = cands->items[0];
    const JVal *content = jget(c0, "content");
    const JVal *parts = content ? jget(content, "parts") : NULL;
    if (parts && parts->t == J_ARR) {
        for (size_t i = 0; i < parts->len; i++) {
            const JVal *part = parts->items[i];
            int isThought = jbool(jget(part, "thought"), 0);
            const char *txt = jstr(jget(part, "text"));
            const JVal *fc = jget(part, "functionCall");
            const char *tsig = jstr(jget(part, "thoughtSignature"));
            if (txt && *txt) {
                if (isThought) {
                    if (r->cb && r->cb->on_thinking && r->cb->on_thinking(r->cb->ctx, txt)) {
                        r->aborted = 1; return;
                    }
                } else {
                    if (r->cb && r->cb->on_text && r->cb->on_text(r->cb->ctx, txt)) {
                        r->aborted = 1; return;
                    }
                }
            }
            if (fc && fc->t == J_OBJ) {
                const char *fn = jstr(jget(fc, "name"));
                const JVal *args = jget(fc, "args");
                const char *fid = jstr(jget(fc, "id"));
                char tid[64];
                if (fid && *fid) snprintf(tid, sizeof tid, "%s", fid);
                else snprintf(tid, sizeof tid, "toolu_%08lx%08lx", (unsigned long)arc4random(), (unsigned long)now_ms());
                if (tsig && *tsig) tsig_put(tid, tsig);
                char *aj = args ? jdump(args) : strdup("{}");
                int ab = 0;
                if (r->cb && r->cb->on_tool_call)
                    ab = r->cb->on_tool_call(r->cb->ctx, tid, fn ? fn : "", aj ? aj : "{}");
                free(aj);
                if (ab) { r->aborted = 1; return; }
            }
        }
    }
    const char *fr = jstr(jget(c0, "finishReason"));
    if (fr && *fr) {
        if (!strcmp(fr, "MAX_TOKENS")) snprintf(r->stopReason, sizeof r->stopReason, "max_tokens");
        else if (!strcmp(fr, "SAFETY") || !strcmp(fr, "RECITATION") || !strcmp(fr, "PROHIBITED_CONTENT") || !strcmp(fr, "BLOCKLIST"))
            snprintf(r->stopReason, sizeof r->stopReason, "refusal");
        else if (!strcmp(fr, "STOP"))
            snprintf(r->stopReason, sizeof r->stopReason, "end_turn");
    }
}

static size_t gresp_write(void *ptr, size_t size, size_t nmemb, void *ud) {
    GResp *r = ud;
    if (r->aborted) return 0;
    size_t n = size * nmemb;
    if (!r->is_sse || r->raw.n < 32768) {
        size_t take = r->is_sse && r->raw.n + n > 32768 ? 32768 - r->raw.n : n;
        sb_putn(&r->raw, (const char *)ptr, take);
    }
    if (!r->is_sse) return n;
    sb_putn(&r->sse, (const char *)ptr, n);
    char *start = r->sse.b;
    char *nl;
    while (start && (nl = memchr(start, '\n', r->sse.n - (size_t)(start - r->sse.b)))) {
        size_t ll = (size_t)(nl - start);
        if (ll > 5 && !memcmp(start, "data:", 5)) {
            const char *p = start + 5;
            size_t dl = ll - 5;
            while (dl && *p == ' ') { p++; dl--; }
            while (dl && (p[dl - 1] == '\r' || p[dl - 1] == ' ')) dl--;
            if (dl > 0 && !(dl == 6 && !memcmp(p, "[DONE]", 6))) {
                JVal *ev = jparse(p, dl);
                if (ev) {
                    handle_gemini_chunk(r, ev);
                    jfree(ev);
                    if (r->aborted) return 0;
                }
            }
        }
        start = nl + 1;
    }
    if (start && r->sse.b) {
        size_t rem = r->sse.n - (size_t)(start - r->sse.b);
        memmove(r->sse.b, start, rem);
        r->sse.n = rem;
        r->sse.b[rem] = 0;
    }
    return n;
}

// ---------- model discovery ----------
static int skip_nonchat_model(const char *id) {
    if (!id || !*id) return 1;
    if (!strncmp(id, "lyria-", 6) || !strncmp(id, "nano-banana", 11) || !strncmp(id, "deep-research", 13)) return 1;
    if (strstr(id, "-tts") || strstr(id, "-image") || strstr(id, "-transcribe") || strstr(id, "robotics")) return 1;
    return 0;
}

static int supports_thinking_model(const char *id) {
    if (!id) return 0;
    return !strncmp(id, "gemini-2.5-", 11) || !strncmp(id, "gemini-3", 8) ||
           !strncmp(id, "gemini-4", 8) || !strncmp(id, "antigravity-", 12) ||
           !strncmp(id, "gemini-pro-latest", 17) || !strncmp(id, "gemini-flash-latest", 19);
}

int gemini_refresh_models(JVal *acctJson, int *invalid_key, char *err, size_t errlen) {
    if (invalid_key) *invalid_key = 0;
    if (geminiweb_is_web(acctJson)) return geminiweb_refresh_models(acctJson, err, errlen);
    const char *key = jstr(jget(acctJson, "apiKey"));
    if (!key || !*key) { snprintf(err, errlen, "missing apiKey"); return -1; }
    char url[512];
    snprintf(url, sizeof url, GEMINI_BASE "/models?pageSize=200&key=%s", key);
    CURL *h = gemini_curl(url);
    if (!h) { snprintf(err, errlen, "curl init failed"); return -1; }
    GResp r = {0};
    curl_easy_setopt(h, CURLOPT_TIMEOUT, 30L);
    curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, gresp_write);
    curl_easy_setopt(h, CURLOPT_WRITEDATA, &r);
    CURLcode cc = curl_easy_perform(h);
    long st = 0;
    curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &st);
    curl_easy_cleanup(h);
    if (cc != CURLE_OK) {
        snprintf(err, errlen, "gemini models request failed: %s", curl_easy_strerror(cc));
        sb_free(&r.raw); sb_free(&r.sse);
        return -1;
    }
    if (st != 200) {
        if (r.raw.b) {
            JVal *ej = jparse(r.raw.b, r.raw.n);
            if (ej) { check_gemini_error_obj(&r, jget(ej, "error")); jfree(ej); }
        }
        if (invalid_key && r.seenInvalidKey) *invalid_key = 1;
        snprintf(err, errlen, "gemini models HTTP %ld%s%s", st, r.errMsg[0] ? ": " : "", r.errMsg);
        sb_free(&r.raw); sb_free(&r.sse);
        return -1;
    }
    JVal *j = jparse(r.raw.b ? r.raw.b : "", r.raw.n);
    sb_free(&r.raw); sb_free(&r.sse);
    if (!j) { snprintf(err, errlen, "gemini models parse failed"); return -1; }
    const JVal *ms = jget(j, "models");
    if (!ms || ms->t != J_ARR) { jfree(j); snprintf(err, errlen, "gemini models missing array"); return -1; }

    JVal *out = jarr_new();
    for (size_t i = 0; i < ms->len; i++) {
        const JVal *m = ms->items[i];
        const char *name = jstr(jget(m, "name"));
        if (!name) continue;
        if (!strncmp(name, "models/", 7)) name += 7;
        if (skip_nonchat_model(name)) continue;
        const JVal *meth = jget(m, "supportedGenerationMethods");
        int ok = 0;
        if (meth && meth->t == J_ARR) {
            for (size_t k = 0; k < meth->len; k++) {
                const char *ms0 = jstr(meth->items[k]);
                if (ms0 && !strcmp(ms0, "generateContent")) { ok = 1; break; }
            }
        }
        if (!ok) continue;
        JVal *mo = jobj_new();
        jobj_set(mo, "id", jstr_new(name));
        const char *dn = jstr(jget(m, "displayName"));
        jobj_set(mo, "name", jstr_new(dn ? dn : name));
        jobj_set(mo, "thinking", jbool_new(supports_thinking_model(name)));
        jobj_set(mo, "ctx", jnum_new(jnum(jget(m, "inputTokenLimit"), 1048576)));
        jarr_push(out, mo);
    }
    jfree(j);
    jobj_set(acctJson, "models", out);
    jobj_set(acctJson, "modelsAt", jnum_new((double)now_ms()));
    jobj_set(acctJson, "status", jstr_new("active"));
    return 0;
}

// ---------- best-model selection (apiKey accounts) ----------
static size_t gdiscard_write(void *ptr, size_t size, size_t nmemb, void *ud) {
    (void)ptr; (void)ud;
    return size * nmemb;
}

static int best_score(const char *id) {
    int pro = strstr(id, "pro") != NULL;
    int flash = strstr(id, "flash") != NULL;
    int lite = strstr(id, "lite") != NULL;
    int auto_ = strstr(id, "auto") != NULL;
    if (pro) return 400;
    if (flash && !lite) return 300;
    if (lite) return 200;
    if (auto_) return 100;
    return 50;
}

typedef struct { char *id; int score; } BestCand;

static int best_cmp(const void *a, const void *b) {
    const BestCand *x = a, *y = b;
    if (x->score != y->score) return y->score - x->score;              // higher first
    int px = strstr(x->id, "preview") || strstr(x->id, "exp");
    int py = strstr(y->id, "preview") || strstr(y->id, "exp");
    if (px != py) return px - py;                                     // stable ids first
    return strcmp(y->id, x->id);                                      // lexicographically larger first
}

static int probe_model(const char *key, const char *id) {
    char url[768];
    snprintf(url, sizeof url, GEMINI_BASE "/models/%s:generateContent?key=%s", id, key);
    CURL *h = gemini_curl(url);
    if (!h) return -1;
    const char *body = "{\"contents\":[{\"role\":\"user\",\"parts\":[{\"text\":\"hi\"}]}],"
                       "\"generationConfig\":{\"maxOutputTokens\":1}}";
    curl_easy_setopt(h, CURLOPT_POST, 1L);
    curl_easy_setopt(h, CURLOPT_POSTFIELDS, body);
    curl_easy_setopt(h, CURLOPT_TIMEOUT, 15L);
    struct curl_slist *hdr = NULL;
    hdr = curl_slist_append(hdr, "Content-Type: application/json");
    curl_easy_setopt(h, CURLOPT_HTTPHEADER, hdr);
    curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, gdiscard_write);
    CURLcode cc = curl_easy_perform(h);
    long st = 0;
    curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &st);
    curl_easy_cleanup(h);
    if (hdr) curl_slist_free_all(hdr);
    if (cc != CURLE_OK) return -1;
    return st == 200 ? 1 : 0;
}

// Probe the top-ranked candidates without mutating acctJson. Safe to run on a
// snapshot tree from the background prewarm thread.
char *gemini_best_probe(const JVal *acctJson, char *err, size_t errlen) {
    if (err && errlen) err[0] = 0;
    if (geminiweb_is_web(acctJson)) return NULL;
    const char *key = jstr(jget(acctJson, "apiKey"));
    if (!key || !*key) { if (err && errlen) snprintf(err, errlen, "missing apiKey"); return NULL; }
    const JVal *models = jget(acctJson, "models");
    if (!models || models->t != J_ARR || !models->len) return NULL;

    size_t n = 0;
    for (size_t i = 0; i < models->len; i++)
        if (jstr(jget(models->items[i], "id"))) n++;
    if (!n) return NULL;
    BestCand *cands = calloc(n, sizeof *cands);
    size_t cn = 0;
    for (size_t i = 0; i < models->len; i++) {
        const char *mid = jstr(jget(models->items[i], "id"));
        if (!mid || !*mid) continue;
        cands[cn].id = strdup(mid);
        cands[cn].score = best_score(mid);
        cn++;
    }
    qsort(cands, cn, sizeof *cands, best_cmp);
    if (cn > 8) cn = 8;

    char *winner = NULL;
    for (size_t i = 0; i < cn && !winner; i++) {
        if (probe_model(key, cands[i].id) == 1) winner = strdup(cands[i].id);
    }
    for (size_t i = 0; i < cn; i++) free(cands[i].id);
    free(cands);

    if (!winner && err && errlen) snprintf(err, errlen, "no gemini model probe succeeded");
    return winner;
}

char *gemini_best_model(JVal *acctJson, char *err, size_t errlen) {
    const char *cached = jstr(jget(acctJson, "bestModel"));
    if (cached && *cached) return strdup(cached);
    char *winner = gemini_best_probe(acctJson, err, errlen);
    if (winner) jobj_set(acctJson, "bestModel", jstr_new(winner));
    return winner;
}

// ---------- model picking ----------
static void strip_date(char *s) {
    size_t n = strlen(s);
    if (n > 9 && s[n - 9] == '-') {
        int dig = 1;
        for (size_t i = n - 8; i < n; i++) if (s[i] < '0' || s[i] > '9') dig = 0;
        if (dig) s[n - 9] = 0;
    }
}

char *gemini_pick_model(const JVal *acctJson, const char *clientModel, int *wantThink,
                        char *thinkLevel, size_t tlCap) {
    if (wantThink) *wantThink = 0;
    if (thinkLevel && tlCap) thinkLevel[0] = 0;
    if (!clientModel || !*clientModel) return NULL;

    const char *raw = clientModel;
    int explicitPrefix = 0;
    if (!strncmp(raw, "gemini:", 7)) { raw += 7; explicitPrefix = 1; }
    if (!strcmp(raw, "gemini") || !strcmp(raw, "free") || (explicitPrefix && !*raw)) raw = "gemini-2.5-flash";
    if (!explicitPrefix && strncmp(raw, "gemini-", 7) && strncmp(raw, "gemma-", 6) &&
        strncmp(raw, "antigravity-", 12)) {
        return NULL;
    }

    char base[160];
    snprintf(base, sizeof base, "%s", raw);
    size_t bl = strlen(base);
    if (bl > 9 && !strcmp(base + bl - 9, "-thinking")) {
        base[bl - 9] = 0;
        if (wantThink) *wantThink = 1;
        bl -= 9;
    }
    static const char *levels[] = { "-xhigh", "-high", "-medium", "-low", "-minimal" };
    for (size_t i = 0; i < sizeof levels / sizeof *levels; i++) {
        size_t ll = strlen(levels[i]);
        if (bl > ll && !strcmp(base + bl - ll, levels[i])) {
            if (thinkLevel && tlCap) snprintf(thinkLevel, tlCap, "%s", levels[i] + 1);
            base[bl - ll] = 0;
            if (wantThink) *wantThink = 1;
            break;
        }
    }
    strip_date(base);

    const char *cand = base;
    if (!strcmp(base, "gemini-flash")) cand = "gemini-flash-latest";
    else if (!strcmp(base, "gemini-pro")) cand = "gemini-pro-latest";
    else if (!strcmp(base, "gemini-flash-lite")) cand = "gemini-flash-lite-latest";

    const JVal *models = jget(acctJson, "models");
    if (models && models->t == J_ARR && models->len) {
        for (size_t i = 0; i < models->len; i++) {
            const char *mid = jstr(jget(models->items[i], "id"));
            if (mid && (!strcmp(mid, cand) || !strcmp(mid, base) || !strcmp(mid, raw)))
                return strdup(mid);
        }
        // prefix match (e.g. gemini-3-pro -> gemini-3.1-pro-preview? no, exact prefix only)
        size_t cl = strlen(cand);
        for (size_t i = 0; i < models->len; i++) {
            const char *mid = jstr(jget(models->items[i], "id"));
            if (mid && !strncmp(mid, cand, cl) && (mid[cl] == 0 || mid[cl] == '-'))
                return strdup(mid);
        }
        // web-session accounts: fall back to the account's default model
        if (geminiweb_is_web(acctJson)) {
            const char *def = jstr(jget(acctJson, "gwDefId"));
            if (def && *def) return strdup(def);
        }
        return NULL;
    }
    return strdup(cand);
}

// ---------- Anthropic request -> Gemini generateContent JSON ----------
static char *flatten_sys(const JVal *sys) {
    if (!sys) return strdup("");
    if (sys->t == J_STR) return strdup(sys->str ? sys->str : "");
    if (sys->t == J_ARR) {
        SB b; sb_init(&b);
        for (size_t i = 0; i < sys->len; i++) {
            const char *x = jstr(jget(sys->items[i], "text"));
            if (x && *x) { if (b.n) sb_puts(&b, "\n"); sb_puts(&b, x); }
        }
        return sb_steal(&b);
    }
    return strdup("");
}

typedef struct { char id[96]; char name[96]; } ToolIdMap;

// JSON-schema numeric keywords must be JSON numbers for the Gemini API —
// agy/other clients sometimes emit them as strings ("maxItems":"8"), which
// generativelanguage rejects with HTTP 400. Coerce numeric strings in place.
static int schema_num_key(const char *k) {
    static const char *keys[] = {
        "maxItems", "minItems", "maxLength", "minLength",
        "maximum", "minimum", "multipleOf",
        "maxProperties", "minProperties",
        "maxContains", "minContains",
        "maxUniqueItems", "minUniqueItems",
        "exclusiveMinimum", "exclusiveMaximum",
    };
    for (size_t i = 0; i < sizeof keys / sizeof *keys; i++)
        if (!strcmp(k, keys[i])) return 1;
    return 0;
}

static void schema_fix(JVal *v) {
    if (!v) return;
    if (v->t == J_ARR) {
        for (size_t i = 0; i < v->len; i++) schema_fix(v->items[i]);
        return;
    }
    if (v->t != J_OBJ) return;
    for (size_t i = 0; i < v->klen; i++) {
        JVal *val = v->vals[i];
        if (val->t == J_STR && schema_num_key(v->keys[i]) && val->str) {
            char *end = NULL;
            double d = strtod(val->str, &end);
            if (end && *end == 0 && end != val->str) {
                jfree(val);
                v->vals[i] = jnum_new(d);
                val = v->vals[i];
            }
        }
        schema_fix(val);
    }
}

static const char *lookup_tool_name(const ToolIdMap *map, size_t n, const char *id) {
    if (!id) return "tool";
    for (size_t i = n; i > 0; i--) {
        if (!strcmp(map[i - 1].id, id)) return map[i - 1].name;
    }
    return "tool";
}

static void push_content_parts(JVal *contents, const char *role, JVal *parts) {
    if (!parts || parts->t != J_ARR || !parts->len) { jfree(parts); return; }
    if (contents->len > 0) {
        JVal *last = contents->items[contents->len - 1];
        const char *lr = jstr(jget(last, "role"));
        if (lr && !strcmp(lr, role)) {
            JVal *lp = jget_mut(last, "parts");
            if (lp && lp->t == J_ARR) {
                for (size_t i = 0; i < parts->len; i++) {
                    jarr_push(lp, parts->items[i]);
                    parts->items[i] = NULL;
                }
                parts->len = 0;
                jfree(parts);
                return;
            }
        }
    }
    JVal *c = jobj_new();
    jobj_set(c, "role", jstr_new(role));
    jobj_set(c, "parts", parts);
    jarr_push(contents, c);
}

static char *build_gemini_body(const JVal *req, int wantThink, const char *thinkLevel) {
    JVal *body = jobj_new();

    char *sys = flatten_sys(jget(req, "system"));
    if (sys && *sys) {
        JVal *si = jobj_new();
        JVal *sp = jarr_new();
        JVal *tp = jobj_new();
        jobj_set(tp, "text", jstr_new(sys));
        jarr_push(sp, tp);
        jobj_set(si, "parts", sp);
        jobj_set(body, "systemInstruction", si);
    }
    free(sys);

    // map tool_use id -> tool name across message history
    ToolIdMap *tmap = NULL; size_t nmap = 0, capmap = 0;
    const JVal *msgs = jget(req, "messages");
    if (msgs && msgs->t == J_ARR) {
        for (size_t i = 0; i < msgs->len; i++) {
            const JVal *m = msgs->items[i];
            const JVal *c = jget(m, "content");
            if (!c || c->t != J_ARR) continue;
            for (size_t k = 0; k < c->len; k++) {
                const JVal *bl = c->items[k];
                const char *bt = jstr(jget(bl, "type"));
                if (bt && !strcmp(bt, "tool_use")) {
                    const char *tid = jstr(jget(bl, "id"));
                    const char *tn = jstr(jget(bl, "name"));
                    if (tid && tn) {
                        if (nmap == capmap) {
                            capmap = capmap ? capmap * 2 : 32;
                            tmap = realloc(tmap, capmap * sizeof *tmap);
                        }
                        snprintf(tmap[nmap].id, sizeof tmap[nmap].id, "%s", tid);
                        snprintf(tmap[nmap].name, sizeof tmap[nmap].name, "%s", tn);
                        nmap++;
                    }
                }
            }
        }
    }

    JVal *contents = jarr_new();
    if (msgs && msgs->t == J_ARR) {
        for (size_t i = 0; i < msgs->len; i++) {
            const JVal *m = msgs->items[i];
            const char *role0 = jstr(jget(m, "role"));
            if (!role0) continue;
            const char *grole = !strcmp(role0, "assistant") ? "model" : "user";
            const JVal *c = jget(m, "content");
            JVal *parts = jarr_new();
            if (c && c->t == J_STR) {
                if (c->str && *c->str) {
                    JVal *p = jobj_new();
                    jobj_set(p, "text", jstr_new(c->str));
                    jarr_push(parts, p);
                }
            } else if (c && c->t == J_ARR) {
                for (size_t k = 0; k < c->len; k++) {
                    const JVal *bl = c->items[k];
                    const char *bt = jstr(jget(bl, "type"));
                    if (!bt) continue;
                    if (!strcmp(bt, "text")) {
                        const char *t = jstr(jget(bl, "text"));
                        if (t && *t) {
                            JVal *p = jobj_new();
                            jobj_set(p, "text", jstr_new(t));
                            jarr_push(parts, p);
                        }
                    } else if (!strcmp(bt, "image")) {
                        const JVal *src = jget(bl, "source");
                        const char *st = src ? jstr(jget(src, "type")) : NULL;
                        const char *mt = src ? jstr(jget(src, "media_type")) : NULL;
                        const char *dat = src ? jstr(jget(src, "data")) : NULL;
                        if (st && !strcmp(st, "base64") && mt && dat) {
                            JVal *p = jobj_new();
                            JVal *inl = jobj_new();
                            jobj_set(inl, "mimeType", jstr_new(mt));
                            jobj_set(inl, "data", jstr_new(dat));
                            jobj_set(p, "inlineData", inl);
                            jarr_push(parts, p);
                        }
                    } else if (!strcmp(bt, "tool_use")) {
                        const char *tid = jstr(jget(bl, "id"));
                        const char *tn = jstr(jget(bl, "name"));
                        const JVal *inp = jget(bl, "input");
                        JVal *p = jobj_new();
                        JVal *fc = jobj_new();
                        jobj_set(fc, "name", jstr_new(tn ? tn : ""));
                        JVal *args = inp ? jclone(inp) : jobj_new();
                        jobj_set(fc, "args", args ? args : jobj_new());
                        jobj_set(p, "functionCall", fc);
                        char *ownedSig = NULL;
                        const char *sig = tsig_get_dup(tid, &ownedSig);
                        jobj_set(p, "thoughtSignature", jstr_new(sig));
                        free(ownedSig);
                        jarr_push(parts, p);
                    } else if (!strcmp(bt, "tool_result")) {
                        const char *tid = jstr(jget(bl, "tool_use_id"));
                        const char *fn = lookup_tool_name(tmap, nmap, tid);
                        const JVal *inner = jget(bl, "content");
                        JVal *resp = jobj_new();
                        if (inner && inner->t == J_STR) {
                            jobj_set(resp, "content", jstr_new(inner->str ? inner->str : ""));
                        } else if (inner) {
                            char *js = jdump(inner);
                            jobj_set(resp, "content", jstr_new(js ? js : ""));
                            free(js);
                        } else {
                            jobj_set(resp, "content", jstr_new(""));
                        }
                        JVal *fr = jobj_new();
                        jobj_set(fr, "name", jstr_new(fn));
                        jobj_set(fr, "response", resp);
                        JVal *p = jobj_new();
                        jobj_set(p, "functionResponse", fr);
                        jarr_push(parts, p);
                    }
                }
            }
            push_content_parts(contents, grole, parts);
        }
    }
    free(tmap);
    jobj_set(body, "contents", contents);

    // tools -> functionDeclarations with parametersJsonSchema
    const JVal *tools = jget(req, "tools");
    if (tools && tools->t == J_ARR && tools->len) {
        JVal *fdecls = jarr_new();
        for (size_t i = 0; i < tools->len; i++) {
            const JVal *t = tools->items[i];
            const JVal *fn = t;
            const char *tt = jstr(jget(t, "type"));
            if (tt && !strcmp(tt, "function")) {
                const JVal *f = jget(t, "function");
                if (f && f->t == J_OBJ) fn = f;
            }
            const char *nm = jstr(jget(fn, "name"));
            if (!nm || !*nm) continue;
            const char *desc = jstr(jget(fn, "description"));
            const JVal *schema = jget(fn, "input_schema");
            if (!schema) schema = jget(fn, "parameters");
            JVal *fd = jobj_new();
            jobj_set(fd, "name", jstr_new(nm));
            if (desc && *desc) jobj_set(fd, "description", jstr_new(desc));
            if (schema) {
                JVal *sc = jclone(schema);
                if (sc) schema_fix(sc);
                jobj_set(fd, "parametersJsonSchema", sc ? sc : jobj_new());
            }
            jarr_push(fdecls, fd);
        }
        if (fdecls->len) {
            JVal *tobj = jobj_new();
            jobj_set(tobj, "functionDeclarations", fdecls);
            JVal *tarr = jarr_new();
            jarr_push(tarr, tobj);
            jobj_set(body, "tools", tarr);

            const JVal *tc = jget(req, "tool_choice");
            if (tc) {
                const char *mode = NULL;
                const char *allowName = NULL;
                if (tc->t == J_STR) {
                    if (!strcmp(tc->str, "none")) mode = "NONE";
                    else if (!strcmp(tc->str, "required") || !strcmp(tc->str, "any")) mode = "ANY";
                    else if (!strcmp(tc->str, "auto")) mode = "AUTO";
                } else if (tc->t == J_OBJ) {
                    const char *tct = jstr(jget(tc, "type"));
                    if (tct) {
                        if (!strcmp(tct, "none")) mode = "NONE";
                        else if (!strcmp(tct, "any") || !strcmp(tct, "required")) mode = "ANY";
                        else if (!strcmp(tct, "auto")) mode = "AUTO";
                        else if (!strcmp(tct, "tool")) { mode = "ANY"; allowName = jstr(jget(tc, "name")); }
                    }
                }
                if (mode) {
                    JVal *fcc = jobj_new();
                    jobj_set(fcc, "mode", jstr_new(mode));
                    if (allowName && *allowName) {
                        JVal *an = jarr_new(); jarr_push(an, jstr_new(allowName));
                        jobj_set(fcc, "allowedFunctionNames", an);
                    }
                    JVal *tcfg = jobj_new();
                    jobj_set(tcfg, "functionCallingConfig", fcc);
                    jobj_set(body, "toolConfig", tcfg);
                }
            }
        } else {
            jfree(fdecls);
        }
    }

    // generationConfig
    JVal *gc = jobj_new();
    const JVal *tv = jget(req, "temperature");
    if (tv && tv->t == J_NUM) jobj_set(gc, "temperature", jnum_new(tv->num));
    const JVal *pv = jget(req, "top_p");
    if (pv && pv->t == J_NUM) jobj_set(gc, "topP", jnum_new(pv->num));
    const JVal *mv = jget(req, "max_tokens");
    if (mv && mv->t == J_NUM && mv->num > 0) jobj_set(gc, "maxOutputTokens", jnum_new(mv->num));
    const JVal *ss = jget(req, "stop_sequences");
    if (ss && ss->t == J_ARR && ss->len) {
        JVal *gstop = jarr_new();
        for (size_t i = 0; i < ss->len && i < 5; i++) {
            const char *s = jstr(ss->items[i]);
            if (s && *s) jarr_push(gstop, jstr_new(s));
        }
        if (gstop->len) jobj_set(gc, "stopSequences", gstop);
        else jfree(gstop);
    }
    const JVal *th = jget(req, "thinking");
    long budget = 0;
    if (th && th->t == J_OBJ) budget = jnum(jget(th, "budget_tokens"), 0);
    if (wantThink || (thinkLevel && *thinkLevel) || budget > 0) {
        JVal *tcfg = jobj_new();
        jobj_set(tcfg, "includeThoughts", jbool_new(1));
        if (budget > 0) jobj_set(tcfg, "thinkingBudget", jnum_new((double)budget));
        else if (thinkLevel && *thinkLevel) {
            long b = !strcmp(thinkLevel, "minimal") ? 512 :
                     !strcmp(thinkLevel, "low") ? 1024 :
                     !strcmp(thinkLevel, "medium") ? 4096 :
                     !strcmp(thinkLevel, "high") ? 8192 :
                     !strcmp(thinkLevel, "xhigh") ? 16384 : 0;
            if (b > 0) jobj_set(tcfg, "thinkingBudget", jnum_new((double)b));
        }
        jobj_set(gc, "thinkingConfig", tcfg);
    }
    if (gc->klen) jobj_set(body, "generationConfig", gc);
    else jfree(gc);

    char *out = jdump(body);
    jfree(body);
    return out;
}

int gemini_complete(const JVal *acctJson, const char *model, int wantThink, const char *thinkLevel,
                    const JVal *anthReq, const char *promptText, GeminiCB *cb, char *err, size_t errlen,
                    long *http_status, long *retryAfterMs, int *invalid_key) {
    if (http_status) *http_status = 0;
    if (retryAfterMs) *retryAfterMs = 0;
    if (invalid_key) *invalid_key = 0;
    if (geminiweb_is_web((JVal *)acctJson))
        return geminiweb_complete((JVal *)acctJson, model, wantThink, thinkLevel,
                                  anthReq, promptText, cb, err, errlen, http_status, retryAfterMs);
    const char *key = jstr(jget(acctJson, "apiKey"));
    if (!key || !*key) { snprintf(err, errlen, "missing gemini apiKey"); return -1; }

    // catalog still lists ids Google has retired for generation
    // (gemini-4-argon -> HTTP 404 "use gemini-4-carbon")
    char modelbuf[128];
    if (!strncmp(model, "gemini-4-argon", 14)) {
        snprintf(modelbuf, sizeof modelbuf, "gemini-4-carbon");
        model = modelbuf;
    }

    char url[512];
    snprintf(url, sizeof url, GEMINI_BASE "/models/%s:streamGenerateContent?alt=sse&key=%s", model, key);
    char *body = build_gemini_body(anthReq, wantThink, thinkLevel);
    if (!body) { snprintf(err, errlen, "build gemini body failed"); return -1; }

    CURL *h = gemini_curl(url);
    if (!h) { free(body); snprintf(err, errlen, "curl init failed"); return -1; }
    struct curl_slist *hdr = curl_slist_append(NULL, "Content-Type: application/json");
    hdr = curl_slist_append(hdr, "Accept: text/event-stream");
    curl_easy_setopt(h, CURLOPT_HTTPHEADER, hdr);
    curl_easy_setopt(h, CURLOPT_POSTFIELDS, body);
    curl_easy_setopt(h, CURLOPT_POSTFIELDSIZE, (long)strlen(body));

    GResp r = {0};
    r.is_sse = 1;
    r.cb = cb;
    curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, gresp_write);
    curl_easy_setopt(h, CURLOPT_WRITEDATA, &r);

    CURLcode cc = curl_easy_perform(h);
    long st = 0;
    curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &st);
    curl_slist_free_all(hdr);
    curl_easy_cleanup(h);
    free(body);
    if (http_status) *http_status = st;

    if (st >= 400 && r.raw.b) {
        JVal *ej = jparse(r.raw.b, r.raw.n);
        if (ej) { check_gemini_error_obj(&r, jget(ej, "error")); jfree(ej); }
        else if (r.raw.n) {
            // maybe JSON array `[{"error":...}]`
            JVal *ea = jparse(r.raw.b, r.raw.n);
            if (ea && ea->t == J_ARR && ea->len) check_gemini_error_obj(&r, jget(ea->items[0], "error"));
            jfree(ea);
        }
    }
    if (invalid_key && r.seenInvalidKey) *invalid_key = 1;

    if (r.seenRateLimit || st == 429) {
        if (retryAfterMs) *retryAfterMs = r.retryMs > 0 ? r.retryMs : 60000L;
        snprintf(err, errlen, "gemini rate limited%s%s", r.errMsg[0] ? ": " : "", r.errMsg);
        sb_free(&r.raw); sb_free(&r.sse);
        return -2;
    }
    if (r.aborted && !r.errMsg[0]) {
        sb_free(&r.raw); sb_free(&r.sse);
        return -3;
    }
    if (cc != CURLE_OK) {
        snprintf(err, errlen, "gemini request failed: %s", curl_easy_strerror(cc));
        sb_free(&r.raw); sb_free(&r.sse);
        return -1;
    }
    if (st >= 400 || r.errMsg[0]) {
        snprintf(err, errlen, "gemini HTTP %ld%s%s", st, r.errMsg[0] ? ": " : "", r.errMsg);
        sb_free(&r.raw); sb_free(&r.sse);
        return -1;
    }
    if (cb && cb->on_stop && r.stopReason[0]) cb->on_stop(cb->ctx, r.stopReason);
    sb_free(&r.raw); sb_free(&r.sse);
    return 0;
}
