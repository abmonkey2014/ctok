// api.anthropic.com consumer-OAuth upstream. Speaks real Anthropic Messages
// SSE, so events pass straight into the shared ClaudeCB pipeline.
#include "oauth.h"
#include "json.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <strings.h>
#include <time.h>
#include <curl-impersonate/curl/curl.h>

#define API_BASE "https://api.anthropic.com"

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
static void sb_free(SB *s) { free(s->b); s->b = NULL; s->n = s->cap = 0; }

// ---------- request context ----------
typedef struct {
    int sse;
    int aborted;
    long status;
    long retryMs;
    ClaudeCB *cb;
    SB body;      // non-sse response body
    SB pend;      // sse partial line
    SB head;      // first bytes of stream, for error diagnostics
} Ctx;

static size_t wr(void *ptr, size_t size, size_t nmemb, void *ud) {
    Ctx *r = ud;
    if (r->aborted) return 0;
    size_t n = size * nmemb;
    if (!r->sse) { sb_putn(&r->body, (const char *)ptr, n); return n; }
    if (r->head.n < 16384) {
        size_t take = n;
        if (r->head.n + take > 16384) take = 16384 - r->head.n;
        sb_putn(&r->head, (const char *)ptr, take);
    }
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
            if (dl && !(dl == 6 && !memcmp(p, "[DONE]", 6))) {
                char *js = strndup(p, dl);
                if (js) {
                    JVal *ev = jparse(js, dl);
                    free(js);
                    if (ev) {
                        int ab = (r->cb && r->cb->on_event) ? r->cb->on_event(r->cb->ctx, ev) : 0;
                        jfree(ev);
                        if (ab) { r->aborted = 1; return 0; }
                    }
                }
            }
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

static size_t hdr(void *ptr, size_t size, size_t nmemb, void *ud) {
    Ctx *r = ud;
    size_t n = size * nmemb;
    if (!r->status && n > 12 && !memcmp(ptr, "HTTP/", 5)) r->status = atol((const char *)ptr + 9);
    if (n > 13 && !strncasecmp((const char *)ptr, "retry-after:", 12)) {
        long sec = atol((const char *)ptr + 12);
        if (sec > 0) r->retryMs = sec * 1000;
    }
    return n;
}

// returns http status, or -1 on transport failure; err filled on >=400
static long oauth_call(const char *token, const char *method, const char *url,
                       const char *body, size_t bodylen, int sse, ClaudeCB *cb,
                       char **outBody, size_t *outLen, long *retryMs,
                       char *err, size_t errlen) {
    CURL *h = curl_easy_init();
    if (!h) { snprintf(err, errlen, "curl init failed"); return -1; }
    curl_easy_setopt(h, CURLOPT_URL, url);
    curl_easy_setopt(h, CURLOPT_CUSTOMREQUEST, method);
    curl_easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(h, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(h, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(h, CURLOPT_CONNECTTIMEOUT, 30L);
    curl_easy_setopt(h, CURLOPT_TIMEOUT, sse ? 300L : 60L);
    if (getenv("CTOK_FAST")) {
        curl_easy_setopt(h, CURLOPT_LOW_SPEED_LIMIT, 200L);
        curl_easy_setopt(h, CURLOPT_LOW_SPEED_TIME, 30L);
    }
    char auth[1300];
    snprintf(auth, sizeof auth, "authorization: Bearer %s", token);
    struct curl_slist *hd = NULL;
    hd = curl_slist_append(hd, auth);
    hd = curl_slist_append(hd, "anthropic-version: 2023-06-01");
    hd = curl_slist_append(hd, "anthropic-beta: oauth-2025-04-20");
    hd = curl_slist_append(hd, "content-type: application/json");
    if (sse) {
        hd = curl_slist_append(hd, "accept: text/event-stream");
        hd = curl_slist_append(hd, "cache-control: no-cache");
    } else {
        hd = curl_slist_append(hd, "accept: application/json");
    }
    curl_easy_setopt(h, CURLOPT_HTTPHEADER, hd);
    Ctx r; memset(&r, 0, sizeof r);
    r.sse = sse; r.cb = cb;
    sb_init(&r.body); sb_init(&r.pend); sb_init(&r.head);
    curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, wr);
    curl_easy_setopt(h, CURLOPT_WRITEDATA, &r);
    curl_easy_setopt(h, CURLOPT_HEADERFUNCTION, hdr);
    curl_easy_setopt(h, CURLOPT_HEADERDATA, &r);
    if (body) {
        curl_easy_setopt(h, CURLOPT_POSTFIELDSIZE, (long)bodylen);
        curl_easy_setopt(h, CURLOPT_POSTFIELDS, body);
    }
    CURLcode cc = curl_easy_perform(h);
    long realcode = 0;
    curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &realcode);
    if (realcode) r.status = realcode;
    curl_slist_free_all(hd);
    curl_easy_cleanup(h);
    if (retryMs) *retryMs = r.retryMs;
    if (r.aborted) {
        sb_free(&r.body); sb_free(&r.pend); sb_free(&r.head);
        return -3;
    }
    if (cc != CURLE_OK) {
        snprintf(err, errlen, "request failed: %s", curl_easy_strerror(cc));
        sb_free(&r.body); sb_free(&r.pend); sb_free(&r.head);
        return -1;
    }
    long st = r.status;
    const char *ebody = r.sse ? (r.head.b ? r.head.b : "") : (r.body.b ? r.body.b : "");
    size_t elen = r.sse ? r.head.n : r.body.n;
    if (st >= 400 && elen) {
        JVal *ej = jparse(ebody, elen);
        const char *m = ej ? jstr(jget(jget(ej, "error"), "message")) : NULL;
        const char *et = ej ? jstr(jget(jget(ej, "error"), "type")) : NULL;
        if (m) snprintf(err, errlen, "%s%s%s", et && *et ? et : "error", *m ? ": " : "", m);
        else {
            char tmp[256]; size_t i = 0;
            for (; i < elen && i < sizeof tmp - 1; i++) {
                char ch = ebody[i];
                tmp[i] = (ch == '\n' || ch == '\r' || ch == '\t') ? ' ' : ch;
            }
            tmp[i] = 0;
            snprintf(err, errlen, "upstream HTTP %ld: %.200s", st, tmp);
        }
        if (ej) jfree(ej);
    }
    if (outBody) {
        *outBody = r.body.b ? r.body.b : strdup("");
        if (outLen) *outLen = r.body.n;
        r.body.b = NULL; r.body.n = r.body.cap = 0;
    }
    sb_free(&r.body); sb_free(&r.pend); sb_free(&r.head);
    return st;
}

// ---------- model discovery ----------
int oauth_refresh_models(JVal *acctJson, char *err, size_t errlen) {
    const char *tok = jstr(jget(acctJson, "token"));
    if (!tok || !*tok) { snprintf(err, errlen, "missing oauth token"); return -1; }
    char url[128];
    snprintf(url, sizeof url, API_BASE "/v1/models?limit=100");
    char *body = NULL; size_t blen = 0; long retry = 0;
    long st = oauth_call(tok, "GET", url, NULL, 0, 0, NULL,
                         &body, &blen, &retry, err, errlen);
    if (st == -3 || st == -1) { free(body); return -1; }
    if (st != 200) { free(body); snprintf(err, errlen, "models HTTP %ld", st); return -1; }
    JVal *j = jparse(body ? body : "", blen);
    free(body);
    if (!j) { snprintf(err, errlen, "models parse failed"); return -1; }
    const JVal *data = jget(j, "data");
    JVal *out = jarr_new();
    if (data && data->t == J_ARR) {
        for (size_t i = 0; i < data->len; i++) {
            const char *id = jstr(jget(data->items[i], "id"));
            if (!id || strncmp(id, "claude-", 7)) continue;
            JVal *mo = jobj_new();
            jobj_set(mo, "id", jstr_new(id));
            const char *dn = jstr(jget(data->items[i], "display_name"));
            jobj_set(mo, "name", jstr_new(dn ? dn : id));
            jobj_set(mo, "thinking", jbool_new(0));
            jobj_set(mo, "ctx", jnum_new(200000));
            jarr_push(out, mo);
        }
    }
    jfree(j);
    if (!out->len) {
        // static fallback so the account is still usable offline-of-models
        const char *defs[] = { "claude-sonnet-4-5", "claude-haiku-4-5", "claude-opus-4-1" };
        for (int i = 0; i < 3; i++) {
            JVal *mo = jobj_new();
            jobj_set(mo, "id", jstr_new(defs[i]));
            jobj_set(mo, "name", jstr_new(defs[i]));
            jobj_set(mo, "thinking", jbool_new(0));
            jobj_set(mo, "ctx", jnum_new(200000));
            jarr_push(out, mo);
        }
    }
    jobj_set(acctJson, "models", out);
    jobj_set(acctJson, "modelsAt", jnum_new((double)now_ms()));
    jobj_set(acctJson, "status", jstr_new("active"));
    return 0;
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

char *oauth_pick_model(const char *clientModel) {
    char base[160];
    snprintf(base, sizeof base, "%s", clientModel && *clientModel ? clientModel : "");
    if (!strncmp(base, "oauth:", 6)) memmove(base, base + 6, strlen(base + 6) + 1);
    size_t bl = strlen(base);
    if (bl > 10 && !strcmp(base + bl - 10, "-thinking")) base[bl - 10] = 0;
    strip_date(base);
    if (!*base || !strcmp(base, "auto") || !strcmp(base, "pool") || !strcmp(base, "free"))
        return strdup("claude-sonnet-4-5");
    if (!strncmp(base, "claude-", 7)) return strdup(base);
    if (strstr(base, "opus")) return strdup("claude-opus-4-1");
    if (strstr(base, "haiku")) return strdup("claude-haiku-4-5");
    if (strstr(base, "sonnet")) return strdup("claude-sonnet-4-5");
    return strdup("claude-sonnet-4-5");
}

// ---------- completion ----------
int oauth_complete(JVal *acctJson, const char *model, const char *promptText,
                   JVal *opts, ClaudeCB *cb, char *err, size_t errlen,
                   long *http_status, long *retryAfterMs, int *invalid_key) {
    if (invalid_key) *invalid_key = 0;
    if (retryAfterMs) *retryAfterMs = 0;
    const char *tok = jstr(jget(acctJson, "token"));
    if (!tok || !*tok) { snprintf(err, errlen, "missing oauth token"); return -1; }

    JVal *body = jobj_new();
    jobj_set(body, "model", jstr_new(model && *model ? model : "claude-sonnet-4-5"));
    long maxTok = 8192;
    if (opts) {
        const JVal *mt = jget(opts, "max_tokens");
        if (mt && mt->t == J_NUM && mt->num > 0) maxTok = (long)mt->num;
        const JVal *tv = jget(opts, "temperature");
        if (tv) { char *s = jdump(tv); JVal *cp = jparse(s, strlen(s)); free(s); jobj_set(body, "temperature", cp ? cp : jnull_new()); }
        const JVal *pv = jget(opts, "top_p");
        if (pv) { char *s = jdump(pv); JVal *cp = jparse(s, strlen(s)); free(s); jobj_set(body, "top_p", cp ? cp : jnull_new()); }
    }
    jobj_set(body, "max_tokens", jnum_new((double)maxTok));
    jobj_set(body, "stream", jbool_new(1));
    JVal *msgs = jarr_new();
    JVal *m = jobj_new();
    jobj_set(m, "role", jstr_new("user"));
    jobj_set(m, "content", jstr_new(promptText ? promptText : ""));
    jarr_push(msgs, m);
    jobj_set(body, "messages", msgs);
    char *js = jdump(body);
    jfree(body);

    char url[160];
    snprintf(url, sizeof url, API_BASE "/v1/messages");
    long retry = 0;
    long st = oauth_call(tok, "POST", url, js, strlen(js), 1, cb, NULL, NULL, &retry, err, errlen);
    free(js);
    if (retryAfterMs) *retryAfterMs = retry;
    if (http_status) *http_status = st;
    if (st == -3) return -3;
    if (st == -1) return -1;
    if (st == 401 || st == 403) {
        if (invalid_key) *invalid_key = 1;
        snprintf(err, errlen, "oauth token rejected (HTTP %ld)", st);
        return -1;
    }
    if (st == 429) { snprintf(err, errlen, "rate limited"); return -2; }
    if (st != 200) {
        char d[400]; snprintf(d, sizeof d, "%s", err[0] ? err : "");
        snprintf(err, errlen, "completion HTTP %ld%s%s", st, d[0] ? ": " : "", d);
        return -1;
    }
    return 0;
}
