// Google AI Mode (udm=50) web-session upstream. Stateless like chatgpt.c:
// every request replays the browser flow — load the AI Mode shell page,
// scrape its per-load tokens, then GET /async/folif with the prompt as `q`.
//
// Protocol (from HAR capture):
//   GET /search?udm=50&hl=en&q=<anything>         -> HTML shell
//     data-ei, data-srtst, data-elrc attributes + last xsrfTokens blob
//     (google.xsrf["h2BS7e"] feeds the async param's _xsrf)
//   GET /async/folif?srtst=&ei=&yv=3&udm=50&cs=1&csuir=0&elrc=&q=<prompt>
//       &ved=1t:244952&category=search-202
//       &async=_fmt:adl,_xsrf:<token>
//     -> HTML fragment with "AI Mode reply for <q>" + answer + sources
// Tokens are bound to the page load, NOT the query — one scrape serves many
// folif calls until it goes stale (400 -> re-scrape once).
#include "aimode.h"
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
#include <curl-impersonate/curl/curl.h>

#define AIM_BASE "https://www.google.com"
#define AIM_UA "Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/146.0.0.0 Safari/537.36"
#define TOK_TTL_MS (10L * 60 * 1000)     // re-scrape shell page every 10 min
#define PROMPT_CAP 24000                // folif `q` is a URL param; ~20KB proven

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
        while (s->n + n + 1 > s->cap) s->cap = s->cap ? s->cap * 2 : 4096;
        s->b = realloc(s->b, s->cap);
    }
    memcpy(s->b + s->n, p, n); s->n += n; s->b[s->n] = 0;
}
static void sb_puts(SB *s, const char *p) { if (p) sb_putn(s, p, strlen(p)); }
static void sb_ch(SB *s, char c) { sb_putn(s, &c, 1); }
static char *sb_steal(SB *s) { if (!s->b) return strdup(""); char *r = s->b; s->b = NULL; s->n = s->cap = 0; return r; }
static void sb_free(SB *s) { free(s->b); s->b = NULL; s->n = s->cap = 0; }

// ---------- per-account cookie jar ----------
static char *jar_path(const JVal *acctJson) {
    const char *id = jstr(jget(acctJson, "id"));
    char *jp = pool_file("jars");
    ensure_dir(jp);
    mkdir(jp, 0755);
    char name[256];
    snprintf(name, sizeof name, "%s-aim.jar", id && *id ? id : "aimode");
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
    SB body;
    long status;
    long retryMs;
} AResp;

static size_t am_wr(void *ptr, size_t size, size_t nmemb, void *ud) {
    AResp *r = ud;
    sb_putn(&r->body, (const char *)ptr, size * nmemb);
    return size * nmemb;
}
static size_t am_hdr(void *ptr, size_t size, size_t nmemb, void *ud) {
    AResp *r = ud;
    size_t n = size * nmemb;
    if (r && !r->status && n > 12 && !memcmp(ptr, "HTTP/", 5)) r->status = atol((const char *)ptr + 9);
    if (r && n > 13 && !strncasecmp((const char *)ptr, "retry-after:", 12)) {
        long sec = atol((const char *)ptr + 12);
        if (sec > 0) r->retryMs = sec * 1000;
    }
    return n;
}

// GET against google.com with the account jar; referer set to a google page.
// Returns HTTP status or -1 on transport error.
static long am_call(const char *jar, const char *url, const char *referer,
                    AResp *r, char *err, size_t errlen) {
    memset(r, 0, sizeof *r);
    sb_init(&r->body);
    CURL *h = curl_easy_init();
    if (!h) { snprintf(err, errlen, "curl init failed"); return -1; }
    curl_easy_impersonate(h, "chrome146", 1);
    curl_easy_setopt(h, CURLOPT_URL, url);
    curl_easy_setopt(h, CURLOPT_TIMEOUT, 90L);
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
    curl_easy_setopt(h, CURLOPT_USERAGENT, AIM_UA);
    struct curl_slist *hdr = NULL;
    hdr = curl_slist_append(hdr, "accept: text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8");
    hdr = curl_slist_append(hdr, "accept-language: en-US,en;q=0.9");
    char rb[128];
    snprintf(rb, sizeof rb, "referer: %s", referer && *referer ? referer : AIM_BASE "/");
    hdr = curl_slist_append(hdr, rb);
    curl_easy_setopt(h, CURLOPT_HTTPHEADER, hdr);
    curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, am_wr);
    curl_easy_setopt(h, CURLOPT_WRITEDATA, r);
    curl_easy_setopt(h, CURLOPT_HEADERFUNCTION, am_hdr);
    curl_easy_setopt(h, CURLOPT_HEADERDATA, r);
    CURLcode cc = curl_easy_perform(h);
    long realcode = 0;
    curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &realcode);
    if (realcode) r->status = realcode;
    curl_slist_free_all(hdr);
    curl_easy_cleanup(h);
    if (cc != CURLE_OK) { snprintf(err, errlen, "request failed: %s", curl_easy_strerror(cc)); return -1; }
    return r->status;
}

static char *urlenc(const char *s, size_t n) {
    CURL *h = curl_easy_init();
    char *e = h ? curl_easy_escape(h, s, (int)n) : NULL;
    if (h) curl_easy_cleanup(h);
    return e;
}

// ---------- shell-page token scrape ----------
typedef struct {
    char ei[160];
    char srtst[200];
    char elrc[1200];
    char xsrf[200];
} AimTok;

// copy attribute value: html must contain `attr="`; returns length copied
static size_t attr_val(const char *html, size_t n, const char *attr, char *out, size_t cap) {
    char pat[64];
    snprintf(pat, sizeof pat, "%s=\"", attr);
    const char *p = html, *end = html + n;
    while ((p = memmem(p, end - p, pat, strlen(pat))) != NULL) {
        p += strlen(pat);
        const char *q = memchr(p, '"', end - p);
        if (!q) return 0;
        size_t l = (size_t)(q - p);
        if (l >= cap) l = cap - 1;
        memcpy(out, p, l); out[l] = 0;
        return l;
    }
    return 0;
}

// xsrf token: the LAST xsrfTokens='{...}' blob wins (second-phase tokens the
// folif call actually uses); inside it prefer key "h2BS7e".
static int xsrf_val(const char *html, size_t n, char *out, size_t cap) {
    const char *p = html, *end = html + n, *last = NULL;
    while ((p = memmem(p, end - p, "xsrfTokens", 10)) != NULL) {
        const char *q = memchr(p, '{', end - p);
        if (!q) break;
        last = q;
        p = q + 1;
    }
    if (!last) return 0;
    // find the blob's closing '}': it ends at "'" followed by ');' roughly —
    // just scan to the next "';" which terminates the JS string literal
    const char *stop = memmem(last, end - last, "';", 2);
    size_t blen = stop ? (size_t)(stop - last) : (size_t)(end - last);
    if (blen > 65536) blen = 65536;
    // key "h2BS7e" first
    const char *k = memmem(last, blen, "\"h2BS7e\"", 9);
    if (!k) {
        // fallback: first "key":"value" pair in the blob
        const char *q1 = memchr(last, '"', blen);
        if (!q1) return 0;
        const char *c1 = memchr(q1 + 1, '"', last + blen - q1 - 1);
        if (!c1) return 0;
        const char *colon = memchr(c1, ':', last + blen - c1);
        const char *q2 = colon ? memchr(colon, '"', last + blen - colon) : NULL;
        if (!q2) return 0;
        const char *q3 = memchr(q2 + 1, '"', last + blen - q2 - 1);
        if (!q3) return 0;
        size_t l = (size_t)(q3 - q2 - 1);
        if (l >= cap) l = cap - 1;
        memcpy(out, q2 + 1, l); out[l] = 0;
        return l;
    }
    const char *colon = memchr(k, ':', last + blen - k);
    const char *q2 = colon ? memchr(colon, '"', last + blen - colon) : NULL;
    if (!q2) return 0;
    const char *q3 = memchr(q2 + 1, '"', last + blen - q2 - 1);
    if (!q3) return 0;
    size_t l = (size_t)(q3 - q2 - 1);
    if (l >= cap) l = cap - 1;
    memcpy(out, q2 + 1, l); out[l] = 0;
    return l;
}

static int scrape_tokens(const char *html, size_t n, AimTok *t) {
    memset(t, 0, sizeof *t);
    attr_val(html, n, "data-ei", t->ei, sizeof t->ei);
    attr_val(html, n, "data-srtst", t->srtst, sizeof t->srtst);
    attr_val(html, n, " data-elrc", t->elrc, sizeof t->elrc);
    xsrf_val(html, n, t->xsrf, sizeof t->xsrf);
    return t->ei[0] && t->srtst[0] && t->elrc[0] && t->xsrf[0];
}

// ---------- token cache on the account ----------
static int tok_fresh(JVal *acctJson) {
    long at = jnum(jget(acctJson, "aimTokAt"), 0);
    return at && now_ms() - at < TOK_TTL_MS &&
           jstr(jget(acctJson, "aimEi")) && jstr(jget(acctJson, "aimSrtst")) &&
           jstr(jget(acctJson, "aimElrc")) && jstr(jget(acctJson, "aimXsrf"));
}

// fetch the AI Mode shell page and cache its tokens; force=1 ignores TTL
static int aim_bootstrap(JVal *acctJson, int force, char *err, size_t errlen) {
    if (!force && tok_fresh(acctJson)) return 0;
    const JVal *cookies = jget(acctJson, "cookies");
    if (!cookies || cookies->t != J_ARR || !cookies->len) {
        snprintf(err, errlen, "account_session_invalid: no cookies");
        return -1;
    }
    char *jar = jar_path(acctJson);
    seed_jar_if_empty(jar, acctJson);
    char *qe = urlenc("hi", 2);
    char url[512];
    snprintf(url, sizeof url, AIM_BASE "/search?udm=50&hl=en&q=%s", qe ? qe : "hi");
    free(qe);
    AResp r;
    long st = am_call(jar, url, NULL, &r, err, errlen);
    free(jar);
    int haveCached = jstr(jget(acctJson, "aimEi")) && jstr(jget(acctJson, "aimSrtst")) &&
                     jstr(jget(acctJson, "aimElrc")) && jstr(jget(acctJson, "aimXsrf"));
    if (st == -1) {
        sb_free(&r.body);
        // transport failure — stale tokens may still work on folif
        if (haveCached) { jobj_set(acctJson, "aimTokAt", jnum_new((double)now_ms())); return 0; }
        return -1;
    }
    if (st != 200) {
        sb_free(&r.body);
        // /search can be SG_REL-challenged while /async/folif still accepts
        // the previous page-load tokens — prefer them over failing outright
        if (haveCached) {
            jobj_set(acctJson, "aimTokAt", jnum_new((double)now_ms()));
            return 0;
        }
        if (st == 401 || st == 403) snprintf(err, errlen, "account_session_invalid: shell HTTP %ld", st);
        else snprintf(err, errlen, "shell HTTP %ld", st);
        return -1;
    }
    AimTok t;
    if (!scrape_tokens(r.body.b ? r.body.b : "", r.body.n, &t)) {
        sb_free(&r.body);
        if (haveCached) {
            jobj_set(acctJson, "aimTokAt", jnum_new((double)now_ms()));
            return 0;
        }
        snprintf(err, errlen, "shell page missing aimode tokens (layout changed?)");
        return -1;
    }
    sb_free(&r.body);
    jobj_set(acctJson, "aimEi", jstr_new(t.ei));
    jobj_set(acctJson, "aimSrtst", jstr_new(t.srtst));
    jobj_set(acctJson, "aimElrc", jstr_new(t.elrc));
    jobj_set(acctJson, "aimXsrf", jstr_new(t.xsrf));
    jobj_set(acctJson, "aimTokAt", jnum_new((double)now_ms()));
    jobj_set(acctJson, "status", jstr_new("active"));
    return 0;
}

// ---------- folif request ----------
static long folif_call(const char *jar, const char *q, JVal *acctJson,
                       AResp *r, char *err, size_t errlen) {
    const char *srtst = jstr(jget(acctJson, "aimSrtst"));
    const char *ei = jstr(jget(acctJson, "aimEi"));
    const char *elrc = jstr(jget(acctJson, "aimElrc"));
    const char *xsrf = jstr(jget(acctJson, "aimXsrf"));
    if (!srtst || !ei || !elrc || !xsrf) { snprintf(err, errlen, "no aimode tokens"); return -1; }
    char *eq = urlenc(q, strlen(q));
    char *easync = NULL;
    {
        SB a; sb_init(&a);
        sb_puts(&a, "_fmt:adl,_xsrf:"); sb_puts(&a, xsrf);
        easync = urlenc(a.b ? a.b : "", a.n);
        sb_free(&a);
    }
    // elrc/xsrf are base64url-ish but may contain '+'/'/' — encode them too
    char *eelrc = urlenc(elrc, strlen(elrc));
    char url[32768];
    snprintf(url, sizeof url,
        AIM_BASE "/async/folif?srtst=%s&ei=%s&yv=3&udm=50&cs=1&csuir=0&elrc=%s&q=%s"
        "&ved=1t%%3A244952&category=search-202&async=%s",
        srtst, ei, eelrc ? eelrc : "", eq ? eq : "", easync ? easync : "");
    free(eq); free(easync); free(eelrc);
    long st = am_call(jar, url, AIM_BASE "/search?udm=50", r, err, errlen);
    return st;
}

// ---------- answer HTML -> text ----------
// Region: after the "AI Mode reply for ..." </h3> up to the related-results
// expander. Strip comments/scripts/styles, tags -> whitespace, entities.
// remove every <open...close>...</close> block in place
static void strip_span(char *b, const char *open, const char *close) {
    char *p = b;
    size_t clen = strlen(close);
    while ((p = strstr(p, open)) != NULL) {
        char *gt = strchr(p, '>');
        char *e = gt ? strstr(gt + 1, close) : NULL;
        if (!e) { *p = 0; return; }
        memmove(p, e + clen, strlen(e + clen) + 1);
    }
}

static char *extract_answer(const char *html, size_t n) {
    if (!html || !n) return NULL;
    char *b = strndup(html, n);
    if (!b) return NULL;
    // locate the reply header
    char *h = strstr(b, "AI Mode reply");
    char *start = b;
    if (h) {
        char *he = strstr(h, "</h3>");
        start = he ? he + 5 : h + 13;
    }
    // cut at the related-results expander (back up to its enclosing '<')
    char *end = b + strlen(b);
    char *mk = strstr(start, "Show all related results");
    if (mk) {
        char *lt = mk;
        for (int i = 0; i < 800 && lt > start; i++, lt--)
            if (*lt == '<') { end = lt; break; }
        if (end == b + strlen(b)) end = mk;
    } else {
        char *m2 = strstr(start, "Copied to clipboard");
        if (m2) {
            char *lt = m2;
            for (int i = 0; i < 800 && lt > start; i--, lt--)
                if (*lt == '<') { end = lt; break; }
        }
    }
    *end = 0;
    // drop the header portion before start (shift down)
    if (start > b) {
        size_t sl = strlen(start);
        memmove(b, start, sl + 1);
    }
    // strip comments
    for (;;) {
        char *c = strstr(b, "<!--");
        if (!c) break;
        char *e = strstr(c + 4, "-->");
        if (!e) { *c = 0; break; }
        memmove(c, e + 3, strlen(e + 3) + 1);
    }
    strip_span(b, "<script", "</script>");
    strip_span(b, "<style", "</style>");
    // highlight markers are literal span text
    for (;;) {
        char *c = strstr(b, "[Highlight start]");
        if (c) { memmove(c, c + 16, strlen(c + 16) + 1); continue; }
        char *d = strstr(b, "[Highlight end]");
        if (d) { memmove(d, d + 15, strlen(d + 15) + 1); continue; }
        break;
    }
    // tags -> newline for block-ish closes, space otherwise
    {
        SB o; sb_init(&o);
        char *p = b;
        while (*p) {
            if (*p == '<') {
                char *gt = strchr(p, '>');
                if (!gt) break;
                size_t tl = (size_t)(gt - p + 1);
                int br = (tl >= 4 && (!memcmp(p, "</p", 3) || !memcmp(p, "</d", 3) ||
                           !memcmp(p, "</l", 3) || !memcmp(p, "</h", 3) ||
                           !memcmp(p, "<br", 3) || !memcmp(p, "</t", 3) ||
                           !memcmp(p, "</s", 3) || !memcmp(p, "</u", 3))) ? 1 : 0;
                if (br) sb_ch(&o, '\n'); else sb_ch(&o, ' ');
                p = gt + 1;
            } else {
                sb_ch(&o, *p++);
            }
        }
        free(b); b = sb_steal(&o);
    }
    // entity decode (common named + numeric)
    {
        SB o; sb_init(&o);
        for (char *p = b; *p;) {
            if (*p == '&') {
                char *sc = strchr(p, ';');
                if (sc && sc - p < 12) {
                    size_t el = (size_t)(sc - p + 1);
                    char ent[16]; memcpy(ent, p, el); ent[el] = 0;
                    const char *rep = NULL; char numbuf[8]; int num = -1;
                    if (!strcmp(ent, "&amp;")) rep = "&";
                    else if (!strcmp(ent, "&lt;")) rep = "<";
                    else if (!strcmp(ent, "&gt;")) rep = ">";
                    else if (!strcmp(ent, "&quot;")) rep = "\"";
                    else if (!strcmp(ent, "&#39;") || !strcmp(ent, "&apos;")) rep = "'";
                    else if (!strcmp(ent, "&nbsp;")) rep = " ";
                    else if (ent[1] == '#') {
                        if (ent[2] == 'x' || ent[2] == 'X') num = (int)strtol(ent + 3, NULL, 16);
                        else num = atoi(ent + 2);
                        if (num > 0 && num < 0x110000) {
                            // utf-8 encode
                            if (num < 0x80) { numbuf[0] = (char)num; numbuf[1] = 0; rep = numbuf; }
                            else if (num < 0x800) {
                                numbuf[0] = (char)(0xc0 | (num >> 6));
                                numbuf[1] = (char)(0x80 | (num & 63)); numbuf[2] = 0; rep = numbuf;
                            } else if (num < 0x10000) {
                                numbuf[0] = (char)(0xe0 | (num >> 12));
                                numbuf[1] = (char)(0x80 | ((num >> 6) & 63));
                                numbuf[2] = (char)(0x80 | (num & 63)); numbuf[3] = 0; rep = numbuf;
                            } else {
                                numbuf[0] = (char)(0xf0 | (num >> 18));
                                numbuf[1] = (char)(0x80 | ((num >> 12) & 63));
                                numbuf[2] = (char)(0x80 | ((num >> 6) & 63));
                                numbuf[3] = (char)(0x80 | (num & 63)); numbuf[4] = 0; rep = numbuf;
                            }
                        }
                    }
                    if (rep) { sb_puts(&o, rep); p = sc + 1; continue; }
                }
            }
            sb_ch(&o, *p++);
        }
        free(b); b = sb_steal(&o);
    }
    // collapse whitespace: newlines kept (max 2), spaces collapsed
    {
        SB o; sb_init(&o);
        int sp = 0;
        for (char *p = b; *p; p++) {
            if (*p == ' ' || *p == '\t' || *p == '\r') { sp = 1; continue; }
            if (*p == '\n') {
                if (o.n && o.b[o.n-1] != '\n') { sb_ch(&o, '\n'); }
                sp = 0; continue;
            }
            if (sp && o.n && o.b[o.n-1] != '\n') sb_ch(&o, ' ');
            sb_ch(&o, *p);
            sp = 0;
        }
        free(b); b = sb_steal(&o);
    }
    // trim
    char *s = b;
    while (*s == ' ' || *s == '\n') s++;
    size_t l = strlen(s);
    while (l && (s[l-1] == ' ' || s[l-1] == '\n')) s[--l] = 0;
    if (s != b) memmove(b, s, l + 1);
    // drop leading UI chrome lines (share/file-count buttons etc.)
    for (;;) {
        char *nl = strchr(b, '\n');
        size_t ll = nl ? (size_t)(nl - b) : strlen(b);
        char line[64];
        if (ll >= sizeof line) break;
        memcpy(line, b, ll); line[ll] = 0;
        int chrome = !strcmp(line, "Shared") || !strcmp(line, "Copy") ||
                     !strcmp(line, "Listen") || !strcmp(line, "Share") ||
                     (ll > 0 && line[ll-1] == 's' && strstr(line, " file"));
        if (!chrome) break;
        if (nl) memmove(b, nl + 1, strlen(nl + 1) + 1);
        else { *b = 0; break; }
    }
    if (!*b) { free(b); return NULL; }
    return b;
}

// ---------- models ----------
int aimode_refresh_models(JVal *acctJson, char *err, size_t errlen) {
    // bootstrap doubles as the session check + token warm; bridge accounts
    // have no google.com session so skip it entirely
    const char *bridge = jstr(jget(acctJson, "bridge"));
    if (!bridge || !*bridge) {
        if (aim_bootstrap(acctJson, 0, err, errlen)) return -1;
    }
    JVal *out = jarr_new();
    JVal *mo = jobj_new();
    jobj_set(mo, "id", jstr_new("aimode-auto"));
    jobj_set(mo, "name", jstr_new("AI Mode (Google Search)"));
    jobj_set(mo, "thinking", jbool_new(0));
    jobj_set(mo, "ctx", jnum_new(0));
    jarr_push(out, mo);
    // AI Mode's backend self-identifies as Gemini 4 Hydrogen — advertise the
    // id so strict model routing can pick this provider for hydrogen requests
    JVal *mh = jobj_new();
    jobj_set(mh, "id", jstr_new("gemini-4-hydrogen"));
    jobj_set(mh, "name", jstr_new("Gemini 4 Hydrogen (AI Mode)"));
    jobj_set(mh, "thinking", jbool_new(0));
    jobj_set(mh, "ctx", jnum_new(0));
    jarr_push(out, mh);
    jobj_set(acctJson, "models", out);
    jobj_set(acctJson, "modelsAt", jnum_new((double)now_ms()));
    return 0;
}

char *aimode_pick_model(const JVal *acctJson, const char *clientModel, int *thinkOut) {
    (void)acctJson;
    if (thinkOut) *thinkOut = 0;
    if (!clientModel || !*clientModel || !strcmp(clientModel, "auto") ||
        !strcmp(clientModel, "pool") || !strcmp(clientModel, "aimode"))
        return strdup("aimode-auto");
    // any explicit model request still maps to the single AI Mode slot
    return strdup("aimode-auto");
}

// ---------- bridge mode ----------
// account field "bridge": "http://host:port" -> the request is forwarded to a
// headless-browser backend (aimode-bridge) which drives a real AI Mode page.
// POST {"prompt": "..."} -> {"ok":true,"text":"..."}
static long bridge_call(const char *base, const char *prompt, AResp *r,
                        char *err, size_t errlen) {
    memset(r, 0, sizeof *r);
    sb_init(&r->body);
    JVal *body = jobj_new();
    jobj_set(body, "prompt", jstr_new(prompt ? prompt : ""));
    char *js = jdump(body);
    jfree(body);
    char url[600];
    snprintf(url, sizeof url, "%s/aim", base);
    CURL *h = curl_easy_init();
    if (!h) { free(js); snprintf(err, errlen, "curl init failed"); return -1; }
    curl_easy_setopt(h, CURLOPT_URL, url);
    curl_easy_setopt(h, CURLOPT_TIMEOUT, 220L);
    curl_easy_setopt(h, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(h, CURLOPT_POST, 1L);
    curl_easy_setopt(h, CURLOPT_POSTFIELDS, js);
    struct curl_slist *hdr = NULL;
    hdr = curl_slist_append(hdr, "content-type: application/json");
    curl_easy_setopt(h, CURLOPT_HTTPHEADER, hdr);
    curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, am_wr);
    curl_easy_setopt(h, CURLOPT_WRITEDATA, r);
    curl_easy_setopt(h, CURLOPT_HEADERFUNCTION, am_hdr);
    curl_easy_setopt(h, CURLOPT_HEADERDATA, r);
    CURLcode cc = curl_easy_perform(h);
    long realcode = 0;
    curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &realcode);
    if (realcode) r->status = realcode;
    curl_slist_free_all(hdr);
    curl_easy_cleanup(h);
    free(js);
    if (cc != CURLE_OK) { snprintf(err, errlen, "bridge request failed: %s", curl_easy_strerror(cc)); return -1; }
    return r->status;
}

// ---------- completion ----------
int aimode_complete(JVal *acctJson, const char *model, const char *promptText,
                    JVal *opts, ClaudeCB *cb, char *err, size_t errlen,
                    long *http_status, long *retryAfterMs) {
    (void)model; (void)opts;
    if (retryAfterMs) *retryAfterMs = 0;

    // bridge mode: forward to a headless-browser backend, no google.com calls
    const char *bridge = jstr(jget(acctJson, "bridge"));
    if (bridge && *bridge) {
        if (http_status) *http_status = 0;
        AResp r;
        long st = bridge_call(bridge, promptText ? promptText : "", &r, err, errlen);
        if (http_status) *http_status = st;
        if (st == -1) { sb_free(&r.body); return -1; }
        JVal *j = r.body.b ? jparse(r.body.b, r.body.n) : NULL;
        sb_free(&r.body);
        int ok = j && jbool(jget(j, "ok"), 0);
        const char *tj = j ? jstr(jget(j, "text")) : NULL;
        char *text = tj ? strdup(tj) : NULL;
        if (j) jfree(j);
        if (!ok || !text || !*text) {
            free(text);
            if (!err[0]) snprintf(err, errlen, "aimode bridge: no answer (HTTP %ld)", st);
            if (st == 429) return -2;
            return -1;
        }
        for (size_t i = 0; i < strlen(text); ) {
            size_t chunk = strlen(text) - i;
            if (chunk > 2000) chunk = 2000;
            char tmp[2001]; memcpy(tmp, text + i, chunk); tmp[chunk] = 0;
            if (emit_text_delta(cb, tmp)) { free(text); return -3; }
            i += chunk;
        }
        emit_block_stop(cb);
        free(text);
        return 0;
    }

    const JVal *cookies = jget(acctJson, "cookies");
    if (!cookies || cookies->t != J_ARR || !cookies->len) {
        snprintf(err, errlen, "account_session_invalid: no cookies");
        return -1;
    }
    if (aim_bootstrap(acctJson, 0, err, errlen)) return -1;

    // folif `q` rides in the URL — cap oversized prompts (head keeps the
    // tagged-DSL instructions, tail keeps the freshest context)
    const char *q = promptText ? promptText : "";
    char *qbuf = NULL;
    if (strlen(q) > PROMPT_CAP) {
        size_t head = 8000, tail = PROMPT_CAP - head - 64;
        size_t ql = strlen(q);
        SB t; sb_init(&t);
        sb_putn(&t, q, head);
        sb_puts(&t, "\n\n[... earlier context truncated for transport ...]\n\n");
        sb_putn(&t, q + ql - tail, tail);
        qbuf = sb_steal(&t);
        q = qbuf;
    }

    char *jar = jar_path(acctJson);
    seed_jar_if_empty(jar, acctJson);
    AResp r;
    long st = folif_call(jar, q, acctJson, &r, err, errlen);

    // stale tokens -> one re-scrape + retry
    if (st == 400) {
        sb_free(&r.body);
        char berr[256] = {0};
        if (aim_bootstrap(acctJson, 1, berr, sizeof berr) == 0)
            st = folif_call(jar, q, acctJson, &r, err, errlen);
        else if (!err[0]) snprintf(err, errlen, "%s", berr);
    }
    free(jar);
    free(qbuf);

    if (retryAfterMs) *retryAfterMs = r.retryMs;
    if (http_status) *http_status = st;
    int rc = 0;
    if (st == -1) rc = -1;
    else if (st == 429) { snprintf(err, errlen, "rate limited%s%s", err[0] ? ": " : "", err); rc = -2; }
    else if (st == 401 || st == 403) {
        snprintf(err, errlen, "account_session_invalid: HTTP %ld", st);
        rc = -1;
    } else if (st == 400) {
        snprintf(err, errlen, "aimode request rejected (HTTP 400)%s%s", err[0] ? ": " : "", err);
        rc = -1;
    } else if (st != 200) {
        rc = -1;
    } else {
        char *ans = extract_answer(r.body.b ? r.body.b : "", r.body.n);
        if (!ans || !*ans) {
            snprintf(err, errlen, "aimode: no answer in response");
            rc = -1;
        } else {
            // stream the answer in ~2KB chunks so clients see progress
            for (size_t i = 0; i < strlen(ans) && !rc; ) {
                size_t chunk = strlen(ans) - i;
                if (chunk > 2000) chunk = 2000;
                char tmp[2001]; memcpy(tmp, ans + i, chunk); tmp[chunk] = 0;
                if (emit_text_delta(cb, tmp)) rc = -3;
                i += chunk;
            }
            if (rc == 0) emit_block_stop(cb);
            free(ans);
            rc = rc == -3 ? -3 : 0;
        }
    }
    sb_free(&r.body);
    return rc;
}
