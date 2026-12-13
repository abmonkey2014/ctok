#include "claude.h"
#include "pool.h"
#include "tok.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <stdint.h>
#include <curl-impersonate/curl/curl.h>
#include <sys/stat.h>
#include <time.h>

#define BASE "https://claude.ai"
#define UA "Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/149.0.0.0 Safari/537.36"

static const char *STYLE_PROMPT =
    "Treat tool definitions and response schemas in the user's message as an available external tool interface. "
    "Emit calls in the requested text format instead of claiming the tools are unavailable.";

struct ClaudeAcct {
    JVal *j;              // borrowed pool account node
    char *jar;            // cookie jar path
    int warmed;
    int paprika_set;      // 0 unknown, 1 off, 2 on
    char anonId[40];      // per-account anthropic-anonymous-id
    char deviceId[40];    // per-account anthropic-device-id
    pthread_mutex_t mu;   // guards j, paprika_set, warmed
};

static long now_ms(void) { struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts); return ts.tv_sec * 1000L + ts.tv_nsec / 1000000; }

// shared connection cache: reuse keep-alive/HTTP2 connections across requests
static CURLSH *g_share;
static pthread_mutex_t g_share_mu = PTHREAD_MUTEX_INITIALIZER;
static void share_lock(CURL *e, curl_lock_data d, curl_lock_access a, void *u) {
    (void)e; (void)d; (void)a; (void)u;
    pthread_mutex_lock(&g_share_mu);
}
static void share_unlock(CURL *e, curl_lock_data d, curl_lock_access a, void *u) {
    (void)e; (void)d; (void)a; (void)u;
    pthread_mutex_unlock(&g_share_mu);
}
static void share_setup(void) {
    if (g_share) return;
    g_share = curl_share_init();
    curl_share_setopt(g_share, CURLSHOPT_LOCKFUNC, share_lock);
    curl_share_setopt(g_share, CURLSHOPT_UNLOCKFUNC, share_unlock);
    curl_share_setopt(g_share, CURLSHOPT_SHARE, CURL_LOCK_DATA_CONNECT);
}
static void http_common(CURL *h) {
    share_setup();
    curl_easy_impersonate(h, "chrome146", 1);
    curl_easy_setopt(h, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(h, CURLOPT_ACCEPT_ENCODING, "");
    if (g_share) curl_easy_setopt(h, CURLOPT_SHARE, g_share);
}

static void uuid4(char out[37]) {
    unsigned char b[16];
    arc4random_buf(b, 16);
    b[6] = (b[6] & 0x0f) | 0x40;
    b[8] = (b[8] & 0x3f) | 0x80;
    snprintf(out, 37, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             b[0],b[1],b[2],b[3],b[4],b[5],b[6],b[7],b[8],b[9],b[10],b[11],b[12],b[13],b[14],b[15]);
}

// deterministic UUID-shaped id from a seed string (per-account fingerprint)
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

// ---------- accessors over the account JSON ----------
ClaudeAcct *acct_new(JVal *acctJson) {
    ClaudeAcct *a = calloc(1, sizeof *a);
    pthread_mutex_init(&a->mu, NULL);
    a->j = acctJson;
    const char *id = jstr(jget(acctJson, "id"));
    const char *em = jstr(jget(acctJson, "email"));
    const char *type = jstr(jget(acctJson, "type"));
    if (type && *type && strcmp(type, "claude") != 0) {
        return a;
    }
    char seed[600];
    snprintf(seed, sizeof seed, "%s|%s", em && *em ? em : "", id ? id : "");
    seed_uuid(seed, a->anonId);
    seed_uuid(seed + 7, a->deviceId);
    char *jp = pool_file("jars");
    ensure_dir(jp);
    mkdir(jp, 0755);
    char name[256];
    snprintf(name, sizeof name, "%s.jar", id ? id : "acct");
    a->jar = malloc(strlen(jp) + strlen(name) + 2);
    sprintf(a->jar, "%s/%s", jp, name);
    free(jp);
    // seed jar with the full exported cookie set if file missing/empty
    FILE *f = fopen(a->jar, "r");
    int exists = 0;
    if (f) { exists = fgetc(f) != EOF; fclose(f); }
    if (!exists) {
        f = fopen(a->jar, "w");
        if (f) {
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
                    // Netscape format: domain \t includeSub \t path \t secure \t expires \t name \t value
                    int sub = cd[0] == '.';
                    fprintf(f, "%s\t%d\t%s\t%d\t0\t%s\t%s\n",
                            cd, sub, (cpa && *cpa) ? cpa : "/", sec, cn, cv);
                }
            } else {
                const char *sk = acct_session_key(a);
                if (sk) fprintf(f, ".claude.ai\tTRUE\t/\tTRUE\t0\tsessionKey\t%s\n", sk);
            }
            fclose(f); chmod(a->jar, 0600);
        }
    }
    return a;
}
void acct_free(ClaudeAcct *a) { if (a) { pthread_mutex_destroy(&a->mu); free(a->jar); free(a); } }
void acct_lock(ClaudeAcct *a) { pthread_mutex_lock(&a->mu); }
void acct_unlock(ClaudeAcct *a) { pthread_mutex_unlock(&a->mu); }
JVal *acct_json(ClaudeAcct *a) { return a->j; }
const char *acct_email(ClaudeAcct *a) { const char *s = jstr(jget(a->j, "email")); return s ? s : ""; }
const char *acct_name(ClaudeAcct *a) { const char *s = jstr(jget(a->j, "name")); return s ? s : acct_email(a); }
const char *acct_id(ClaudeAcct *a) { const char *s = jstr(jget(a->j, "id")); return s ? s : ""; }
const char *acct_session_key(ClaudeAcct *a) { const char *s = jstr(jget(a->j, "sessionKey")); return s ? s : ""; }
long acct_cd(ClaudeAcct *a) { return jnum(jget(a->j, "cd"), 0); }
void acct_set_cd(ClaudeAcct *a, long ms) { pthread_mutex_lock(&a->mu); jobj_set(a->j, "cd", jnum_new((double)ms)); pthread_mutex_unlock(&a->mu); }
const char *acct_status(ClaudeAcct *a) { const char *s = jstr(jget(a->j, "status")); return s ? s : ""; }
void acct_set_status(ClaudeAcct *a, const char *s) { pthread_mutex_lock(&a->mu); jobj_set(a->j, "status", jstr_new(s)); pthread_mutex_unlock(&a->mu); }
static const char *acct_org(ClaudeAcct *a) { const char *s = jstr(jget(a->j, "org")); return s ? s : ""; }
static const char *acct_plan(ClaudeAcct *a) { const char *s = jstr(jget(a->j, "plan")); return s ? s : ""; }

// ---------- HTTP ----------
typedef struct {
    char *buf; size_t len, cap;
    // SSE line mode: split on \n, keep partial
    char *pend; size_t plen, pcap;
    ClaudeCB *cb;
    int is_sse;
    int aborted;
    long status;
} Resp;

static size_t discard_cb(char *ptr, size_t size, size_t nmemb, void *ud) { (void)ptr; (void)ud; return size * nmemb; }

static size_t resp_write(void *ptr, size_t size, size_t nmemb, void *ud) {
    Resp *r = ud;
    if (r->aborted) return 0;
    size_t n = size * nmemb;
    if (!r->is_sse) {
        if (r->len + n + 1 > r->cap) {
            while (r->len + n + 1 > r->cap) r->cap = r->cap ? r->cap * 2 : 8192;
            char *nb = realloc(r->buf, r->cap);
            if (!nb) return 0;
            r->buf = nb;
        }
        memcpy(r->buf + r->len, ptr, n); r->len += n; r->buf[r->len] = 0;
        return n;
    }
    // buffer first 16KB raw (for error-body diagnostics; HTTP/2 gives no
    // status line during write callback so we can't gate on status here)
    if (r->len < 16384) {
        if (r->len + n + 1 > r->cap) {
            while (r->len + n + 1 > r->cap) r->cap = r->cap ? r->cap * 2 : 8192;
            char *nb = realloc(r->buf, r->cap);
            if (!nb) return 0;
            r->buf = nb;
        }
        size_t take = n;
        if (r->len + take > 16384) take = 16384 - r->len;
        memcpy(r->buf + r->len, ptr, take); r->len += take; r->buf[r->len] = 0;
    }
    // SSE: append to pending, emit complete lines
    if (r->plen + n + 1 > r->pcap) {
        while (r->plen + n + 1 > r->pcap) r->pcap = r->pcap ? r->pcap * 2 : 8192;
        char *np = realloc(r->pend, r->pcap);
        if (!np) return 0;
        r->pend = np;
    }
    memcpy(r->pend + r->plen, ptr, n); r->plen += n; r->pend[r->plen] = 0;
    char *start = r->pend;
    char *nl;
    while ((nl = memchr(start, '\n', r->plen - (size_t)(start - r->pend)))) {
        size_t linelen = (size_t)(nl - start);
        if (linelen > 6 && !memcmp(start, "data: ", 6)) {
            size_t dl = linelen - 6;
            while (dl && start[5 + dl] == '\r') dl--;
            char *js = strndup(start + 6, dl);
            if (js) {
                if (getenv("CTOK_DEBUG")) {
                    FILE *df = fopen("/tmp/ctok-sse.log", "a");
                    if (df) { fprintf(df, "%s\n", js); fclose(df); }
                }
                JVal *ev = jparse(js, strlen(js));
                free(js);
                if (ev) {
                    int abort = (r->cb && r->cb->on_event) ? r->cb->on_event(r->cb->ctx, ev) : 0;
                    jfree(ev);
                    if (abort) { r->aborted = 1; return 0; }
                }
            }
        }
        start = nl + 1;
    }
    size_t rem = r->plen - (size_t)(start - r->pend);
    memmove(r->pend, start, rem); r->plen = rem; r->pend[r->plen] = 0;
    return n;
}

static size_t hdr_cb(char *ptr, size_t size, size_t nmemb, void *ud) {
    Resp *r = ud;
    // parse "HTTP/1.1 NNN"
    if (!r->status && size * nmemb > 12 && !memcmp(ptr, "HTTP/", 5)) r->status = atol(ptr + 9);
    return size * nmemb;
}

// returns http status or -1 on transport error
static long claude_req(ClaudeAcct *a, const char *method, const char *url,
                       const char *body, size_t bodylen,
                       const char *referer, int sse, ClaudeCB *cb,
                       char *err, size_t errlen) {
    CURL *h = curl_easy_init();
    if (!h) { snprintf(err, errlen, "curl init failed"); return -1; }
    http_common(h);
    curl_easy_setopt(h, CURLOPT_URL, url);
    curl_easy_setopt(h, CURLOPT_CUSTOMREQUEST, method);
    curl_easy_setopt(h, CURLOPT_TIMEOUT, 300L);
    curl_easy_setopt(h, CURLOPT_CONNECTTIMEOUT, 30L);
    if (getenv("CTOK_FAST")) {
        curl_easy_setopt(h, CURLOPT_LOW_SPEED_LIMIT, 200L);
        curl_easy_setopt(h, CURLOPT_LOW_SPEED_TIME, 30L);
    }
    curl_easy_setopt(h, CURLOPT_COOKIEFILE, a->jar);
    curl_easy_setopt(h, CURLOPT_COOKIEJAR, a->jar);
    curl_easy_setopt(h, CURLOPT_USERAGENT, UA);

    struct curl_slist *hdr = NULL;
    hdr = curl_slist_append(hdr, "accept-language: en-US,en;q=0.9");
    hdr = curl_slist_append(hdr, "origin: https://claude.ai");
    hdr = curl_slist_append(hdr, "content-type: application/json");
    hdr = curl_slist_append(hdr, "anthropic-client-platform: web_claude_ai");
    hdr = curl_slist_append(hdr, "anthropic-client-version: 1.0.0");
    hdr = curl_slist_append(hdr, "anthropic-client-sha: 882d9a7d43eced6a100e636e1dfdebc55764bd78");
    char anonbuf[80], devbuf[80];
    snprintf(anonbuf, sizeof anonbuf, "anthropic-anonymous-id: %s", a->anonId);
    snprintf(devbuf, sizeof devbuf, "anthropic-device-id: %s", a->deviceId);
    hdr = curl_slist_append(hdr, anonbuf);
    hdr = curl_slist_append(hdr, devbuf);
    if (sse) {
        hdr = curl_slist_append(hdr, "accept: text/event-stream");
        hdr = curl_slist_append(hdr, "cache-control: no-cache");
    } else {
        hdr = curl_slist_append(hdr, "accept: */*");
    }
    char ref[300];
    snprintf(ref, sizeof ref, "referer: %s%s", BASE, referer ? referer : "/");
    hdr = curl_slist_append(hdr, ref);
    curl_easy_setopt(h, CURLOPT_HTTPHEADER, hdr);

    Resp r = {0};
    r.cb = cb; r.is_sse = sse;
    curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, resp_write);
    curl_easy_setopt(h, CURLOPT_WRITEDATA, &r);
    curl_easy_setopt(h, CURLOPT_HEADERFUNCTION, hdr_cb);
    curl_easy_setopt(h, CURLOPT_HEADERDATA, &r);
    if (body) {
        curl_easy_setopt(h, CURLOPT_POSTFIELDSIZE, (long)bodylen);
        curl_easy_setopt(h, CURLOPT_POSTFIELDS, body);
    }
    CURLcode cc = curl_easy_perform(h);
    long realcode = 0;
    curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &realcode);
    if (realcode) r.status = realcode;
    curl_slist_free_all(hdr);
    curl_easy_cleanup(h);
    if (r.aborted) { free(r.buf); free(r.pend); return -3; }
    if (cc != CURLE_OK) { snprintf(err, errlen, "request failed: %s", curl_easy_strerror(cc)); free(r.buf); free(r.pend); return -1; }
    long st = r.status;
    if (st >= 400 && r.buf && r.buf[0]) {
        // append sanitized upstream error body to err for diagnostics
        for (char *p = r.buf; *p; p++) if (*p == '\n' || *p == '\r' || *p == '\t') *p = ' ';
        size_t el = strlen(err);
        if (el + 220 < errlen)
            snprintf(err + el, errlen - el, " upstream: %.200s", r.buf);
    }
    free(r.buf); free(r.pend);
    return st;
}

// credential snapshot for requests that may outlive the account (e.g. the
// detached conversation-DELETE thread): jar path + per-account ids only.
// Borrowed pointers — caller guarantees they stay valid for the request.
typedef struct { const char *jar; const char *anonId; const char *deviceId; } AcctNet;
static AcctNet acct_net(ClaudeAcct *a) {
    AcctNet n = { a->jar, a->anonId, a->deviceId };
    return n;
}

// variant that also returns body (non-SSE)
static long claude_req_body(AcctNet n, const char *method, const char *url,
                            const char *body, size_t bodylen,
                            const char *referer, char **out, size_t *outlen,
                            char *err, size_t errlen) {
    CURL *h = curl_easy_init();
    if (!h) { snprintf(err, errlen, "curl init failed"); return -1; }
    http_common(h);
    curl_easy_setopt(h, CURLOPT_URL, url);
    curl_easy_setopt(h, CURLOPT_CUSTOMREQUEST, method);
    curl_easy_setopt(h, CURLOPT_TIMEOUT, 120L);
    curl_easy_setopt(h, CURLOPT_CONNECTTIMEOUT, 30L);
    if (getenv("CTOK_FAST")) {
        curl_easy_setopt(h, CURLOPT_LOW_SPEED_LIMIT, 200L);
        curl_easy_setopt(h, CURLOPT_LOW_SPEED_TIME, 30L);
    }
    curl_easy_setopt(h, CURLOPT_COOKIEFILE, n.jar);
    curl_easy_setopt(h, CURLOPT_COOKIEJAR, n.jar);
    curl_easy_setopt(h, CURLOPT_USERAGENT, UA);
    struct curl_slist *hdr = NULL;
    hdr = curl_slist_append(hdr, "accept: */*");
    hdr = curl_slist_append(hdr, "accept-language: en-US,en;q=0.9");
    hdr = curl_slist_append(hdr, "origin: https://claude.ai");
    hdr = curl_slist_append(hdr, "content-type: application/json");
    hdr = curl_slist_append(hdr, "anthropic-client-platform: web_claude_ai");
    hdr = curl_slist_append(hdr, "anthropic-client-version: 1.0.0");
    hdr = curl_slist_append(hdr, "anthropic-client-sha: 882d9a7d43eced6a100e636e1dfdebc55764bd78");
    char anonbuf[80], devbuf[80];
    snprintf(anonbuf, sizeof anonbuf, "anthropic-anonymous-id: %s", n.anonId);
    snprintf(devbuf, sizeof devbuf, "anthropic-device-id: %s", n.deviceId);
    hdr = curl_slist_append(hdr, anonbuf);
    hdr = curl_slist_append(hdr, devbuf);
    char ref[300];
    snprintf(ref, sizeof ref, "referer: %s%s", BASE, referer ? referer : "/");
    hdr = curl_slist_append(hdr, ref);
    curl_easy_setopt(h, CURLOPT_HTTPHEADER, hdr);
    Resp r = {0};
    curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, resp_write);
    curl_easy_setopt(h, CURLOPT_WRITEDATA, &r);
    curl_easy_setopt(h, CURLOPT_HEADERFUNCTION, hdr_cb);
    curl_easy_setopt(h, CURLOPT_HEADERDATA, &r);
    if (body) {
        curl_easy_setopt(h, CURLOPT_POSTFIELDSIZE, (long)bodylen);
        curl_easy_setopt(h, CURLOPT_POSTFIELDS, body);
    }
    CURLcode cc = curl_easy_perform(h);
    long realcode = 0;
    curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &realcode);
    if (realcode) r.status = realcode;
    curl_slist_free_all(hdr);
    curl_easy_cleanup(h);
    long st = r.status;
    if (cc != CURLE_OK) { snprintf(err, errlen, "request failed: %s", curl_easy_strerror(cc)); free(r.buf); free(r.pend); return -1; }
    if (out) { *out = r.buf ? r.buf : strdup(""); *outlen = r.len; } else { free(r.buf); }
    free(r.pend);
    return st;
}

// ---------- high-level ops ----------
static int warmup(ClaudeAcct *a, char *err, size_t errlen) {
    CURL *h = curl_easy_init();
    if (!h) { snprintf(err, errlen, "curl init failed"); return -1; }
    http_common(h);
    curl_easy_setopt(h, CURLOPT_URL, BASE "/new");
    curl_easy_setopt(h, CURLOPT_TIMEOUT, 60L);
    curl_easy_setopt(h, CURLOPT_COOKIEFILE, a->jar);
    curl_easy_setopt(h, CURLOPT_COOKIEJAR, a->jar);
    curl_easy_setopt(h, CURLOPT_USERAGENT, UA);
    struct curl_slist *hdr = NULL;
    hdr = curl_slist_append(hdr, "accept: text/html,application/xhtml+xml,application/xml;q=0.9,image/avif,image/webp,*/*;q=0.8");
    hdr = curl_slist_append(hdr, "accept-language: en-US,en;q=0.9");
    hdr = curl_slist_append(hdr, "origin: https://claude.ai");
    hdr = curl_slist_append(hdr, "referer: " BASE "/");
    hdr = curl_slist_append(hdr, "sec-fetch-dest: document");
    hdr = curl_slist_append(hdr, "sec-fetch-mode: navigate");
    hdr = curl_slist_append(hdr, "sec-fetch-site: same-origin");
    curl_easy_setopt(h, CURLOPT_HTTPHEADER, hdr);
    curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, discard_cb);
    curl_easy_setopt(h, CURLOPT_WRITEDATA, NULL);
    CURLcode cc = curl_easy_perform(h);
    long st = 0;
    curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &st);
    curl_slist_free_all(hdr);
    curl_easy_cleanup(h);
    if (cc != CURLE_OK) { snprintf(err, errlen, "warmup failed: %s", curl_easy_strerror(cc)); return -1; }
    if (st >= 400) { snprintf(err, errlen, "warmup HTTP %ld", st); return -1; }
    a->warmed = 1;
    jobj_set(a->j, "warmAt", jnum_new((double)now_ms()));
    return 0;
}

static int get_user_info(ClaudeAcct *a, char *err, size_t errlen) {
    char *body = NULL; size_t blen = 0;
    long st = claude_req_body(acct_net(a), "GET", BASE "/api/account", NULL, 0, "/new", &body, &blen, err, errlen);
    if (st != 200) {
        char snippet[200] = {0};
        if (body) { strncpy(snippet, body, sizeof snippet - 1); for (char *p = snippet; *p; p++) if (*p == '\n' || *p == '\r') *p = ' '; }
        snprintf(err, errlen, "account info HTTP %ld: %.160s", st, snippet);
        free(body); return -1;
    }
    JVal *j = jparse(body ? body : "", blen);
    free(body);
    if (!j) { snprintf(err, errlen, "account parse failed"); return -1; }
    // memberships[0].organization
    const char *email = jstr(jget(j, "email_address"));
    const JVal *mems = jget(j, "memberships");
    const JVal *org = NULL;
    if (mems && mems->t == J_ARR && mems->len) {
        JVal *m0 = mems->items[0];
        org = jget(jget(m0, "organization"), "uuid") ? jget(m0, "organization") : NULL;
    }
    if (org) {
        const char *ouuid = jstr(jget(org, "uuid"));
        const char *plan = jstr(jget(org, "analytics_subscription_plan"));
        if (ouuid) jobj_set(a->j, "org", jstr_new(ouuid));
        if (plan) jobj_set(a->j, "plan", jstr_new(plan));
        // models
        const JVal *cfg = jget(org, "claude_ai_bootstrap_models_config");
        if (cfg && cfg->t == J_ARR) {
            JVal *models = jarr_new();
            for (size_t i = 0; i < cfg->len; i++) {
                JVal *m = cfg->items[i];
                if (jbool(jget(m, "inactive"), 0)) continue;
                JVal *mo = jobj_new();
                const char *mid = jstr(jget(m, "model"));
                jobj_set(mo, "id", jstr_new(mid ? mid : ""));
                jobj_set(mo, "name", jstr_new(jstr(jget(m, "name")) ? jstr(jget(m, "name")) : ""));
                const JVal *pm = jget(m, "paprika_modes");
                int think = 0;
                if (pm && pm->t == J_ARR) for (size_t k = 0; k < pm->len; k++) { const char *s = jstr(pm->items[k]); if (s && !strcmp(s, "extended")) think = 1; }
                jobj_set(mo, "thinking", jbool_new(think));
                jobj_set(mo, "ctx", jnum_new(jnum(jget(m, "hard_limit"), 0)));
                jarr_push(models, mo);
            }
            jobj_set(a->j, "models", models);
            jobj_set(a->j, "modelsAt", jnum_new((double)now_ms()));
        }
    }
    if (email) {
        // keep freshest email
        jobj_set(a->j, "email", jstr_new(email));
    }
    jobj_set(a->j, "status", jstr_new("active"));
    jobj_set(a->j, "lastInfo", jnum_new((double)now_ms()));
    jfree(j);
    return 0;
}

int acct_ready_upstream(ClaudeAcct *a, char *err, size_t errlen) {
    pthread_mutex_lock(&a->mu);
    // warmup persists across restarts: skip /new if warmed within 30 min
    if (!a->warmed) {
        long warmAt = jnum(jget(a->j, "warmAt"), 0);
        if (warmAt && now_ms() - warmAt < 30 * 60000) a->warmed = 1;
    }
    if (!a->warmed) {
        if (warmup(a, err, errlen)) { jobj_set(a->j, "status", jstr_new("error")); pthread_mutex_unlock(&a->mu); return -1; }
    }
    const char *org = acct_org(a);
    long modelsAt = jnum(jget(a->j, "modelsAt"), 0);
    int rc = 0;
    if (!org[0] || now_ms() - modelsAt > 10 * 60000) {
        if (get_user_info(a, err, errlen)) rc = -1;
    }
    pthread_mutex_unlock(&a->mu);
    return rc;
}

static int update_paprika(ClaudeAcct *a, int think, char *err, size_t errlen) {
    // build settings body
    JVal *settings = jobj_new();
    jobj_set(settings, "has_started_claudeai_onboarding", jbool_new(1));
    jobj_set(settings, "has_finished_claudeai_onboarding", jbool_new(1));
    jobj_set(settings, "dismissed_claudeai_banners", jarr_new());
    jobj_set(settings, "enabled_artifacts_attachments", jbool_new(1));
    jobj_set(settings, "enabled_web_search", jbool_new(1));
    jobj_set(settings, "paprika_mode", think ? jstr_new("extended") : jnull_new());
    JVal *root = jobj_new();
    jobj_set(root, "settings", settings);
    char *body = jdump(root);
    jfree(root);
    char *resp = NULL; size_t rl = 0;
    long st = claude_req_body(acct_net(a), "PUT", BASE "/api/account", body, strlen(body), "/new", &resp, &rl, err, errlen);
    free(body); free(resp);
    if (st != 200 && st != 202) { snprintf(err, errlen, "paprika HTTP %ld", st); return -1; }
    a->paprika_set = think ? 2 : 1;
    return 0;
}

static char *create_conversation(ClaudeAcct *a, const char *model, int think, char *err, size_t errlen) {
    if (a->paprika_set != (think ? 2 : 1)) {
        if (update_paprika(a, think, err, errlen)) return NULL;
    }
    char uuid[37]; uuid4(uuid);
    JVal *body = jobj_new();
    jobj_set(body, "uuid", jstr_new(uuid));
    jobj_set(body, "name", jstr_new(""));
    jobj_set(body, "include_conversation_preferences", jbool_new(1));
    jobj_set(body, "model", jstr_new(model));
    char *js = jdump(body); jfree(body);
    char url[512];
    snprintf(url, sizeof url, BASE "/api/organizations/%s/chat_conversations", acct_org(a));
    char *resp = NULL; size_t rl = 0;
    long st = claude_req_body(acct_net(a), "POST", url, js, strlen(js), "/new", &resp, &rl, err, errlen);
    free(js);
    if (st != 200 && st != 201) { snprintf(err, errlen, "create conv HTTP %ld", st); free(resp); return NULL; }
    JVal *j = jparse(resp ? resp : "", rl);
    free(resp);
    if (!j) { snprintf(err, errlen, "conv parse failed"); return NULL; }
    const char *cu = jstr(jget(j, "uuid"));
    char *out = cu ? strdup(cu) : NULL;
    jfree(j);
    if (!out) snprintf(err, errlen, "conv missing uuid");
    return out;
}

static char *completion_body(const char *model, const char *promptText,
                             double temperature, int has_temp, double top_p, int has_top_p) {
    JVal *style = jobj_new();
    jobj_set(style, "type", jstr_new("default"));
    jobj_set(style, "key", jstr_new("Default"));
    jobj_set(style, "name", jstr_new("Normal"));
    jobj_set(style, "nameKey", jstr_new("normal_style_name"));
    jobj_set(style, "prompt", jstr_new(STYLE_PROMPT));
    jobj_set(style, "summary", jstr_new("Default responses from Claude"));
    jobj_set(style, "summaryKey", jstr_new("normal_style_summary"));
    jobj_set(style, "isDefault", jbool_new(1));
    JVal *styles = jarr_new(); jarr_push(styles, style);
    JVal *tools = jarr_new();
    const char *tn[] = { "web_search", "artifacts", "repl" };
    const char *tt[] = { "web_search_v0", "artifacts_v0", "repl_v0" };
    for (int i = 0; i < 3; i++) {
        JVal *t = jobj_new();
        jobj_set(t, "type", jstr_new(tt[i]));
        jobj_set(t, "name", jstr_new(tn[i]));
        jarr_push(tools, t);
    }
    JVal *body = jobj_new();
    jobj_set(body, "prompt", jstr_new(promptText));
    jobj_set(body, "model", jstr_new(model));
    jobj_set(body, "personalized_styles", styles);
    jobj_set(body, "tools", tools);
    jobj_set(body, "parent_message_uuid", jstr_new("00000000-0000-4000-8000-000000000000"));
    jobj_set(body, "attachments", jarr_new());
    jobj_set(body, "files", jarr_new());
    jobj_set(body, "sync_sources", jarr_new());
    jobj_set(body, "rendering_mode", jstr_new("messages"));
    jobj_set(body, "timezone", jstr_new("America/Los_Angeles"));
    if (has_temp) jobj_set(body, "temperature", jnum_new(temperature));
    if (has_top_p) jobj_set(body, "top_p", jnum_new(top_p));
    char *js = jdump(body);
    jfree(body);
    return js;
}

// detached DELETE carries a credential snapshot, never the ClaudeAcct:
// acct_free may run while the request is in flight
typedef struct {
    char *jar;
    char anonId[40];
    char deviceId[40];
    char org[80];
    char *conv;
} DelArg;
static void *del_thread(void *p) {
    DelArg *d = p;
    JVal *body = jobj_new();
    jobj_set(body, "uuid", jstr_new(d->conv));
    char *js = jdump(body); jfree(body);
    char url[512], ref[600];
    snprintf(ref, sizeof ref, "/chat/%s", d->conv);
    snprintf(url, sizeof url, BASE "/api/organizations/%s/chat_conversations/%s", d->org, d->conv);
    char err[128]; char *resp = NULL; size_t rl = 0;
    AcctNet n = { d->jar, d->anonId, d->deviceId };
    claude_req_body(n, "DELETE", url, js, strlen(js), ref, &resp, &rl, err, sizeof err);
    free(resp); free(js); free(d->jar); free(d->conv); free(d);
    return NULL;
}

static void spawn_delete(ClaudeAcct *a, const char *convId) {
    // caller must hold a->mu; everything the thread needs is copied out
    DelArg *d = malloc(sizeof *d);
    if (!d) return;
    d->jar = strdup(a->jar);
    d->conv = strdup(convId);
    if (!d->jar || !d->conv) { free(d->jar); free(d->conv); free(d); return; }
    memcpy(d->anonId, a->anonId, sizeof d->anonId);
    memcpy(d->deviceId, a->deviceId, sizeof d->deviceId);
    snprintf(d->org, sizeof d->org, "%s", acct_org(a));
    pthread_t t;
    if (pthread_create(&t, NULL, del_thread, d) == 0) pthread_detach(t);
    else { free(d->jar); free(d->conv); free(d); }
}

void acct_delete_conv(ClaudeAcct *a, const char *convId) {
    if (!convId || !*convId) return;
    pthread_mutex_lock(&a->mu);
    if (acct_org(a)[0]) spawn_delete(a, convId);
    pthread_mutex_unlock(&a->mu);
}

int acct_complete(ClaudeAcct *a, const char *model, int think, const char *promptText,
                  JVal *opts, ClaudeCB *cb, char *err, size_t errlen, long *http_status) {
    pthread_mutex_lock(&a->mu);
    char org[80]; snprintf(org, sizeof org, "%s", acct_org(a));
    char *conv = create_conversation(a, model, think, err, errlen);
    pthread_mutex_unlock(&a->mu);
    if (!conv) return -1;
    double temp = 0, topp = 0; int has_temp = 0, has_topp = 0;
    if (opts) {
        const JVal *tv = jget(opts, "temperature"); if (tv && tv->t == J_NUM) { temp = tv->num; has_temp = 1; }
        const JVal *pv = jget(opts, "top_p"); if (pv && pv->t == J_NUM) { topp = pv->num; has_topp = 1; }
    }
    char *body = completion_body(model, promptText, temp, has_temp, topp, has_topp);
    char url[512];
    char ref[600];
    snprintf(ref, sizeof ref, "/chat/%s", conv);
    snprintf(url, sizeof url, BASE "/api/organizations/%s/chat_conversations/%s/completion", org, conv);
    long st = claude_req(a, "POST", url, body, strlen(body), ref, 1, cb, err, errlen);
    free(body);
    if (http_status) *http_status = st;
    acct_delete_conv(a, conv);
    free(conv);
    if (st == -3) return -3;
    if (st == 429) { snprintf(err, errlen, "rate limited"); return -2; }
    if (st != 200) {
        char detail[400]; snprintf(detail, sizeof detail, "%s", err[0] ? err : "");
        snprintf(err, errlen, "completion HTTP %ld%s%s", st, detail[0] ? ": " : "", detail);
        return -1;
    }
    return 0;
}

// ---------- model picking ----------
static void strip_date(char *s) {
    size_t n = strlen(s);
    if (n > 9 && s[n-9] == '-') {
        int dig = 1;
        for (int i = n - 8; i < (int)n; i++) if (s[i] < '0' || s[i] > '9') dig = 0;
        if (dig) s[n-9] = 0;
    }
}
static int model_thinking(const JVal *m) { return jbool(jget(m, "thinking"), 0); }

static char *acct_pick_model_locked(ClaudeAcct *a, const char *clientModel, int *think);
char *acct_pick_model(ClaudeAcct *a, const char *clientModel, int *think) {
    pthread_mutex_lock(&a->mu);
    char *out = acct_pick_model_locked(a, clientModel, think);
    pthread_mutex_unlock(&a->mu);
    return out;
}

static char *acct_pick_model_locked(ClaudeAcct *a, const char *clientModel, int *think) {
    const JVal *models = jget(a->j, "models");
    if (!models || models->t != J_ARR || !models->len) return NULL;
    const char *plan = acct_plan(a);
    int wantThink = 0;
    char base[128];
    snprintf(base, sizeof base, "%s", clientModel && *clientModel ? clientModel : "");
    size_t bl = strlen(base);
    if (bl > 10 && !strcmp(base + bl - 10, "-thinking")) { base[bl-10] = 0; wantThink = 1; }
    strip_date(base);
    // free plan: only sonnet/haiku prefixes allowed
    int isFree = plan[0] && strstr(plan, "free") != NULL;
    char want[128]; snprintf(want, sizeof want, "%s", base);
    strip_date(want);

    JVal *fallback = NULL;
    for (size_t i = 0; i < models->len; i++) {
        JVal *m = models->items[i];
        const char *mid = jstr(jget(m, "id"));
        if (!mid || !*mid) continue;
        if (isFree && strncmp(mid, "claude-sonnet-", 14) && strncmp(mid, "claude-haiku-", 13)) continue;
        char norm[128]; snprintf(norm, sizeof norm, "%s", mid); strip_date(norm);
        int match = !strcmp(norm, want) || !strcmp(mid, base) || (clientModel && !strcmp(norm, clientModel));
        if (match && (!wantThink || model_thinking(m))) {
            *think = wantThink && model_thinking(m);
            return strdup(mid);
        }
        if (!fallback) fallback = m;
    }
    if (fallback) {
        const char *mid = jstr(jget(fallback, "id"));
        *think = 0;
        return mid ? strdup(mid) : NULL;
    }
    return NULL;
}

long est_tokens(const char *s) { return s ? (long)(strlen(s) + 3) / 4 : 0; }
