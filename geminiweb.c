// Gemini web session — see geminiweb.h. Protocol (reverse-engineered):
//   GET /app            -> SNlM0e (at token), cfb2h (bl), FdrFJe (f.sid), TuX5cc (hl)
//   batchexecute otAQ7b -> model catalog (hash/mode/thinking levels)
//   batchexecute jSf9Qc -> tier/usage (source-path=/usage)
//   StreamGenerate      -> 99-slot f.req, length-prefixed wrb.fr stream
#include "geminiweb.h"
#include "pool.h"
#include "tok.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdint.h>
#include <ctype.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include <pthread.h>
#include <curl-impersonate/curl/curl.h>

#define GW_BASE "https://gemini.google.com"
#define GW_UA "Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/146.0.0.0 Safari/537.36"

static long now_ms(void) {
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000;
}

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
static void gw_share_setopt(CURL *h) {
    share_setup();
    if (g_share) curl_easy_setopt(h, CURLOPT_SHARE, g_share);
}

// ---------- small string buffer ----------
typedef struct { char *b; size_t n, cap; } SB;
static void sb_init(SB *s) { s->b = NULL; s->n = s->cap = 0; }
static void sb_putn(SB *s, const char *p, size_t n) {
    if (!n) return;
    if (s->n + n + 1 > s->cap) {
        while (s->n + n + 1 > s->cap) s->cap = s->cap ? s->cap * 2 : 4096;
        s->b = realloc(s->b, s->cap);
    }
    memcpy(s->b + s->n, p, n); s->n += n; s->b[s->n] = 0;
}
static void sb_puts(SB *s, const char *p) { if (p) sb_putn(s, p, strlen(p)); }
static void sb_free(SB *s) { free(s->b); s->b = NULL; s->n = s->cap = 0; }

static void uuid4u(char out[37]) {   // uppercase UUID v4
    unsigned char b[16];
    arc4random_buf(b, 16);
    b[6] = (b[6] & 0x0f) | 0x40;
    b[8] = (b[8] & 0x3f) | 0x80;
    snprintf(out, 37, "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X",
             b[0],b[1],b[2],b[3],b[4],b[5],b[6],b[7],b[8],b[9],b[10],b[11],b[12],b[13],b[14],b[15]);
}

static void seed_uuid_upper(const char *seed, char out[40]) {
    uint64_t h1 = 1469598103934665603ULL, h2 = 0x9e3779b97f4a7c15ULL;
    for (const unsigned char *p = (const unsigned char *)seed; p && *p; p++) {
        h1 ^= *p; h1 *= 1099511628211ULL;
        h2 ^= (uint64_t)*p + 0x9e; h2 *= 1099511628211ULL; h2 ^= h2 >> 29;
    }
    snprintf(out, 40, "%08X-%04X-%04X-%04X-%04X%08X",
             (unsigned)(h1 >> 32), (unsigned)((h1 >> 16) & 0xffff),
             (unsigned)(((h1 & 0xffff) & 0x0fff) | 0x4000),
             (unsigned)(((h2 >> 48) & 0x3fff) | 0x8000),
             (unsigned)(h2 & 0xffff), (unsigned)((h2 >> 16) & 0xffffffff));
}

// ---------- per-account cookie jar (same layout as chatgpt.c) ----------
static char *jar_path(const JVal *acctJson) {
    const char *id = jstr(jget(acctJson, "id"));
    char *jp = pool_file("jars");
    ensure_dir(jp);
    mkdir(jp, 0755);
    char name[256];
    snprintf(name, sizeof name, "%s-gem.jar", id && *id ? id : "gemini");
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

// ---------- HTTP ----------
typedef struct {
    SB body;
    long status;
    long retryAfter;   // Retry-After header, seconds (-1 = absent)
} GResp;

static size_t gw_wr(void *ptr, size_t size, size_t nmemb, void *ud) {
    GResp *r = ud;
    sb_putn(&r->body, (const char *)ptr, size * nmemb);
    return size * nmemb;
}
static size_t gw_hdr(void *ptr, size_t size, size_t nmemb, void *ud) {
    GResp *r = ud;
    size_t n = size * nmemb;
    if (!r) return n;
    if (!r->status && n > 12 && !memcmp(ptr, "HTTP/", 5)) r->status = atol((const char *)ptr + 9);
    if (r->retryAfter < 0 && n > 14 && !strncasecmp((const char *)ptr, "retry-after:", 12))
        r->retryAfter = atol((const char *)ptr + 12);
    return n;
}

static struct curl_slist *slist_cat(struct curl_slist *a, struct curl_slist *b);

// GET/POST against gemini.google.com with the account jar; extraHdrs appended.
// Returns HTTP status or -1 on transport error.
static long gw_call(const char *jar, const char *method, const char *url,
                    const char *body, size_t bodylen, struct curl_slist *extraHdrs,
                    GResp *r, char *err, size_t errlen) {
    memset(r, 0, sizeof *r);
    r->retryAfter = -1;
    sb_init(&r->body);
    CURL *h = curl_easy_init();
    if (!h) { snprintf(err, errlen, "curl init failed"); return -1; }
    curl_easy_impersonate(h, "chrome146", 1);
    gw_share_setopt(h);
    curl_easy_setopt(h, CURLOPT_URL, url);
    curl_easy_setopt(h, CURLOPT_CUSTOMREQUEST, method);
    curl_easy_setopt(h, CURLOPT_TIMEOUT, method[0] == 'P' ? 300L : 60L);
    curl_easy_setopt(h, CURLOPT_CONNECTTIMEOUT, 30L);
    if (getenv("CTOK_FAST")) {
        curl_easy_setopt(h, CURLOPT_LOW_SPEED_LIMIT, 200L);
        curl_easy_setopt(h, CURLOPT_LOW_SPEED_TIME, 30L);
    }
    curl_easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(h, CURLOPT_FOLLOWLOCATION, 0L);   // /sorry redirects = bot check
    curl_easy_setopt(h, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(h, CURLOPT_COOKIEFILE, jar);
    curl_easy_setopt(h, CURLOPT_COOKIEJAR, jar);
    curl_easy_setopt(h, CURLOPT_USERAGENT, GW_UA);
    struct curl_slist *hdr = NULL;
    hdr = curl_slist_append(hdr, "accept: */*");
    hdr = curl_slist_append(hdr, "accept-language: en-US,en;q=0.9");
    hdr = curl_slist_append(hdr, "origin: " GW_BASE);
    hdr = curl_slist_append(hdr, "referer: " GW_BASE "/app");
    hdr = curl_slist_append(hdr, "x-same-domain: 1");
    if (body) hdr = curl_slist_append(hdr, "content-type: application/x-www-form-urlencoded;charset=utf-8");
    if (extraHdrs) hdr = slist_cat(hdr, extraHdrs);
    curl_easy_setopt(h, CURLOPT_HTTPHEADER, hdr);
    curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, gw_wr);
    curl_easy_setopt(h, CURLOPT_WRITEDATA, r);
    curl_easy_setopt(h, CURLOPT_HEADERFUNCTION, gw_hdr);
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
    if (cc != CURLE_OK) {
        snprintf(err, errlen, "request failed: %s", curl_easy_strerror(cc));
        sb_free(&r->body);
        return -1;
    }
    return r->status;
}

static struct curl_slist *slist_cat(struct curl_slist *a, struct curl_slist *b) {
    for (struct curl_slist *p = b; p; p = p->next) a = curl_slist_append(a, p->data);
    return a;
}

// encodeURIComponent-compatible escaping
static char *gw_urlenc(const char *s, size_t n) {
    static const char *unres = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_.!~*'()";
    char *out = malloc(n * 3 + 1);
    char *p = out;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (strchr(unres, c)) *p++ = c;
        else { sprintf(p, "%%%02X", c); p += 3; }
    }
    *p = 0;
    return out;
}

// ---------- bootstrap ----------
static const char *find_quoted(const char *hay, size_t hn, const char *key, char *out, size_t cap) {
    char pat[64];
    snprintf(pat, sizeof pat, "\"%s\":\"", key);
    size_t pl = strlen(pat);
    for (size_t i = 0; i + pl + 1 < hn; i++) {
        if (!memcmp(hay + i, pat, pl)) {
            size_t j = i + pl, k = 0;
            while (j < hn && hay[j] != '"' && k + 1 < cap) {
                if (hay[j] == '\\' && j + 1 < hn) j++;
                out[k++] = hay[j++];
            }
            out[k] = 0;
            return out;
        }
    }
    return NULL;
}

// scan for a quoted string value starting with `prefix` — Google's obfuscated
// global-data keys rotate, so fall back to value patterns when keys change
// (at token values start "AF…", build labels start "boq_")
static const char *find_value_prefixed(const char *hay, size_t hn, const char *prefix,
                                       size_t minlen, char *out, size_t cap) {
    size_t pl = strlen(prefix);
    for (size_t i = 3; i + pl + 8 < hn; i++) {
        if (hay[i-3] != '"' || hay[i-2] != ':' || hay[i-1] != '"') continue;
        if (memcmp(hay + i, prefix, pl)) continue;
        size_t j = i, k = 0;
        while (j < hn && hay[j] != '"' && k + 1 < cap) out[k++] = hay[j++];
        out[k] = 0;
        if (k >= minlen) return out;
    }
    return NULL;
}

static int gw_bootstrap(JVal *acctJson, char *err, size_t errlen) {
    long atMs = jnum(jget(acctJson, "gwAtMs"), 0);
    const char *at = jstr(jget(acctJson, "gwAt"));
    if (at && *at && atMs && now_ms() - atMs < 30L * 60 * 1000) return 0;

    char *jar = jar_path(acctJson);
    seed_jar_if_empty(jar, acctJson);
    GResp r;
    long st = gw_call(jar, "GET", GW_BASE "/app", NULL, 0, NULL, &r, err, errlen);
    free(jar);
    if (st < 0) return -1;
    if (st != 200) {
        sb_free(&r.body);
        if (st == 401 || st == 403) snprintf(err, errlen, "account_session_invalid: bootstrap HTTP %ld", st);
        else snprintf(err, errlen, "gemini web bootstrap HTTP %ld", st);
        return -1;
    }
    const char *html = r.body.b ? r.body.b : "";
    size_t hn = r.body.n;
    char atv[512], blv[160], fsid[160], hlv[32];
    // at token: SNlM0e (old key) / thykhd (current), else AF… value scan
    const char *atp = find_quoted(html, hn, "SNlM0e", atv, sizeof atv);
    if (!atp) atp = find_quoted(html, hn, "thykhd", atv, sizeof atv);
    if (!atp) atp = find_value_prefixed(html, hn, "AF", 60, atv, sizeof atv);
    // bl: cfb2h, else boq_… value scan
    const char *blp = find_quoted(html, hn, "cfb2h", blv, sizeof blv);
    if (!blp) blp = find_value_prefixed(html, hn, "boq_", 10, blv, sizeof blv);
    const char *fsidp = find_quoted(html, hn, "FdrFJe", fsid, sizeof fsid);
    int ok = atp && blp && fsidp;
    if (!ok) {
        sb_free(&r.body);
        snprintf(err, errlen, "account_session_invalid: bootstrap tokens missing (login expired?)");
        return -1;
    }
    if (!find_quoted(html, hn, "TuX5cc", hlv, sizeof hlv)) snprintf(hlv, sizeof hlv, "en");
    sb_free(&r.body);
    jobj_set(acctJson, "gwAt", jstr_new(atv));
    jobj_set(acctJson, "gwBl", jstr_new(blv));
    jobj_set(acctJson, "gwSid", jstr_new(fsid));
    jobj_set(acctJson, "gwHl", jstr_new(hlv));
    jobj_set(acctJson, "gwAtMs", jnum_new((double)now_ms()));
    return 0;
}

static long gw_reqid(JVal *acctJson) {
    time_t t = time(NULL);
    struct tm tmv; localtime_r(&t, &tmv);
    long sod = tmv.tm_hour * 3600 + tmv.tm_min * 60 + tmv.tm_sec;
    long seq = (long)jnum(jget(acctJson, "gwSeq"), 0);
    jobj_set(acctJson, "gwSeq", jnum_new((double)(seq + 1)));
    return 1 + sod + seq * 100000;
}

// ---------- response frame parsing ----------
// Google frames: `)]}'` then interleaved length-hint lines and JSON record
// lines. Each record line parses to an array containing wrb.fr entries:
//   [["wrb.fr","<rpcid>","<json-string-payload>"], ...]
typedef int (*GwRecCb)(void *ctx, const JVal *decoded, int *quotaHit);

typedef struct {
    SB buf;
    GwRecCb cb;
    void *ctx;
    int quotaHit;
} GwFrames;

static void gw_frames_init(GwFrames *f, GwRecCb cb, void *ctx) {
    memset(f, 0, sizeof *f); sb_init(&f->buf); f->cb = cb; f->ctx = ctx;
}
static void gw_frames_free(GwFrames *f) { sb_free(&f->buf); }

static void gw_handle_record(GwFrames *f, const JVal *rec) {
    if (!rec || rec->t != J_ARR || rec->len < 3) return;
    const char *t = jstr(jarr_at(rec, 0));
    if (!t || strcmp(t, "wrb.fr")) return;
    const char *inner = jstr(jarr_at(rec, 2));
    if (!inner) return;
    JVal *pay = jparse(inner, strlen(inner));
    if (!pay) return;
    if (f->cb) f->cb(f->ctx, pay, &f->quotaHit);
    jfree(pay);
}

static void gw_handle_line(GwFrames *f, const char *line, size_t n) {
    while (n && (line[n-1] == '\n' || line[n-1] == '\r')) n--;
    if (n < 2 || line[0] != '[') return;   // skip )]}' and length hints
    JVal *top = jparse(line, n);
    if (!top) return;
    if (top->t == J_ARR) {
        const JVal *e0 = jarr_at(top, 0);
        const char *t0 = jstr(e0);
        if (t0 && !strcmp(t0, "wrb.fr")) {
            gw_handle_record(f, top);
        } else {
            for (size_t i = 0; i < top->len; i++) {
                const JVal *e = top->items[i];
                if (e && e->t == J_ARR) {
                    const char *t = jstr(jarr_at(e, 0));
                    if (t && !strcmp(t, "wrb.fr")) gw_handle_record(f, e);
                }
            }
        }
    }
    jfree(top);
}

static void gw_frames_feed(GwFrames *f, const char *data, size_t n) {
    sb_putn(&f->buf, data, n);
    char *p = f->buf.b;
    size_t rem = f->buf.n;
    for (;;) {
        char *nl = memchr(p, '\n', rem);
        if (!nl) break;
        size_t linelen = (size_t)(nl - p) + 1;
        gw_handle_line(f, p, linelen);
        p += linelen; rem -= linelen;
    }
    if (p != f->buf.b) memmove(f->buf.b, p, rem);
    f->buf.n = rem;
    if (f->buf.b) f->buf.b[f->buf.n] = 0;
}

static void gw_frames_finish(GwFrames *f) {
    if (f->buf.n) gw_handle_line(f, f->buf.b, f->buf.n);
    f->buf.n = 0;
    if (f->buf.b) f->buf.b[0] = 0;
}

// ---------- batchexecute ----------
// reqJson is raw JSON text embedded as a JSON string inside the envelope.
// Returns 0 ok / -1 error; records delivered via cb.
static int gw_batchexecute(JVal *acctJson, const char *rpcid, const char *reqJson,
                           const char *sourcePath, const char *hlOverride,
                           GwRecCb cb, void *cbctx,
                           char *err, size_t errlen) {
    const char *at = jstr(jget(acctJson, "gwAt"));
    const char *bl = jstr(jget(acctJson, "gwBl"));
    const char *sid = jstr(jget(acctJson, "gwSid"));
    const char *hl = hlOverride ? hlOverride : jstr(jget(acctJson, "gwHl"));
    if (!at || !bl || !sid) { snprintf(err, errlen, "bootstrap missing"); return -1; }

    char *esc = jescape(reqJson, strlen(reqJson));
    size_t fl = strlen(rpcid) + (esc ? strlen(esc) : 0) + 48;
    char *fjson = malloc(fl);
    snprintf(fjson, fl, "[[[\"%s\",\"%s\",null,\"generic\"]]]", rpcid, esc ? esc : "");
    free(esc);

    char url[1024];
    snprintf(url, sizeof url,
        GW_BASE "/_/BardChatUi/data/batchexecute?rpcids=%s&source-path=%s&bl=%s&f.sid=%s&hl=%s&_reqid=%ld&rt=c",
        rpcid, sourcePath, bl, sid, hl ? hl : "en", gw_reqid(acctJson));

    char *ef = gw_urlenc(fjson, strlen(fjson));
    char *ea = gw_urlenc(at, strlen(at));
    size_t fl2 = strlen(ef) + strlen(ea) + 32;
    char *form = malloc(fl2);
    snprintf(form, fl2, "f.req=%s&at=%s&", ef, ea);
    free(ef); free(ea); free(fjson);

    char *jar = jar_path(acctJson);
    seed_jar_if_empty(jar, acctJson);
    GResp r;
    long st = gw_call(jar, "POST", url, form, strlen(form), NULL, &r, err, errlen);
    free(form); free(jar);
    if (st < 0) return -1;
    if (st == 401 || st == 403) {
        snprintf(err, errlen, "account_session_invalid: batchexecute HTTP %ld", st);
        sb_free(&r.body); return -1;
    }
    if (st == 429) {
        snprintf(err, errlen, "gemini web rate limited (429)");
        sb_free(&r.body); return -1;
    }
    if (st != 200) {
        snprintf(err, errlen, "batchexecute HTTP %ld", st);
        sb_free(&r.body); return -1;
    }
    GwFrames f;
    gw_frames_init(&f, cb, cbctx);
    if (r.body.b) gw_frames_feed(&f, r.body.b, r.body.n);
    gw_frames_finish(&f);
    gw_frames_free(&f);
    sb_free(&r.body);
    return 0;
}

// ---------- payload candidate collection ----------
// The wrb.fr inner JSON is an envelope; the real payload is a nested array.
// Collect every array (depth<=3, len>=3) that could be a payload; callers
// pick by shape.
typedef struct { JVal **items; size_t len, cap; } JVec;
static void jvec_push(JVec *v, JVal *x) {
    if (v->len == v->cap) { v->cap = v->cap ? v->cap * 2 : 8; v->items = realloc(v->items, v->cap * sizeof(JVal *)); }
    v->items[v->len++] = x;
}
static void collect_arrays(const JVal *v, int depth, JVec *out) {
    if (!v || depth > 3) return;
    if (v->t == J_STR && v->str) {
        // inner payload may itself be a JSON string — try parse once
        if (depth == 0) {
            JVal *p = jparse(v->str, strlen(v->str));
            if (p) { collect_arrays(p, depth + 1, out); jfree(p); }
        }
        return;
    }
    if (v->t != J_ARR) return;
    if (v->len >= 3) {
        char *d = jdump(v);
        JVal *cp = d ? jparse(d, strlen(d)) : NULL;
        free(d);
        if (cp) jvec_push(out, cp);
    }
    for (size_t i = 0; i < v->len; i++) collect_arrays(v->items[i], depth + 1, out);
}

static int collect_cb(void *ctx, const JVal *decoded, int *quotaHit) {
    (void)quotaHit;
    JVec *v = ctx;
    collect_arrays(decoded, 0, v);
    return 0;
}

static char *norm_model_id(const char *disp) {
    char tmp[128];
    size_t n = strlen(disp), k = 0;
    int dash = 0;
    for (size_t i = 0; i < n && k + 1 < sizeof tmp; i++) {
        unsigned char c = (unsigned char)disp[i];
        if (isalnum(c)) { tmp[k++] = (char)tolower(c); dash = 0; }
        else if (!dash && k) { tmp[k++] = '-'; dash = 1; }
    }
    while (k && tmp[k-1] == '-') k--;
    tmp[k] = 0;
    char *out = malloc(k + 8);
    snprintf(out, k + 8, "gemini-%s", tmp);
    return out;
}

// catalog-shaped: len>20, slot15 array of rows, slot0 number
static const JVal *as_catalog(const JVal *v) {
    if (!v || v->t != J_ARR || v->len < 20) return NULL;
    const JVal *r = jarr_at(v, 15);
    if (!r || r->t != J_ARR || !r->len) return NULL;
    const JVal *row0 = r->items[0];
    if (!row0 || row0->t != J_ARR || row0->len < 5) return NULL;
    return v;
}
// usage-shaped: slot0 number, slot1 array
static const JVal *as_usage(const JVal *v) {
    if (!v || v->t != J_ARR || v->len < 2) return NULL;
    const JVal *a = jarr_at(v, 0), *b = jarr_at(v, 1);
    return (a && a->t == J_NUM && b && b->t == J_ARR) ? v : NULL;
}

int geminiweb_refresh_models(JVal *acctJson, char *err, size_t errlen) {
    if (gw_bootstrap(acctJson, err, errlen)) return -1;

    // tier via jSf9Qc (best-effort; default free)
    long tier = 1;
    {
        JVec c = {0};
        char berr[256] = {0};
        if (gw_batchexecute(acctJson, "jSf9Qc", "[]", "/usage", NULL, collect_cb, &c, berr, sizeof berr) == 0) {
            for (size_t i = 0; i < c.len; i++) {
                const JVal *u = as_usage(c.items[i]);
                if (u) { tier = jnum(jarr_at(u, 0), 1); break; }
            }
        }
        for (size_t i = 0; i < c.len; i++) jfree(c.items[i]);
        free(c.items);
    }
    jobj_set(acctJson, "gwTier", jnum_new((double)tier));

    // model catalog otAQ7b, req "[1]", hl fixed "en"
    // CTOK_GW_CATREQ overrides the req payload for catalog probing
    const char *catreq = getenv("CTOK_GW_CATREQ");
    if (!catreq || !*catreq) catreq = "[1]";
    JVec c = {0};
    char berr[256] = {0};
    if (gw_batchexecute(acctJson, "otAQ7b", catreq, "/app", "en", collect_cb, &c, berr, sizeof berr)) {
        for (size_t i = 0; i < c.len; i++) jfree(c.items[i]);
        free(c.items);
        snprintf(err, errlen, "%s", berr[0] ? berr : "model catalog failed");
        return -1;
    }
    // collect EVERY catalog-shaped payload — an account can return more than
    // one (per-surface catalogs); taking only the first used to hide models
    int dbg = getenv("CTOK_DEBUG") != NULL;
    JVal *thinkMap = jobj_new();
    JVal *out = jarr_new();
    long ctx = 32768;
    if (tier == 2 || tier == 3 || tier == 6) ctx = 1048576;
    else if (tier == 4) ctx = 131072;

    int gotCatalog = 0;
    char defIdBuf[160] = "";
    char defHashBuf[80] = "";
    for (size_t pi = 0; pi < c.len; pi++) {
        const JVal *payload = as_catalog(c.items[pi]);
        if (!payload) continue;
        gotCatalog = 1;

        // NOTE: payload[14] status codes (1016 etc.) appear on working sessions —
        // the catalog rows themselves are the authoritative signal.
        if (!*defIdBuf) {
            long defMode = jnum(jarr_at(payload, 0), 0);
            jobj_set(acctJson, "gwDefMode", jnum_new((double)defMode));
        }

        // thinking levels: payload[24] entries [HEADER,LEVELS,null,[SURFACE]]
        const JVal *pol = jarr_at(payload, 24);
        if (pol && pol->t == J_ARR) {
            for (size_t i = 0; i < pol->len; i++) {
                const JVal *e = pol->items[i];
                if (!e || e->t != J_ARR || e->len < 4) continue;
                const JVal *hdr = jarr_at(e, 0);
                const JVal *lv = jarr_at(e, 1);
                const JVal *sf = jarr_at(e, 3);
                if (!hdr || !lv || !sf) continue;
                int isChat = 0;
                if (sf->t == J_ARR) for (size_t k = 0; k < sf->len; k++)
                    if (jnum(sf->items[k], -1) == 1) isChat = 1;
                if (!isChat) continue;
                long mode = jnum(jarr_at(hdr, 1), -1);
                if (mode < 0) continue;
                char mk[16]; snprintf(mk, sizeof mk, "%ld", mode);
                if (jget(thinkMap, mk)) continue;   // first catalog wins per mode
                JVal *arr = jarr_new();
                if (lv->t == J_ARR) {
                    for (size_t k = 0; k < lv->len; k++) {
                        const JVal *le = lv->items[k];
                        if (!le || le->t != J_ARR || le->len < 2) continue;
                        const char *nm = jstr(jarr_at(le, 1));
                        long num = jnum(jarr_at(le, 0), -1);
                        if (!nm || num < 0) continue;
                        JVal *lo = jobj_new();
                        jobj_set(lo, "n", jnum_new((double)num));
                        jobj_set(lo, "name", jstr_new(nm));
                        jarr_push(arr, lo);
                    }
                }
                if (arr->len) jobj_set(thinkMap, mk, arr); else jfree(arr);
            }
        }

        const JVal *rows = jarr_at(payload, 15);
        long defMode = jnum(jarr_at(payload, 0), 0);
        if (dbg && rows && rows->t == J_ARR) {
            fprintf(stderr, "[gw] catalog payload %zu: %zu rows (defMode=%ld)\n",
                    pi, rows->len, defMode);
            size_t dump = rows->len < 40 ? rows->len : 40;
            for (size_t i = 0; i < dump; i++) {
                const JVal *row = rows->items[i];
                if (!row || row->t != J_ARR) continue;
                fprintf(stderr, "  row%zu len=%zu h=%s m=%ld d19=%s d11=%s d12=%s\n", i,
                        row->len,
                        jstr(jarr_at(row, 0)) ? jstr(jarr_at(row, 0)) : "-",
                        jnum(jarr_at(row, 17), -1),
                        jstr(jarr_at(row, 19)) ? jstr(jarr_at(row, 19)) : "-",
                        jstr(jarr_at(row, 11)) ? jstr(jarr_at(row, 11)) : "-",
                        jstr(jarr_at(row, 12)) ? jstr(jarr_at(row, 12)) : "-");
            }
        }
        if (rows && rows->t == J_ARR) {
            for (size_t i = 0; i < rows->len; i++) {
                const JVal *row = rows->items[i];
                if (!row || row->t != J_ARR || row->len < 20) continue;
                const char *hash = jstr(jarr_at(row, 0));
                const char *disp = jstr(jarr_at(row, 19));
                if (!disp || !*disp) disp = jstr(jarr_at(row, 11));
                if (!disp || !*disp) disp = jstr(jarr_at(row, 12));
                long mode = jnum(jarr_at(row, 17), -1);
                if (!hash || !disp || mode < 0) continue;
                char *id = norm_model_id(disp);
                // dedup across catalog payloads
                int dup = 0;
                for (size_t d = 0; d < out->len; d++) {
                    const char *ex = jstr(jget(out->items[d], "id"));
                    if (ex && !strcmp(ex, id)) { dup = 1; break; }
                }
                if (!dup) {
                    JVal *mo = jobj_new();
                    jobj_set(mo, "id", jstr_new(id));
                    jobj_set(mo, "name", jstr_new(disp));
                    jobj_set(mo, "hash", jstr_new(hash));
                    jobj_set(mo, "mode", jnum_new((double)mode));
                    jobj_set(mo, "thinking", jbool_new(1));
                    jobj_set(mo, "ctx", jnum_new((double)ctx));
                    jarr_push(out, mo);
                    if (mode == defMode && !*defIdBuf) {
                        snprintf(defIdBuf, sizeof defIdBuf, "%s", id);
                        snprintf(defHashBuf, sizeof defHashBuf, "%s", hash);
                    }
                }
                free(id);
            }
        }

        // payload[24] "neon_launch_signed_out_policy": the app's model-picker
        // entries — [ [ROW,null,N,"Thinking level"?], null, SURFACE ] where
        // ROW = ["",MODE,...,"Short","Display","Alt",...,"desc",[caps],null,N].
        // These carry mode+name for models payload[15] doesn't list (the
        // account's real picker set). The model hash appears to be shared
        // per session, so reuse the default row's hash; upstream validates.
        if (pol && pol->t == J_ARR && pol->len >= 2 && *defHashBuf) {
            const JVal *entries = jarr_at(pol, 1);
            if (entries && entries->t == J_ARR) {
                for (size_t i = 0; i < entries->len; i++) {
                    const JVal *e = entries->items[i];
                    if (!e || e->t != J_ARR || !e->len) continue;
                    const JVal *inner = jarr_at(e, 0);
                    if (!inner || inner->t != J_ARR || inner->len < 6) continue;
                    const JVal *row = inner;   // e[0] IS the row: ["",MODE,...]
                    long pmode = jnum(jarr_at(row, 1), -1);
                    const char *pdisp = jstr(jarr_at(row, 4));
                    if (!pdisp || !*pdisp) pdisp = jstr(jarr_at(row, 5));
                    if (pmode < 0 || !pdisp || !*pdisp) continue;
                    int have = 0;
                    for (size_t d = 0; d < out->len; d++)
                        if ((long)jnum(jget(out->items[d], "mode"), -1) == pmode) { have = 1; break; }
                    if (have) continue;
                    char *id = norm_model_id(pdisp);
                    int dup = 0;
                    for (size_t d = 0; d < out->len; d++) {
                        const char *ex = jstr(jget(out->items[d], "id"));
                        if (ex && !strcmp(ex, id)) { dup = 1; break; }
                    }
                    if (!dup) {
                        JVal *mo = jobj_new();
                        jobj_set(mo, "id", jstr_new(id));
                        jobj_set(mo, "name", jstr_new(pdisp));
                        jobj_set(mo, "hash", jstr_new(defHashBuf));
                        jobj_set(mo, "mode", jnum_new((double)pmode));
                        jobj_set(mo, "thinking", jbool_new(1));
                        jobj_set(mo, "ctx", jnum_new((double)ctx));
                        jarr_push(out, mo);
                        if (dbg) fprintf(stderr, "[gw] policy model: %s (mode %ld)\n", id, pmode);
                    }
                    free(id);
                }
            }
        }
    }
    if (dbg) {
        fprintf(stderr, "[gw] thinkMap modes:");
        for (size_t i = 0; i < thinkMap->klen; i++) {
            const JVal *lv = thinkMap->vals[i];
            fprintf(stderr, " %s=[", thinkMap->keys[i]);
            if (lv && lv->t == J_ARR)
                for (size_t k = 0; k < lv->len; k++)
                    fprintf(stderr, "%s%s:%ld", k ? "," : "", jstr(jget(lv->items[k], "name")) ? jstr(jget(lv->items[k], "name")) : "?",
                            (long)jnum(jget(lv->items[k], "n"), -1));
            fprintf(stderr, "]");
        }
        fprintf(stderr, "\n");
    }
    for (size_t i = 0; i < c.len; i++) jfree(c.items[i]);
    free(c.items);
    if (!gotCatalog) { jfree(out); jfree(thinkMap); snprintf(err, errlen, "model catalog empty"); return -1; }
    if (!out->len) { jfree(out); jfree(thinkMap); snprintf(err, errlen, "no chat models in catalog"); return -1; }
    jobj_set(acctJson, "gwThink", thinkMap);
    if (*defIdBuf) jobj_set(acctJson, "gwDefId", jstr_new(defIdBuf));
    jobj_set(acctJson, "models", out);
    jobj_set(acctJson, "modelsAt", jnum_new((double)now_ms()));
    jobj_set(acctJson, "status", jstr_new("active"));
    return 0;
}

// ---------- prompt flattening ----------
static void flat_text(SB *out, const char *role, const JVal *content) {
    if (!content) return;
    if (content->t == J_STR) {
        sb_puts(out, role); sb_puts(out, ": "); sb_puts(out, content->str); sb_puts(out, "\n\n");
        return;
    }
    if (content->t != J_ARR) return;
    SB parts; sb_init(&parts);
    for (size_t i = 0; i < content->len; i++) {
        JVal *p = content->items[i];
        const char *tx = jstr(jget(p, "text"));
        if (tx) sb_puts(&parts, tx);
        else { char *d = jdump(p); if (d) { sb_puts(&parts, d); free(d); } }
    }
    if (parts.n) {
        sb_puts(out, role); sb_puts(out, ": "); sb_puts(out, parts.b); sb_puts(out, "\n\n");
    }
    sb_free(&parts);
}

static char *flatten_request(const JVal *req) {
    SB out; sb_init(&out);
    const JVal *sys = jget(req, "system");
    if (sys) {
        if (sys->t == J_STR) { sb_puts(&out, sys->str); sb_puts(&out, "\n\n"); }
        else if (sys->t == J_ARR) {
            for (size_t i = 0; i < sys->len; i++) flat_text(&out, "System", sys->items[i]);
        }
    }
    const JVal *msgs = jget(req, "messages");
    if (msgs && msgs->t == J_ARR) {
        for (size_t i = 0; i < msgs->len; i++) {
            JVal *m = msgs->items[i];
            const char *role = jstr(jget(m, "role"));
            if (!role) continue;
            const char *r = !strcmp(role, "assistant") ? "Assistant" :
                            !strcmp(role, "user") ? "User" :
                            !strcmp(role, "system") ? "System" : role;
            flat_text(&out, r, jget(m, "content"));
        }
    }
    if (!out.n) sb_puts(&out, "Hello");
    return out.b ? out.b : strdup("");
}

// ---------- StreamGenerate ----------
typedef struct {
    GeminiCB *cb;
    SB think, text;
    int done;
} GwStream;

static const char *cand_path(const JVal *payload, int slot) {
    const JVal *cont = jarr_at(payload, 4);
    if (!cont || cont->t != J_ARR || !cont->len) return NULL;
    const JVal *cand = jarr_at(cont, 0);
    if (!cand || cand->t != J_ARR) return NULL;
    if (slot == 1) {
        const JVal *a = jarr_at(cand, 1);
        if (!a || a->t != J_ARR || !a->len) return NULL;
        return jstr(jarr_at(a, 0));
    }
    if (slot == 37) {
        const JVal *a = jarr_at(cand, 37);
        if (!a || a->t != J_ARR || !a->len) return NULL;
        const JVal *b = jarr_at(a, 0);
        if (!b || b->t != J_ARR || !b->len) return NULL;
        return jstr(jarr_at(b, 0));
    }
    if (slot == 8) {
        const JVal *a = jarr_at(cand, 8);
        if (!a || a->t != J_ARR || !a->len) return NULL;
        return jstr(jarr_at(a, 0));
    }
    return NULL;
}

// find the generate payload inside a decoded wrb.fr record: an array len>20
// whose slot 4 is an array (candidate container)
static const JVal *as_generate(const JVal *v, int depth) {
    if (!v || depth > 4) return NULL;
    if (v->t == J_STR && v->str) {
        JVal *p = jparse(v->str, strlen(v->str));
        if (!p) return NULL;
        const JVal *r = as_generate(p, depth + 1);
        jfree(p);
        return r;
    }
    if (v->t != J_ARR || v->len < 20) return NULL;
    const JVal *c = jarr_at(v, 4);
    if (c && c->t == J_ARR) return v;
    for (size_t i = 0; i < v->len && i < 8; i++) {
        const JVal *r = as_generate(v->items[i], depth + 1);
        if (r) return r;
    }
    return NULL;
}

static int emit_diff(SB *acc, const char *full, int (*emit)(void *, const char *), void *ctx) {
    if (!full || !*full) return 0;
    size_t fl = strlen(full), al = acc->n;
    const char *delta = NULL;
    if (al == 0) delta = full;
    else if (fl >= al && acc->b && !memcmp(full, acc->b, al)) {
        delta = full + al;
        if (!*delta) return 0;
    } else if (fl < al && acc->b && !memcmp(acc->b + al - fl, full, fl)) {
        return 0;
    } else {
        if (emit(ctx, full)) return 1;
        sb_free(acc); sb_puts(acc, full);
        return 0;
    }
    if (emit(ctx, delta)) return 1;
    sb_free(acc); sb_puts(acc, full);
    return 0;
}

static int gw_think_emit(void *ctx, const char *t) {
    GwStream *s = ctx;
    return (s->cb && s->cb->on_thinking) ? s->cb->on_thinking(s->cb->ctx, t) : 0;
}
static int gw_text_emit(void *ctx, const char *t) {
    GwStream *s = ctx;
    return (s->cb && s->cb->on_text) ? s->cb->on_text(s->cb->ctx, t) : 0;
}

static int stream_rec_cb(void *ctx, const JVal *decoded, int *quotaHit) {
    GwStream *s = ctx;
    const JVal *pay = as_generate(decoded, 0);
    if (!pay) return 0;
    if (pay->len > 52) {
        const JVal *q = jarr_at(pay, 52);
        if (q && q->t == J_ARR && q->len) *quotaHit = 1;
    }
    const char *txt = cand_path(pay, 1);
    if (txt) emit_diff(&s->text, txt, gw_text_emit, s);
    const char *th = cand_path(pay, 37);
    if (th) emit_diff(&s->think, th, gw_think_emit, s);
    const char *ph = cand_path(pay, 8);
    if (ph && atol(ph) == 2) s->done = 1;
    return s->done;
}

// write callback that streams bytes into the frame parser
static size_t gw_stream_wr(void *ptr, size_t size, size_t nmemb, void *ud) {
    GwFrames *f = ud;
    gw_frames_feed(f, (const char *)ptr, size * nmemb);
    return size * nmemb;
}

static char *gw_hdr1_json(long tier, const char *hash, long mode, long thinkNum,
                          const char *clientUuid, const char *bl) {
    JVal *a = jarr_new();
    jarr_push(a, jnum_new(1)); jarr_push(a, jnull_new()); jarr_push(a, jnull_new()); jarr_push(a, jnull_new());
    jarr_push(a, jstr_new(hash)); jarr_push(a, jnull_new()); jarr_push(a, jnull_new());
    jarr_push(a, jnum_new(0));   // chat mode: normal conversation
    JVal *caps = jarr_new();
    int capsV[] = {4,5,6,8,16,19,20,4,5,6,8,16,19,20};
    for (int i = 0; i < 14; i++) jarr_push(caps, jnum_new(capsV[i]));
    jarr_push(a, caps);
    jarr_push(a, jnull_new()); jarr_push(a, jnull_new());
    jarr_push(a, jnum_new((double)tier));
    jarr_push(a, jnull_new()); jarr_push(a, jnull_new());
    jarr_push(a, jnum_new((double)mode));
    if (thinkNum >= 0) jarr_push(a, jnum_new((double)thinkNum)); else jarr_push(a, jnull_new());
    jarr_push(a, jstr_new(clientUuid));
    JVal *blArr = jarr_new(); jarr_push(blArr, jstr_new(bl)); jarr_push(a, blArr);
    jarr_push(a, jnull_new());
    jarr_push(a, jarr_new());   // timing [] (first request)
    char *js = jdump(a);
    jfree(a);
    return js;
}

static long think_num_for(JVal *acctJson, long mode, int wantThink, const char *thinkLevel) {
    if (!wantThink) return -1;
    const JVal *tm = jget(acctJson, "gwThink");
    if (tm && tm->t == J_OBJ) {
        char mk[16]; snprintf(mk, sizeof mk, "%ld", mode);
        const JVal *arr = jget(tm, mk);
        if (arr && arr->t == J_ARR && arr->len) {
            const char *want = thinkLevel && *thinkLevel ? thinkLevel : "medium";
            for (size_t i = 0; i < arr->len; i++) {
                const char *nm = jstr(jget(arr->items[i], "name"));
                if (nm && !strcasecmp(nm, want)) return jnum(jget(arr->items[i], "n"), -1);
            }
            for (size_t i = 0; i < arr->len; i++) {
                const char *nm = jstr(jget(arr->items[i], "name"));
                if (nm && (!strcasecmp(nm, "medium") || !strcasecmp(nm, "standard")))
                    return jnum(jget(arr->items[i], "n"), -1);
            }
            return jnum(jget(arr->items[0], "n"), -1);
        }
    }
    if (thinkLevel && *thinkLevel) {
        if (!strcasecmp(thinkLevel, "low") || !strcasecmp(thinkLevel, "minimal")) return 1;
        if (!strcasecmp(thinkLevel, "high") || !strcasecmp(thinkLevel, "xhigh")) return 2;
        return 4;
    }
    return 4;
}

// geminiweb_complete mutates the shared acctJson (bootstrap tokens, reqid
// seq) and reads it lock-free elsewhere — serialize calls per account so
// concurrent /v1/messages requests on DIFFERENT accounts can stream in
// parallel (the mutated state is all inside acctJson). One Google session
// per account anyway; parallel hits on the same session look bot-like.
#define GW_NLOCKS 32
static pthread_mutex_t g_gwlk[GW_NLOCKS] = { [0 ... GW_NLOCKS-1] = PTHREAD_MUTEX_INITIALIZER };
static pthread_mutex_t *gw_acct_lock(JVal *acctJson) {
    const char *s = jstr(jget(acctJson, "id"));
    if (!s || !*s) s = jstr(jget(acctJson, "email"));
    if (!s) s = "";
    uint64_t h = 1469598103934665603ULL;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) { h ^= *p; h *= 1099511628211ULL; }
    return &g_gwlk[h % GW_NLOCKS];
}

static int geminiweb_complete_locked(JVal *acctJson, const char *modelId, int wantThink,
                                     const char *thinkLevel, const JVal *anthReq,
                                     const char *promptText,
                                     GeminiCB *cb, char *err, size_t errlen,
                                     long *http_status, long *retryAfterMs);

int geminiweb_complete(JVal *acctJson, const char *modelId, int wantThink,
                       const char *thinkLevel, const JVal *anthReq,
                       const char *promptText,
                       GeminiCB *cb, char *err, size_t errlen,
                       long *http_status, long *retryAfterMs) {
    pthread_mutex_t *lk = gw_acct_lock(acctJson);
    pthread_mutex_lock(lk);
    int rc = geminiweb_complete_locked(acctJson, modelId, wantThink, thinkLevel,
                                       anthReq, promptText, cb, err, errlen, http_status, retryAfterMs);
    pthread_mutex_unlock(lk);
    return rc;
}

static int geminiweb_complete_locked(JVal *acctJson, const char *modelId, int wantThink,
                                     const char *thinkLevel, const JVal *anthReq,
                                     const char *promptText,
                                     GeminiCB *cb, char *err, size_t errlen,
                                     long *http_status, long *retryAfterMs) {
    if (http_status) *http_status = 0;
    if (retryAfterMs) *retryAfterMs = 0;
    if (gw_bootstrap(acctJson, err, errlen)) return -1;

    const JVal *models = jget(acctJson, "models");
    const JVal *me = NULL;
    if (models && models->t == J_ARR) {
        size_t ml = modelId ? strlen(modelId) : 0;
        for (size_t i = 0; i < models->len; i++) {
            const char *id = jstr(jget(models->items[i], "id"));
            if (id && modelId && !strcmp(id, modelId)) { me = models->items[i]; break; }
        }
        if (!me && ml) {
            for (size_t i = 0; i < models->len; i++) {
                const char *id = jstr(jget(models->items[i], "id"));
                if (id && !strncmp(id, modelId, ml) && (id[ml] == 0 || id[ml] == '-')) { me = models->items[i]; break; }
            }
        }
        if (!me) {
            const char *def = jstr(jget(acctJson, "gwDefId"));
            for (size_t i = 0; i < models->len && def; i++) {
                const char *id = jstr(jget(models->items[i], "id"));
                if (id && !strcmp(id, def)) { me = models->items[i]; break; }
            }
        }
    }
    if (!me) { snprintf(err, errlen, "model %s not in web catalog", modelId ? modelId : "?"); return -1; }
    const char *hash = jstr(jget(me, "hash"));
    long mode = jnum(jget(me, "mode"), 0);
    if (!hash) { snprintf(err, errlen, "model entry missing hash"); return -1; }
    long thinkNum = think_num_for(acctJson, mode, wantThink, thinkLevel);

    char *prompt = promptText && *promptText ? strdup(promptText) : flatten_request(anthReq);
    if (getenv("CTOK_DEBUG")) {
        char *rq = jdump(anthReq);
        fprintf(stderr, "[gw] prompt: %.300s\n[gw] req: %.500s\n", prompt, rq ? rq : "?");
        free(rq);
    }

    char reqUuid[37], clientUuid[40], ctxid[33];
    uuid4u(reqUuid);
    const char *aid = jstr(jget(acctJson, "id"));
    const char *em = jstr(jget(acctJson, "email"));
    char cseed[300]; snprintf(cseed, sizeof cseed, "%s|%s", em ? em : "", aid ? aid : "");
    seed_uuid_upper(cseed, clientUuid);
    unsigned char rb[16]; arc4random_buf(rb, 16);
    for (int i = 0; i < 16; i++) sprintf(ctxid + i * 2, "%02x", rb[i]);
    ctxid[32] = 0;

    const char *hl = jstr(jget(acctJson, "gwHl"));
    if (!hl || !*hl) hl = "en";
    const char *bl = jstr(jget(acctJson, "gwBl"));
    long tier = jnum(jget(acctJson, "gwTier"), 1);

    // inner99
    JVal *inner = jarr_new();
    for (int i = 0; i < 99; i++) jarr_push(inner, jnull_new());
    #define SET(i, v) do { jfree(inner->items[i]); inner->items[i] = (v); } while (0)
    JVal *s0 = jarr_new();
    jarr_push(s0, jstr_new(prompt)); jarr_push(s0, jnum_new(0)); jarr_push(s0, jnull_new());
    jarr_push(s0, jnull_new()); jarr_push(s0, jnull_new()); jarr_push(s0, jnull_new());
    jarr_push(s0, jnum_new(0));
    SET(0, s0);
    JVal *s1 = jarr_new(); jarr_push(s1, jstr_new(hl)); SET(1, s1);
    SET(4, jstr_new(ctxid));
    JVal *s6 = jarr_new(); jarr_push(s6, jnum_new(0)); SET(6, s6);
    SET(7, jnum_new(1));
    SET(10, jnum_new(1));
    SET(11, jnum_new(0));
    JVal *s17 = jarr_new(); JVal *s17i = jarr_new(); jarr_push(s17i, jnum_new(0)); jarr_push(s17, s17i);
    SET(17, s17);
    SET(18, jnum_new(0));
    SET(27, jnum_new(1));
    JVal *s30 = jarr_new(); jarr_push(s30, jnum_new(4)); jarr_push(s30, jnum_new(16)); jarr_push(s30, jnum_new(19));
    SET(30, s30);
    JVal *s41 = jarr_new(); jarr_push(s41, jnum_new(2)); SET(41, s41);
    SET(49, jnum_new(0));
    SET(53, jnum_new(0));
    SET(59, jstr_new(reqUuid));
    SET(61, jarr_new());
    SET(68, jnum_new(1));
    SET(79, jnum_new((double)mode));
    if (thinkNum >= 0) SET(80, jnum_new((double)thinkNum));
    SET(91, jnum_new(0));
    long defMode = jnum(jget(acctJson, "gwDefMode"), mode);
    SET(96, jnum_new(mode == defMode ? 0 : 1));
    SET(98, jnum_new(1));
    #undef SET

    char *innerJson = jdump(inner);
    jfree(inner);
    free(prompt);
    if (!innerJson) { snprintf(err, errlen, "inner encode failed"); return -1; }

    JVal *outer = jarr_new();
    jarr_push(outer, jnull_new());
    jarr_push(outer, jstr_new(innerJson));
    char *fjson = jdump(outer);
    jfree(outer); free(innerJson);
    if (!fjson) { snprintf(err, errlen, "f.req encode failed"); return -1; }

    char *h1 = gw_hdr1_json(tier, hash, mode, thinkNum, clientUuid, bl);
    JVal *h2v = jarr_new(); jarr_push(h2v, jstr_new(reqUuid)); jarr_push(h2v, jnum_new(1));
    char *h2 = jdump(h2v); jfree(h2v);
    struct curl_slist *xh = NULL;
    char hb[8192];
    snprintf(hb, sizeof hb, "x-goog-ext-525001261-jspb: %s", h1 ? h1 : "");
    xh = curl_slist_append(xh, hb);
    snprintf(hb, sizeof hb, "x-goog-ext-525005358-jspb: %s", h2 ? h2 : "");
    xh = curl_slist_append(xh, hb);
    xh = curl_slist_append(xh, "x-goog-ext-73010989-jspb: [0]");
    xh = curl_slist_append(xh, "x-goog-ext-73010990-jspb: [0,0,0]");
    free(h1); free(h2);

    char *ef = gw_urlenc(fjson, strlen(fjson));
    const char *at = jstr(jget(acctJson, "gwAt"));
    char *ea = gw_urlenc(at, strlen(at));
    size_t fl2 = strlen(ef) + strlen(ea) + 32;
    char *form = malloc(fl2);
    snprintf(form, fl2, "f.req=%s&at=%s&", ef, ea);
    free(ef); free(ea); free(fjson);

    char url[1024];
    snprintf(url, sizeof url,
        GW_BASE "/_/BardChatUi/data/assistant.lamda.BardFrontendService/StreamGenerate?bl=%s&f.sid=%s&hl=%s&_reqid=%ld&rt=c",
        bl, jstr(jget(acctJson, "gwSid")), hl, gw_reqid(acctJson));

    char *jar = jar_path(acctJson);
    seed_jar_if_empty(jar, acctJson);

    GwStream st8; memset(&st8, 0, sizeof st8);
    st8.cb = cb; sb_init(&st8.think); sb_init(&st8.text);
    GwFrames fr; gw_frames_init(&fr, stream_rec_cb, &st8);

    CURL *h = curl_easy_init();
    if (!h) { snprintf(err, errlen, "curl init failed"); goto fail; }
    curl_easy_impersonate(h, "chrome146", 1);
    gw_share_setopt(h);
    curl_easy_setopt(h, CURLOPT_URL, url);
    curl_easy_setopt(h, CURLOPT_POST, 1L);
    // thinking-tier models (neon/carbon) can think for >5min on large prompts
    // while only SSE pings flow — 300s was killing every attempt mid-think
    curl_easy_setopt(h, CURLOPT_TIMEOUT, 900L);
    curl_easy_setopt(h, CURLOPT_CONNECTTIMEOUT, 30L);
    if (getenv("CTOK_FAST")) {
        curl_easy_setopt(h, CURLOPT_LOW_SPEED_LIMIT, 200L);
        curl_easy_setopt(h, CURLOPT_LOW_SPEED_TIME, 30L);
    }
    curl_easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(h, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(h, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(h, CURLOPT_COOKIEFILE, jar);
    curl_easy_setopt(h, CURLOPT_COOKIEJAR, jar);
    curl_easy_setopt(h, CURLOPT_USERAGENT, GW_UA);
    struct curl_slist *hdr = NULL;
    hdr = curl_slist_append(hdr, "accept: */*");
    hdr = curl_slist_append(hdr, "accept-language: en-US,en;q=0.9");
    hdr = curl_slist_append(hdr, "origin: " GW_BASE);
    hdr = curl_slist_append(hdr, "referer: " GW_BASE "/app");
    hdr = curl_slist_append(hdr, "x-same-domain: 1");
    hdr = curl_slist_append(hdr, "content-type: application/x-www-form-urlencoded;charset=utf-8");
    hdr = slist_cat(hdr, xh);
    curl_easy_setopt(h, CURLOPT_HTTPHEADER, hdr);
    curl_easy_setopt(h, CURLOPT_POSTFIELDSIZE, (long)strlen(form));
    curl_easy_setopt(h, CURLOPT_POSTFIELDS, form);
    curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, gw_stream_wr);
    curl_easy_setopt(h, CURLOPT_WRITEDATA, &fr);
    GResp hsink; memset(&hsink, 0, sizeof hsink); hsink.retryAfter = -1;
    curl_easy_setopt(h, CURLOPT_HEADERFUNCTION, gw_hdr);
    curl_easy_setopt(h, CURLOPT_HEADERDATA, &hsink);
    CURLcode cc = curl_easy_perform(h);
    long realcode = hsink.status;
    curl_slist_free_all(hdr);
    curl_easy_cleanup(h);
    free(jar); free(form); curl_slist_free_all(xh);

    gw_frames_finish(&fr);
    int quota = fr.quotaHit;
    gw_frames_free(&fr);
    sb_free(&st8.think); sb_free(&st8.text);

    if (realcode == 401 || realcode == 403) {
        if (http_status) *http_status = realcode;
        snprintf(err, errlen, "account_session_invalid: StreamGenerate HTTP %ld", realcode);
        return -1;
    }
    if (realcode == 429) {
        if (http_status) *http_status = realcode;
        snprintf(err, errlen, "gemini web rate limited (429)");
        // web-session quota windows are minutes, not hours — don't let the
        // proxy's 1h default park the whole pool after a brief 429
        if (retryAfterMs) *retryAfterMs = hsink.retryAfter > 0 ? hsink.retryAfter * 1000L : 90000L;
        return -2;
    }
    if (realcode && realcode != 200) {
        if (http_status) *http_status = realcode;
        snprintf(err, errlen, "StreamGenerate HTTP %ld", realcode);
        return -1;
    }
    if (cc != CURLE_OK) { snprintf(err, errlen, "stream failed: %s", curl_easy_strerror(cc)); return -1; }
    if (quota) {
        snprintf(err, errlen, "gemini web quota exhausted");
        if (retryAfterMs) *retryAfterMs = hsink.retryAfter > 0 ? hsink.retryAfter * 1000L : 90000L;
        return -2;
    }
    if (cb && cb->on_stop) cb->on_stop(cb->ctx, "end_turn");
    return 0;

fail:
    free(jar); free(form); curl_slist_free_all(xh);
    gw_frames_free(&fr);
    sb_free(&st8.think); sb_free(&st8.text);
    return -1;
}

int geminiweb_is_web(const JVal *acctJson) {
    const char *ak = jstr(jget(acctJson, "apiKey"));
    const JVal *ck = jget(acctJson, "cookies");
    return (!ak || !*ak) && ck && ck->t == J_ARR && ck->len > 0;
}
