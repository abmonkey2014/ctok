// chatgpt.com web-session upstream. Mirrors claude.c's shape: per-account
// cookie jar, session-token fetch, stateless conversation per request.
// Upstream has no tool API, so tools ride the tagged DSL prompt like claude.ai;
// the SSE stream is translated into synthetic Anthropic events for the proxy.
#include "chatgpt.h"
#include "pool.h"
#include "tok.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdint.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include <curl-impersonate/curl/curl.h>

#define BASE "https://chatgpt.com"
#define UA "Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/149.0.0.0 Safari/537.36"

static long now_ms(void) {
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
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
    memcpy(s->b + s->n, p, n); s->n += n; s->b[s->n] = 0;
}
static void sb_puts(SB *s, const char *p) { if (p) sb_putn(s, p, strlen(p)); }
static void sb_free(SB *s) { free(s->b); s->b = NULL; s->n = s->cap = 0; }

static void uuid4(char out[37]) {
    unsigned char b[16];
    arc4random_buf(b, 16);
    b[6] = (b[6] & 0x0f) | 0x40;
    b[8] = (b[8] & 0x3f) | 0x80;
    snprintf(out, 37, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             b[0],b[1],b[2],b[3],b[4],b[5],b[6],b[7],b[8],b[9],b[10],b[11],b[12],b[13],b[14],b[15]);
}

static void seed_uuid(const char *seed, char out[40]) {
    uint64_t h1 = 1469598103934665603ULL, h2 = 0x9e3779b97f4a7c15ULL;
    for (const unsigned char *p = (const unsigned char *)seed; p && *p; p++) {
        h1 ^= *p; h1 *= 1099511628211ULL;
        h2 ^= (uint64_t)*p + 0x9e; h2 *= 1099511628211ULL; h2 ^= h2 >> 29;
    }
    snprintf(out, 40, "%08x-%04x-%04x-%04x-%04x%08x",
             (unsigned)(h1 >> 32), (unsigned)((h1 >> 16) & 0xffff),
             (unsigned)(((h1 & 0xffff) & 0x0fff) | 0x4000),
             (unsigned)(((h2 >> 48) & 0x3fff) | 0x8000),
             (unsigned)(h2 & 0xffff), (unsigned)((h2 >> 16) & 0xffffffff));
}

// ---------- per-account cookie jar ----------
static char *jar_path(const JVal *acctJson) {
    const char *id = jstr(jget(acctJson, "id"));
    char *jp = pool_file("jars");
    ensure_dir(jp);
    mkdir(jp, 0755);
    char name[256];
    snprintf(name, sizeof name, "%s.jar", id && *id ? id : "chatgpt");
    size_t n = strlen(jp) + strlen(name) + 2;
    char *p = malloc(n);
    snprintf(p, n, "%s/%s", jp, name);
    free(jp);
    return p;
}

static void seed_jar_if_empty(const char *jar, const JVal *acctJson) {
    FILE *f = fopen(jar, "r");
    int exists = 0;
    if (f) { exists = fgetc(f) != EOF; fclose(f); }
    if (exists) return;
    f = fopen(jar, "w");
    if (!f) return;
    const JVal *cookies = jget(acctJson, "cookies");
    if (cookies && cookies->t == J_ARR) {
        for (size_t i = 0; i < cookies->len; i++) {
            JVal *c = cookies->items[i];
            const char *cn = jstr(jget(c, "name"));
            const char *cv = jstr(jget(c, "value"));
            const char *cd = jstr(jget(c, "domain"));
            const char *cpa = jstr(jget(c, "path"));
            int sec = jbool(jget(c, "secure"), 1);
            if (!cn || !cv || !cd) continue;
            int sub = cd[0] == '.';
            fprintf(f, "%s\t%d\t%s\t%d\t0\t%s\t%s\n",
                    cd, sub, (cpa && *cpa) ? cpa : "/", sec, cn, cv);
        }
    }
    fclose(f);
    chmod(jar, 0600);
}

// ---------- synthetic Anthropic events ----------
static int emit_text_delta(ClaudeCB *cb, const char *text) {
    if (!cb || !cb->on_event || !text || !*text) return 0;
    JVal *ev = jobj_new();
    jobj_set(ev, "type", jstr_new("content_block_delta"));
    JVal *d = jobj_new();
    jobj_set(d, "type", jstr_new("text_delta"));
    jobj_set(d, "text", jstr_new(text));
    jobj_set(ev, "delta", d);
    int ab = cb->on_event(cb->ctx, ev);
    jfree(ev);
    return ab;
}
static int emit_block_stop(ClaudeCB *cb) {
    if (!cb || !cb->on_event) return 0;
    JVal *ev = jobj_new();
    jobj_set(ev, "type", jstr_new("content_block_stop"));
    int ab = cb->on_event(cb->ctx, ev);
    jfree(ev);
    return ab;
}

// ---------- HTTP ----------
typedef struct {
    SB buf;        // non-sse body, or first 64K of stream for diagnostics
    SB pend;       // sse partial line
    int sse;
    int aborted;
    long status;
    long retryMs;
    const char *accessToken;
    const char *deviceId;
    ClaudeCB *cb;
    char convId[64];   // captured conversation_id for cleanup
    // stream translation state
    SB acc;             // assembled assistant text so far
    int sawText;
    int inErr;          // upstream sent an error envelope
} Resp;

// emit only the suffix of `full` not already in r->acc; handles both
// cumulative snapshots and pure deltas
static int emit_assistant_text(Resp *r, const char *full) {
    if (!full || !*full) return 0;
    size_t fl = strlen(full), al = r->acc.n;
    const char *delta = NULL;
    if (al == 0) {
        delta = full;
    } else if (fl >= al && !memcmp(full, r->acc.b, al)) {
        delta = full + al;
        if (!*delta) { sb_free(&r->acc); sb_puts(&r->acc, full); return 0; }
    } else if (fl < al && !memcmp(r->acc.b + al - fl, full, fl)) {
        return 0;   // already-seen tail
    } else {
        // treat as delta chunk: emit it, then append to assembled text
        if (emit_text_delta(r->cb, full)) return 1;
        SB nb; sb_init(&nb);
        sb_putn(&nb, r->acc.b ? r->acc.b : "", al);
        sb_puts(&nb, full);
        sb_free(&r->acc); r->acc = nb;
        r->sawText = 1;
        return 0;
    }
    if (emit_text_delta(r->cb, delta)) return 1;
    sb_free(&r->acc); sb_puts(&r->acc, full);
    r->sawText = 1;
    return 0;
}

// pull display text out of one upstream JSON event; NULL if none
static const char *ev_text(const JVal *ev, SB *scratch) {
    // {"v": "..."} or {"v": ["..."]} delta envelopes
    const JVal *v = jget(ev, "v");
    if (v && v->t == J_STR && v->str && *v->str) { sb_free(scratch); sb_puts(scratch, v->str); return scratch->b; }
    if (v && v->t == J_ARR) {
        sb_free(scratch); sb_init(scratch);
        for (size_t i = 0; i < v->len; i++) {
            const char *s = jstr(v->items[i]);
            if (s) sb_puts(scratch, s);
        }
        return scratch->b && *scratch->b ? scratch->b : NULL;
    }
    const JVal *msg = jget(ev, "message");
    if (!msg || msg->t != J_OBJ) return NULL;
    const JVal *auth = jget(msg, "author");
    const char *role = jstr(jget(auth, "role"));
    if (!role || strcmp(role, "assistant")) return NULL;
    const JVal *content = jget(msg, "content");
    const JVal *parts = content ? jget(content, "parts") : NULL;
    if (!parts || parts->t != J_ARR) return NULL;
    sb_free(scratch); sb_init(scratch);
    for (size_t i = 0; i < parts->len; i++) {
        const char *s = jstr(parts->items[i]);
        if (s) sb_puts(scratch, s);
    }
    return scratch->b && *scratch->b ? scratch->b : NULL;
}

static void stream_event(Resp *r, const char *js, size_t jl) {
    JVal *ev = jparse(js, jl);
    if (!ev) return;
    // conversation id for post-run cleanup
    const char *cid = jstr(jget(ev, "conversation_id"));
    if (cid && *cid && !r->convId[0]) snprintf(r->convId, sizeof r->convId, "%s", cid);
    // error envelopes
    const char *det = jstr(jget(ev, "detail"));
    const char *typ = jstr(jget(ev, "type"));
    if ((det && *det) || (typ && (!strcmp(typ, "error") || !strcmp(typ, "moderation") ||
        !strcmp(typ, "system_error")))) {
        r->inErr = 1;
        jfree(ev);
        return;
    }
    SB scratch; sb_init(&scratch);
    const char *txt = ev_text(ev, &scratch);
    if (txt) {
        if (emit_assistant_text(r, txt)) r->aborted = 1;
    }
    sb_free(&scratch);
    jfree(ev);
}

static size_t wr(void *ptr, size_t size, size_t nmemb, void *ud) {
    Resp *r = ud;
    if (r->aborted) return 0;
    size_t n = size * nmemb;
    if (!r->sse || r->buf.n < 65536) {
        size_t take = r->sse && r->buf.n + n > 65536 ? 65536 - r->buf.n : n;
        sb_putn(&r->buf, (const char *)ptr, take);
    }
    if (!r->sse) return n;
    sb_putn(&r->pend, (const char *)ptr, n);
    char *start = r->pend.b;
    char *nl;
    while (start && (nl = memchr(start, '\n', r->pend.n - (size_t)(start - r->pend.b)))) {
        size_t ll = (size_t)(nl - start);
        if (ll > 5 && !memcmp(start, "data:", 5)) {
            const char *p = start + 5;
            size_t dl = ll - 5;
            while (dl && (*p == ' ' || *p == '\r')) { p++; dl--; }
            while (dl && (p[dl - 1] == ' ' || p[dl - 1] == '\r')) dl--;
            if (dl && !(dl == 6 && !memcmp(p, "[DONE]", 6)))
                stream_event(r, p, dl);
        }
        start = nl + 1;
    }
    if (start && r->pend.b) {
        size_t rem = r->pend.n - (size_t)(start - r->pend.b);
        memmove(r->pend.b, start, rem);
        r->pend.n = rem; r->pend.b[rem] = 0;
    }
    return n;
}

static size_t hdr_cb(void *ptr, size_t size, size_t nmemb, void *ud) {
    Resp *r = ud;
    size_t n = size * nmemb;
    if (!r->status && n > 12 && !memcmp(ptr, "HTTP/", 5)) r->status = atol((const char *)ptr + 9);
    if (n > 13 && !strncasecmp((const char *)ptr, "retry-after:", 12)) {
        long sec = atol((const char *)ptr + 12);
        if (sec > 0) r->retryMs = sec * 1000;
    }
    return n;
}

// one HTTP call; sse=1 streams conversation events through r->cb
static long cg_call(const char *jar, const char *method, const char *url,
                    const char *body, size_t bodylen, int sse,
                    const char *accessToken, const char *deviceId, ClaudeCB *cb,
                    Resp *r, char *err, size_t errlen) {
    memset(r, 0, sizeof *r);
    r->sse = sse; r->cb = cb; r->accessToken = accessToken; r->deviceId = deviceId;
    sb_init(&r->buf); sb_init(&r->pend); sb_init(&r->acc);
    CURL *h = curl_easy_init();
    if (!h) { snprintf(err, errlen, "curl init failed"); return -1; }
    curl_easy_impersonate(h, "chrome146", 1);
    curl_easy_setopt(h, CURLOPT_URL, url);
    curl_easy_setopt(h, CURLOPT_CUSTOMREQUEST, method);
    curl_easy_setopt(h, CURLOPT_TIMEOUT, sse ? 300L : 60L);
    curl_easy_setopt(h, CURLOPT_CONNECTTIMEOUT, 30L);
    if (getenv("CTOK_FAST")) {
        curl_easy_setopt(h, CURLOPT_LOW_SPEED_LIMIT, 200L);
        curl_easy_setopt(h, CURLOPT_LOW_SPEED_TIME, 30L);
    }
    curl_easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(h, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(h, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(h, CURLOPT_COOKIEFILE, jar);
    curl_easy_setopt(h, CURLOPT_COOKIEJAR, jar);
    curl_easy_setopt(h, CURLOPT_USERAGENT, UA);
    struct curl_slist *hdr = NULL;
    hdr = curl_slist_append(hdr, "accept-language: en-US,en;q=0.9");
    hdr = curl_slist_append(hdr, "origin: " BASE);
    hdr = curl_slist_append(hdr, "referer: " BASE "/");
    hdr = curl_slist_append(hdr, "content-type: application/json");
    if (accessToken) {
        char ab[1400];
        snprintf(ab, sizeof ab, "authorization: Bearer %s", accessToken);
        hdr = curl_slist_append(hdr, ab);
    }
    if (deviceId) {
        char db[80];
        snprintf(db, sizeof db, "OAI-Device-Id: %s", deviceId);
        hdr = curl_slist_append(hdr, db);
        hdr = curl_slist_append(hdr, "OAI-Language: en-US");
    }
    if (sse) {
        hdr = curl_slist_append(hdr, "accept: text/event-stream");
        hdr = curl_slist_append(hdr, "cache-control: no-cache");
    } else {
        hdr = curl_slist_append(hdr, "accept: application/json");
    }
    curl_easy_setopt(h, CURLOPT_HTTPHEADER, hdr);
    curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, wr);   // sse=0 accumulates into r->buf
    curl_easy_setopt(h, CURLOPT_WRITEDATA, r);
    curl_easy_setopt(h, CURLOPT_HEADERFUNCTION, hdr_cb);
    curl_easy_setopt(h, CURLOPT_HEADERDATA, r);
    if (body) {
        curl_easy_setopt(h, CURLOPT_POSTFIELDSIZE, (long)bodylen);
        curl_easy_setopt(h, CURLOPT_POSTFIELDS, body);
    }
    CURLcode cc = curl_easy_perform(h);
    long realcode = 0;
    curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &realcode);
    if (realcode) r->status = realcode;
    curl_slist_free_all(hdr);
    curl_easy_cleanup(h);
    if (r->aborted) { snprintf(err, errlen, "client aborted"); return -3; }
    if (cc != CURLE_OK) { snprintf(err, errlen, "request failed: %s", curl_easy_strerror(cc)); return -1; }
    long st = r->status;
    if (st >= 400 && r->buf.b) {
        char tmp[256]; size_t i = 0, el = r->buf.n < sizeof tmp - 1 ? r->buf.n : sizeof tmp - 1;
        for (; i < el; i++) {
            char ch = r->buf.b[i];
            tmp[i] = (ch == '\n' || ch == '\r' || ch == '\t') ? ' ' : ch;
        }
        tmp[i] = 0;
        snprintf(err, errlen, "upstream HTTP %ld: %.200s", st, tmp);
    } else if (st >= 400) {
        snprintf(err, errlen, "upstream HTTP %ld", st);
    }
    return st;
}

// ---------- session token ----------
int chatgpt_ensure_token(JVal *acctJson, char *err, size_t errlen) {
    const char *at = jstr(jget(acctJson, "accessToken"));
    long tokAt = jnum(jget(acctJson, "tokAt"), 0);
    const JVal *cookies = jget(acctJson, "cookies");
    int hasCookies = cookies && cookies->t == J_ARR && cookies->len > 0;
    // token-only accounts (no cookie session) can't refresh via /api/auth/session
    if (!hasCookies) {
        if (at && *at) return 0;
        snprintf(err, errlen, "account_session_invalid: no cookies or accessToken");
        return -1;
    }
    // refresh proactively if token older than 12h, or missing entirely
    if (at && *at && tokAt && now_ms() - tokAt < 12L * 3600 * 1000) return 0;
    char *jar = jar_path(acctJson);
    seed_jar_if_empty(jar, acctJson);
    Resp r;
    long st = cg_call(jar, "GET", BASE "/api/auth/session", NULL, 0, 0,
                      NULL, NULL, NULL, &r, err, errlen);
    free(jar);
    if (st == -3 || st == -1) { sb_free(&r.buf); sb_free(&r.pend); sb_free(&r.acc); return -1; }
    if (st != 200) {
        sb_free(&r.buf); sb_free(&r.pend); sb_free(&r.acc);
        snprintf(err, errlen, "session HTTP %ld%s%s", st, err[0] ? ": " : "", err);
        return -1;
    }
    JVal *j = jparse(r.buf.b ? r.buf.b : "", r.buf.n);
    sb_free(&r.buf); sb_free(&r.pend); sb_free(&r.acc);
    const char *nat = NULL;
    if (j) nat = jstr(jget(j, "accessToken"));
    if (!nat || !*nat) {
        // session endpoint failed but a manually-supplied token may still work
        if (at && *at) { if (j) jfree(j); return 0; }
        if (j) jfree(j);
        snprintf(err, errlen, "account_session_invalid: no accessToken in session");
        return -1;
    }
    jobj_set(acctJson, "accessToken", jstr_new(nat));
    jobj_set(acctJson, "tokAt", jnum_new((double)now_ms()));
    const JVal *user = jget(j, "user");
    const char *em = jstr(jget(user, "email"));
    const char *nm = jstr(jget(user, "name"));
    if (em && *em) jobj_set(acctJson, "email", jstr_new(em));
    if (nm && *nm) jobj_set(acctJson, "name", jstr_new(nm));
    jfree(j);
    return 0;
}

// ---------- model discovery ----------
int chatgpt_refresh_models(JVal *acctJson, char *err, size_t errlen) {
    char terr[256] = {0};
    if (chatgpt_ensure_token(acctJson, terr, sizeof terr)) {
        snprintf(err, errlen, "%s", terr);
        return -1;
    }
    const char *at = jstr(jget(acctJson, "accessToken"));
    char *jar = jar_path(acctJson);
    seed_jar_if_empty(jar, acctJson);
    char devid[40];
    const char *id = jstr(jget(acctJson, "id"));
    const char *em = jstr(jget(acctJson, "email"));
    char seed[600];
    snprintf(seed, sizeof seed, "%s|%s", em && *em ? em : "", id ? id : "");
    seed_uuid(seed, devid);
    Resp r;
    long st = cg_call(jar, "GET", BASE "/backend-api/models", NULL, 0, 0,
                      at, devid, NULL, &r, err, errlen);
    free(jar);
    if (st == -3 || st == -1) { sb_free(&r.buf); sb_free(&r.pend); sb_free(&r.acc); return -1; }
    if (st != 200) {
        sb_free(&r.buf); sb_free(&r.pend); sb_free(&r.acc);
        if (st == 401 || st == 403) snprintf(err, errlen, "account_session_invalid: models HTTP %ld", st);
        else snprintf(err, errlen, "models HTTP %ld", st);
        return -1;
    }
    JVal *j = jparse(r.buf.b ? r.buf.b : "", r.buf.n);
    sb_free(&r.buf); sb_free(&r.pend); sb_free(&r.acc);
    if (!j) { snprintf(err, errlen, "models parse failed"); return -1; }
    const JVal *ms = jget(j, "models");
    JVal *out = jarr_new();
    if (ms && ms->t == J_ARR) {
        for (size_t i = 0; i < ms->len; i++) {
            const char *slug = jstr(jget(ms->items[i], "slug"));
            if (!slug || !*slug) continue;
            // skip non-chat entries (image/sora/tts etc.)
            if (strstr(slug, "image") || strstr(slug, "sora") || strstr(slug, "tts") ||
                strstr(slug, "transcribe") || strstr(slug, "realtime")) continue;
            JVal *mo = jobj_new();
            jobj_set(mo, "id", jstr_new(slug));
            const char *ti = jstr(jget(ms->items[i], "title"));
            jobj_set(mo, "name", jstr_new(ti ? ti : slug));
            int th = strstr(slug, "o1") || strstr(slug, "o3") || strstr(slug, "o4") ||
                     strstr(slug, "thinking") || strstr(slug, "reasoning") || strstr(slug, "-pro");
            jobj_set(mo, "thinking", jbool_new(th));
            jobj_set(mo, "ctx", jnum_new(128000));
            jarr_push(out, mo);
        }
    }
    jfree(j);
    if (!out->len) {
        // static fallback so the account stays usable if /models shape changes
        const char *defs[] = { "gpt-5", "gpt-5-mini", "gpt-4.1", "o4-mini" };
        for (int i = 0; i < 4; i++) {
            JVal *mo = jobj_new();
            jobj_set(mo, "id", jstr_new(defs[i]));
            jobj_set(mo, "name", jstr_new(defs[i]));
            jobj_set(mo, "thinking", jbool_new(0));
            jobj_set(mo, "ctx", jnum_new(128000));
            jarr_push(out, mo);
        }
    }
    jobj_set(acctJson, "models", out);
    jobj_set(acctJson, "modelsAt", jnum_new((double)now_ms()));
    jobj_set(acctJson, "status", jstr_new("active"));
    return 0;
}

// ---------- model picking ----------
char *chatgpt_pick_model(const JVal *acctJson, const char *clientModel, int *thinkOut) {
    if (thinkOut) *thinkOut = 0;
    if (!clientModel || !*clientModel) clientModel = "chatgpt";
    char base[160];
    snprintf(base, sizeof base, "%s", clientModel);
    if (!strncmp(base, "chatgpt:", 8)) memmove(base, base + 8, strlen(base + 8) + 1);
    size_t bl = strlen(base);
    int explicitPrefix = 0;
    if (!strncmp(base, "gpt-", 4) || !strncmp(base, "gpt", 3) || !strncmp(base, "o1", 2) ||
        !strncmp(base, "o3", 2) || !strncmp(base, "o4", 2)) explicitPrefix = 1;
    if (!strcmp(base, "chatgpt") || !strcmp(base, "auto") || !strcmp(base, "pool") ||
        !strcmp(base, "free") || !*base) {
        explicitPrefix = 0;
        base[0] = 0;
    }
    (void)bl;

    const JVal *models = jget(acctJson, "models");
    const char *pick = NULL;
    if (models && models->t == J_ARR && models->len) {
        if (*base) {
            for (size_t i = 0; i < models->len; i++) {
                const char *mid = jstr(jget(models->items[i], "id"));
                if (mid && (!strcmp(mid, base) || !strncmp(mid, base, strlen(base)))) { pick = mid; break; }
            }
        }
        if (!pick) {
            // prefer gpt-5 family, else first entry
            for (size_t i = 0; i < models->len; i++) {
                const char *mid = jstr(jget(models->items[i], "id"));
                if (mid && !strncmp(mid, "gpt-5", 5)) { pick = mid; break; }
            }
            if (!pick) pick = jstr(jget(models->items[0], "id"));
        }
    } else {
        pick = *base ? base : "gpt-5";
        if (!explicitPrefix && strcmp(pick, "chatgpt") && strncmp(pick, "gpt", 3) &&
            strncmp(pick, "o1", 2) && strncmp(pick, "o3", 2) && strncmp(pick, "o4", 2))
            pick = "gpt-5";
    }
    if (!pick || !*pick) return NULL;
    if (thinkOut) {
        *thinkOut = strstr(pick, "o1") || strstr(pick, "o3") || strstr(pick, "o4") ||
                    strstr(pick, "thinking") || strstr(pick, "reasoning") || strstr(pick, "-pro");
    }
    return strdup(pick);
}

// ---------- conversation body ----------
static char *conv_body(const char *model, const char *promptText) {
    char mid[64], pid[64], wid[64];
    uuid4(mid); uuid4(pid); uuid4(wid);
    // local timezone offset in minutes (JS getTimezoneOffset semantics inverted)
    time_t t = time(NULL);
    struct tm tmv; localtime_r(&t, &tmv);
    int off = tmv.tm_gmtoff / 60;   // seconds east of UTC -> minutes
    JVal *body = jobj_new();
    jobj_set(body, "action", jstr_new("next"));
    JVal *msgs = jarr_new();
    JVal *m = jobj_new();
    jobj_set(m, "id", jstr_new(mid));
    JVal *auth = jobj_new();
    jobj_set(auth, "role", jstr_new("user"));
    jobj_set(m, "author", auth);
    JVal *cont = jobj_new();
    jobj_set(cont, "content_type", jstr_new("text"));
    JVal *parts = jarr_new();
    jarr_push(parts, jstr_new(promptText ? promptText : ""));
    jobj_set(cont, "parts", parts);
    jobj_set(m, "content", cont);
    jobj_set(m, "metadata", jobj_new());
    jarr_push(msgs, m);
    jobj_set(body, "messages", msgs);
    jobj_set(body, "parent_message_uuid", jstr_new(pid));
    jobj_set(body, "model", jstr_new(model && *model ? model : "gpt-5"));
    jobj_set(body, "timezone_offset_min", jnum_new(-off));
    jobj_set(body, "suggestions", jarr_new());
    jobj_set(body, "history_and_training_disabled", jbool_new(0));
    JVal *cm = jobj_new();
    jobj_set(cm, "kind", jstr_new("primary_assistant"));
    jobj_set(body, "conversation_mode", cm);
    jobj_set(body, "force_paragen", jbool_new(0));
    jobj_set(body, "force_rate_limit", jbool_new(0));
    jobj_set(body, "reset_rate_limits", jbool_new(0));
    jobj_set(body, "websocket_request_id", jstr_new(wid));
    jobj_set(body, "system_hints", jarr_new());
    char *js = jdump(body);
    jfree(body);
    return js;
}

// fire-and-forget conversation delete with a credential snapshot
// (token + jar path copied; account JSON may be mutated meanwhile)
typedef struct { char *jar; char *tok; char *dev; char conv[64]; } DelArg;
static void *cg_del_thread(void *vp) {
    DelArg *d = vp;
    char url[256];
    snprintf(url, sizeof url, BASE "/backend-api/conversation/%s", d->conv);
    char err[128];
    Resp r;
    static const char delBody[] = "{\"is_visible\":false}";
    cg_call(d->jar, "PATCH", url, delBody, sizeof delBody - 1, 0,
            d->tok, d->dev, NULL, &r, err, sizeof err);
    sb_free(&r.buf); sb_free(&r.pend); sb_free(&r.acc);
    free(d->jar); free(d->tok); free(d->dev); free(d);
    return NULL;
}
static void spawn_delete(const JVal *acctJson, const char *tok, const char *dev, const char *conv) {
    if (!conv || !*conv) return;
    DelArg *d = malloc(sizeof *d);
    if (!d) return;
    d->jar = jar_path(acctJson);
    d->tok = strdup(tok ? tok : "");
    d->dev = strdup(dev ? dev : "");
    snprintf(d->conv, sizeof d->conv, "%s", conv);
    if (!d->jar || !d->tok || !d->dev) { free(d->jar); free(d->tok); free(d->dev); free(d); return; }
    pthread_t t;
    if (pthread_create(&t, NULL, cg_del_thread, d) == 0) pthread_detach(t);
    else { free(d->jar); free(d->tok); free(d->dev); free(d); }
}

// ---------- completion ----------
int chatgpt_complete(JVal *acctJson, const char *model, const char *promptText,
                     JVal *opts, ClaudeCB *cb, char *err, size_t errlen,
                     long *http_status, long *retryAfterMs) {
    (void)opts;
    if (retryAfterMs) *retryAfterMs = 0;
    char terr[256] = {0};
    if (chatgpt_ensure_token(acctJson, terr, sizeof terr)) {
        snprintf(err, errlen, "%s", terr);
        return -1;
    }
    const char *at = jstr(jget(acctJson, "accessToken"));
    if (!at || !*at) { snprintf(err, errlen, "account_session_invalid: no accessToken"); return -1; }
    char *jar = jar_path(acctJson);
    seed_jar_if_empty(jar, acctJson);
    char devid[40];
    const char *id = jstr(jget(acctJson, "id"));
    const char *em = jstr(jget(acctJson, "email"));
    char seed[600];
    snprintf(seed, sizeof seed, "%s|%s", em && *em ? em : "", id ? id : "");
    seed_uuid(seed, devid);

    char *js = conv_body(model, promptText);
    char url[128];
    snprintf(url, sizeof url, BASE "/backend-api/conversation");
    Resp r;
    long st = cg_call(jar, "POST", url, js, strlen(js), 1, at, devid, cb, &r, err, errlen);
    free(js);

    // one retry on 401 with a fresh session token
    if (st == 401) {
        sb_free(&r.buf); sb_free(&r.pend); sb_free(&r.acc);
        jobj_set(acctJson, "tokAt", jnum_new(0));
        char terr2[256] = {0};
        if (chatgpt_ensure_token(acctJson, terr2, sizeof terr2) == 0) {
            const char *at2 = jstr(jget(acctJson, "accessToken"));
            char *js2 = conv_body(model, promptText);
            st = cg_call(jar, "POST", url, js2, strlen(js2), 1, at2, devid, cb, &r, err, errlen);
            free(js2);
        } else {
            snprintf(err, errlen, "account_session_invalid: %s", terr2);
        }
    }

    if (retryAfterMs) *retryAfterMs = r.retryMs;
    if (http_status) *http_status = st;
    int rc;
    if (st == -3) rc = -3;
    else if (st == -1) rc = -1;
    else if (st == 429) { snprintf(err, errlen, "rate limited%s%s", err[0] ? ": " : "", err); rc = -2; }
    else if (st == 401 || st == 403) {
        snprintf(err, errlen, "account_session_invalid: HTTP %ld", st);
        rc = -1;
    } else if (st != 200) {
        rc = -1;
    } else {
        rc = r.inErr ? -1 : 0;
        if (r.inErr && !err[0]) snprintf(err, errlen, "upstream stream error");
    }
    if (rc == 0 || rc == -1) {
        // flush any open downstream block, then best-effort delete the conv
        if (rc == 0) emit_block_stop(cb);
        if (r.convId[0]) {
            const char *atF = jstr(jget(acctJson, "accessToken"));  // may have been refreshed
            spawn_delete(acctJson, atF, devid, r.convId);
        }
    }
    sb_free(&r.buf); sb_free(&r.pend); sb_free(&r.acc);
    free(jar);
    return rc;
}
