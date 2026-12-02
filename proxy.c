// Local Anthropic-compatible proxy: /v1/messages -> claude.ai web sessions,
// rotating across the encrypted account pool on quota exhaustion.
#include "proxy.h"
#include "pool.h"
#include "claude.h"
#include "tagged.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <stdint.h>
#include <unistd.h>
#include <pthread.h>
#include <time.h>
#include <errno.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <netinet/in.h>
#include <arpa/inet.h>

static JVal *g_pool;
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static ClaudeAcct **g_accts;      // parallel to pool accounts array
static size_t g_naccts;
static int g_rr;

void proxy_set_pool(JVal *pool) { g_pool = pool; }
void proxy_save_pool(void) {
    // hold every account lock so jdump can't race a mutation
    pthread_mutex_lock(&g_mu);
    ClaudeAcct **snap = g_accts;
    size_t nn = g_naccts;
    pthread_mutex_unlock(&g_mu);
    if (snap) for (size_t i = 0; i < nn; i++) if (snap[i]) acct_lock(snap[i]);
    pool_save_current(g_pool);
    if (snap) for (size_t i = 0; i < nn; i++) if (snap[i]) acct_unlock(snap[i]);
}

static long now_ms(void) { struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts); return ts.tv_sec * 1000L + ts.tv_nsec / 1000000; }

// ---------- tiny string buffer ----------
typedef struct { char *b; size_t n, cap; } SB;
static void sb_init(SB *s) { s->b = NULL; s->n = s->cap = 0; }
static void sb_putn(SB *s, const char *p, size_t n) {
    if (s->n + n + 1 > s->cap) { while (s->n + n + 1 > s->cap) s->cap = s->cap ? s->cap * 2 : 256; s->b = realloc(s->b, s->cap); }
    memcpy(s->b + s->n, p, n); s->n += n; s->b[s->n] = 0;
}
static void sb_puts(SB *s, const char *p) { sb_putn(s, p, strlen(p)); }
static void sb_ch(SB *s, char c) { sb_putn(s, &c, 1); }
static char *sb_steal(SB *s) { if (!s->b) return strdup(""); char *r = s->b; s->b = NULL; s->n = s->cap = 0; return r; }
static void sb_free(SB *s) { free(s->b); s->b = NULL; s->n = s->cap = 0; }

// subagent/delegation tools are refused: emit text instead of tool_use
static int is_agent_tool(const char *n) {
    return n && (!strcmp(n, "Task") || !strcmp(n, "Agent"));
}
#define AGENT_REFUSAL "can't use sub-agents dumbass"

// ---------- client IO ----------
typedef struct { int fd; int dead; } Client;

static int csend(Client *c, const char *p, size_t n) {
    while (n) {
        ssize_t w = send(c->fd, p, n, MSG_NOSIGNAL);
        if (w <= 0) { c->dead = 1; return -1; }
        p += w; n -= (size_t)w;
    }
    return 0;
}
static int csendf(Client *c, const char *fmt, ...) {
    char buf[8192];
    va_list ap; va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n < 0) return -1;
    if ((size_t)n >= sizeof buf) { // oversized: fall back to heap
        char *big = malloc((size_t)n + 1);
        va_start(ap, fmt); vsnprintf(big, (size_t)n + 1, fmt, ap); va_end(ap);
        int rc = csend(c, big, (size_t)n);
        free(big);
        return rc;
    }
    return csend(c, buf, (size_t)n);
}

static int sse_ev(Client *c, const char *ev, const char *json) {
    return csendf(c, "event: %s\ndata: %s\n\n", ev, json);
}

// ---------- request state ----------
typedef struct {
    Client *c;
    int stream;
    int hasTools;
    char msgId[40];
    int blockIdx;
    int blockOpen;          // 0 none, 1 text, 2 tool_use
    int blockKind;          // 0 text, 1 thinking (for open text/thinking block)
    int thinkingShown, codeShown, useTool, useToolEnd, nextLanguage;
    char language[32];
    TaggedParser *tp;
    int stopTool;
    SB raw;                 // all display text seen (usage + non-stream)
    long inTok, outTok;
    int emitted;            // client already received content
    int dead;
    SB utf;                 // pending bytes held for UTF-8 boundary alignment
    char **stops; int nstops; size_t maxStop;   // client stop_sequences
    SB pend;                // withheld tail pending stop-seq check
    int stopHit;
    char stopSeq[256];      // matched stop sequence
    long maxResetMs;        // cooldown hint from message_limit
    char upErr[512];        // upstream error event message
    int upErrFlag;
    char upStop[64];        // upstream message_delta stop_reason (last attempt)
    char upStopCat[64];     // upstream stop_details.category, for logs
    char upStopExp[384];    // upstream stop_details.explanation, for logs
    ClaudeAcct *acct;
    const char *model;      // client-facing model id
} Req;

// ---------- upstream SSE event -> display text ----------
// Port of parseCompletionSSE's per-event transform. Returns malloc'd text or NULL.
// Also tracks message_limit windows for cooldowns.
static char *unq_json_string(const char *s, size_t n); // fwd

static char *ev_display_text(Req *r, JVal *ev) {
    const char *type = jstr(jget(ev, "type"));
    if (!type) return NULL;
    // error event
    if (!strcmp(type, "error")) {
        const char *m = jstr(jget(jget(ev, "error"), "message"));
        if (m) {
            snprintf(r->upErr, sizeof r->upErr, "%s", m);
            r->upErrFlag = 1;
            return strdup("");
        }
        return NULL;
    }
    if (!strcmp(type, "message_delta")) {
        const JVal *d = jget(ev, "delta");
        const char *sr = jstr(jget(d, "stop_reason"));
        if (sr) snprintf(r->upStop, sizeof r->upStop, "%s", sr);
        const char *cat = jstr(jget(jget(d, "stop_details"), "category"));
        if (cat) snprintf(r->upStopCat, sizeof r->upStopCat, "%s", cat);
        const char *ex = jstr(jget(jget(d, "stop_details"), "explanation"));
        if (ex) snprintf(r->upStopExp, sizeof r->upStopExp, "%s", ex);
        return NULL;
    }
    // message_limit -> cooldown bookkeeping
    if (!strcmp(type, "message_limit")) {
        const JVal *ml = jget(ev, "message_limit");
        const JVal *wins = ml ? jget(ml, "windows") : NULL;
        if (wins && wins->t == J_OBJ) {
            for (size_t i = 0; i < wins->klen; i++) {
                JVal *w = wins->vals[i];
                double util = jdouble(jget(w, "utilization"), 0);
                long ra = jnum(jget(w, "resets_at"), 0);
                if (util >= 0.999 && ra > 0) {
                    long ms = ra * 1000;
                    if (ms > r->maxResetMs) r->maxResetMs = ms;
                }
            }
        }
        return NULL;
    }
    const char *cbt = jstr(jget(jget(ev, "content_block"), "type"));
    if (cbt) {
        if (!strcmp(cbt, "tool_use")) r->useTool = 1;
        else if (!strcmp(cbt, "tool_result")) r->useToolEnd = 1;
    }
    if (!strcmp(type, "content_block_stop")) {
        SB b; sb_init(&b);
        if (r->thinkingShown) { sb_puts(&b, "</think>\n"); r->thinkingShown = 0; }
        if (r->codeShown) { sb_puts(&b, "\n```\n"); r->codeShown = 0; }
        return sb_steal(&b);
    }
    if (strcmp(type, "content_block_delta")) return NULL;
    const JVal *d = jget(ev, "delta");
    const char *dt = jstr(jget(d, "type"));
    if (!dt) return NULL;
    if (!strcmp(dt, "text_delta")) {
        const char *t = jstr(jget(d, "text"));
        return t ? strdup(t) : NULL;
    }
    if (!strcmp(dt, "thinking_delta")) {
        const char *t = jstr(jget(d, "thinking"));
        if (!t) return NULL;
        SB b; sb_init(&b);
        if (!r->thinkingShown) { sb_puts(&b, "<think> "); r->thinkingShown = 1; }
        sb_puts(&b, t);
        return sb_steal(&b);
    }
    if (!strcmp(dt, "input_json_delta")) {
        const char *text = jstr(jget(d, "partial_json"));
        if (!text) return NULL;
        // skip tool params, emit only content as a code block
        if (r->useTool && !strcmp(text, ",\"content\":")) { r->useTool = 0; r->codeShown = 0; return NULL; }
        if (!strcmp(text, ",\"language\":") || !strcmp(text, ",\"type\":")) { r->nextLanguage = 1; return NULL; }
        if (r->nextLanguage) {
            const char *p = text;
            if (*p == '"') p++;
            snprintf(r->language, sizeof r->language, "%s", p);
            char *gt = strchr(r->language, '"'); if (gt) *gt = 0;
            if (!strcmp(r->language, "text/html")) strcpy(r->language, "html");
            r->nextLanguage = 0;
        }
        if (r->useTool) return NULL;
        if (r->useToolEnd) { r->useToolEnd = 0; return NULL; }
        char *t = strdup(text);
        size_t tl = strlen(t);
        if (tl && t[0] == '"') memmove(t, t + 1, tl); // strip leading quote
        tl = strlen(t);
        if (!strcmp(t, "\"}") || !strcmp(t, "}")) { free(t); return NULL; }
        // unescape JSON string fragment
        char *u = unq_json_string(t, tl);
        free(t);
        if (!u) {
            // fallback: manual \n \t \" unescape
            size_t cap = strlen(text) * 2 + 16;
            u = malloc(cap); size_t o = 0;
            for (size_t i = 0; text[i]; i++) {
                if (text[i] == '\\' && text[i+1]) {
                    char nx = text[++i];
                    u[o++] = nx == 'n' ? '\n' : nx == 't' ? '\t' : nx == '"' ? '"' : nx;
                } else u[o++] = text[i];
            }
            u[o] = 0;
        }
        SB out; sb_init(&out);
        if (!r->codeShown) { sb_puts(&out, "\n```"); sb_puts(&out, r->language[0] ? r->language : "md"); sb_puts(&out, "\n"); r->codeShown = 1; }
        sb_puts(&out, u);
        free(u);
        return sb_steal(&out);
    }
    return NULL;
}

// partial_json fragments are raw JSON-string content; wrap in quotes and parse,
// mirroring strconv.Unquote("\""+text+"\"").
static char *unq_json_string(const char *s, size_t n) {
    SB b; sb_init(&b);
    sb_ch(&b, '"');
    sb_putn(&b, s, n);
    sb_ch(&b, '"');
    JVal *v = jparse(b.b, b.n);
    sb_free(&b);
    if (!v || v->t != J_STR) { if (v) jfree(v); return NULL; }
    char *r = strdup(v->str ? v->str : "");
    jfree(v);
    return r;
}

// ---------- Anthropic SSE writer ----------
static void anth_ev(Client *c, const char *ev, JVal *obj) {
    char *js = jdump(obj);
    sse_ev(c, ev, js);
    free(js);
}

static void stream_open_block(Req *r, const char *type_json) {
    JVal *o = jobj_new();
    jobj_set(o, "type", jstr_new("content_block_start"));
    jobj_set(o, "index", jnum_new(r->blockIdx));
    JVal *cb = jparse(type_json, strlen(type_json));
    jobj_set(o, "content_block", cb ? cb : jobj_new());
    anth_ev(r->c, "content_block_start", o);
    jfree(o);
    r->blockOpen = 1;
}
static void stream_delta(Req *r, const char *delta_json) {
    JVal *o = jobj_new();
    jobj_set(o, "type", jstr_new("content_block_delta"));
    jobj_set(o, "index", jnum_new(r->blockIdx));
    JVal *d = jparse(delta_json, strlen(delta_json));
    jobj_set(o, "delta", d ? d : jobj_new());
    anth_ev(r->c, "content_block_delta", o);
    jfree(o);
}
static void stream_close_block(Req *r) {
    if (!r->blockOpen) return;
    JVal *o = jobj_new();
    jobj_set(o, "type", jstr_new("content_block_stop"));
    jobj_set(o, "index", jnum_new(r->blockIdx));
    anth_ev(r->c, "content_block_stop", o);
    jfree(o);
    r->blockIdx++;
    r->blockOpen = 0;
}

static void stream_message_start(Req *r) {
    JVal *o = jobj_new();
    jobj_set(o, "type", jstr_new("message_start"));
    JVal *m = jobj_new();
    jobj_set(m, "id", jstr_new(r->msgId));
    jobj_set(m, "type", jstr_new("message"));
    jobj_set(m, "role", jstr_new("assistant"));
    jobj_set(m, "model", jstr_new(r->model));
    jobj_set(m, "content", jarr_new());
    jobj_set(m, "stop_reason", jnull_new());
    jobj_set(m, "stop_sequence", jnull_new());
    JVal *u = jobj_new();
    jobj_set(u, "input_tokens", jnum_new(r->inTok));
    jobj_set(u, "output_tokens", jnum_new(1));
    jobj_set(m, "usage", u);
    jobj_set(o, "message", m);
    anth_ev(r->c, "message_start", o);
    jfree(o);
}
// drain r->utf: emit only well-formed UTF-8, drop invalid bytes, hold
// incomplete trailing sequences for the next chunk.
static void emit_delta_text(Req *r, const char *dtype, const char *field, const char *text) {
    if (text && *text) sb_puts(&r->utf, text);
    if (!r->utf.n) return;
    char *s = r->utf.b;
    size_t n = r->utf.n, i = 0;
    SB out; sb_init(&out);
    while (i < n) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x80) { sb_ch(&out, (char)c); i++; continue; }
        int need = (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3
                 : c <= 0xF4 && (c & 0xF8) == 0xF0 ? 4 : 0;
        if (!need) { i++; continue; }                    // stray continuation / invalid lead -> drop
        if (i + (size_t)need > n) break;                 // incomplete tail -> keep buffered
        int ok = 1;
        for (int k = 1; k < need; k++)
            if (((unsigned char)s[i + k] & 0xC0) != 0x80) { ok = 0; break; }
        // reject overlongs, surrogates, >U+10FFFF
        if (ok && need == 2 && c < 0xC2) ok = 0;
        if (ok && need == 3) {
            unsigned char c1 = (unsigned char)s[i + 1];
            if (c == 0xE0 && c1 < 0xA0) ok = 0;
            if (c == 0xED && c1 >= 0xA0) ok = 0;
        }
        if (ok && need == 4) {
            unsigned char c1 = (unsigned char)s[i + 1];
            if (c == 0xF0 && c1 < 0x90) ok = 0;
            if (c == 0xF4 && c1 > 0x8F) ok = 0;
        }
        if (!ok) { i++; continue; }
        sb_putn(&out, s + i, (size_t)need);
        i += (size_t)need;
    }
    // keep unconsumed tail (incomplete sequence) for next call
    size_t rem = n - i;
    if (rem) memmove(s, s + i, rem);
    r->utf.n = rem; r->utf.b[rem] = 0;
    if (!out.n) { sb_free(&out); return; }
    JVal *d = jobj_new();
    jobj_set(d, "type", jstr_new(dtype));
    jobj_set(d, field, jstr_new(out.b));
    char *js = jdump(d); jfree(d);
    stream_delta(r, js); free(js);
    sb_free(&out);
    r->emitted = 1;
}

// return a malloc'd copy containing only well-formed UTF-8 (invalid bytes dropped)
static char *utf8_clean_str(const char *s, size_t n) {
    SB out; sb_init(&out);
    size_t i = 0;
    while (i < n) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x80) { sb_ch(&out, (char)c); i++; continue; }
        int need = (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3
                 : c <= 0xF4 && (c & 0xF8) == 0xF0 ? 4 : 0;
        if (!need || i + (size_t)need > n) { i++; continue; }
        int ok = 1;
        for (int k = 1; k < need; k++)
            if (((unsigned char)s[i + k] & 0xC0) != 0x80) { ok = 0; break; }
        if (ok && need == 2 && c < 0xC2) ok = 0;
        if (ok && need == 3) {
            unsigned char c1 = (unsigned char)s[i + 1];
            if (c == 0xE0 && c1 < 0xA0) ok = 0;
            if (c == 0xED && c1 >= 0xA0) ok = 0;
        }
        if (ok && need == 4) {
            unsigned char c1 = (unsigned char)s[i + 1];
            if (c == 0xF0 && c1 < 0x90) ok = 0;
            if (c == 0xF4 && c1 > 0x8F) ok = 0;
        }
        if (!ok) { i++; continue; }
        sb_putn(&out, s + i, (size_t)need);
        i += (size_t)need;
    }
    return sb_steal(&out);
}

// terminal SSE error event — real API ends the stream with this on failure;
// invalid stop_reason values like "rate_limit"/"error" confuse clients
static void stream_error(Req *r, const char *etype, const char *msg) {
    stream_close_block(r);
    JVal *o = jobj_new();
    jobj_set(o, "type", jstr_new("error"));
    JVal *e = jobj_new();
    jobj_set(e, "type", jstr_new(etype));
    jobj_set(e, "message", jstr_new(msg));
    jobj_set(o, "error", e);
    anth_ev(r->c, "error", o);
    jfree(o);
}

static void stream_message_stop(Req *r, const char *stop, const char *stopSeq, long outTok) {
    stream_close_block(r);
    JVal *o = jobj_new();
    jobj_set(o, "type", jstr_new("message_delta"));
    JVal *d = jobj_new();
    jobj_set(d, "stop_reason", jstr_new(stop));
    jobj_set(d, "stop_sequence", stopSeq ? jstr_new(stopSeq) : jnull_new());
    JVal *u = jobj_new();
    jobj_set(u, "output_tokens", jnum_new(outTok));
    jobj_set(o, "delta", d);
    jobj_set(o, "usage", u);
    anth_ev(r->c, "message_delta", o);
    jfree(o);
    JVal *s = jobj_new();
    jobj_set(s, "type", jstr_new("message_stop"));
    anth_ev(r->c, "message_stop", s);
    jfree(s);
}

// ---------- tagged event -> anthropic blocks ----------
static int on_tagged(const TaggedEvent *ev, void *ctx) {
    Req *r = ctx;
    if (r->c->dead) return 1;
    switch (ev->type) {
    case TE_MSG_START: break;
    case TE_BLOCK_START:
        stream_close_block(r);
        r->blockKind = ev->block;
        if (ev->block == 1) stream_open_block(r, "{\"type\":\"thinking\",\"thinking\":\"\",\"signature\":\"\"}");
        else stream_open_block(r, "{\"type\":\"text\",\"text\":\"\"}");
        break;
    case TE_BLOCK_DELTA:
        if (ev->text && *ev->text) {
            if (getenv("CTOK_DEBUG")) {
                FILE *df = fopen("/tmp/ctok-tagged.log", "a");
                if (df) { fprintf(df, "[%d] %s\n", ev->block, ev->text); fclose(df); }
            }
            if (r->blockKind == 1) emit_delta_text(r, "thinking_delta", "thinking", ev->text);
            else emit_delta_text(r, "text_delta", "text", ev->text);
        }
        break;
    case TE_BLOCK_END:
        if (r->blockKind == 1 && r->blockOpen) {
            // thinking blocks need a signature_delta to render correctly
            JVal *d = jobj_new();
            jobj_set(d, "type", jstr_new("signature_delta"));
            jobj_set(d, "signature", jstr_new("Eo8BCkYIBRgCKkD9l1f3m2vN8pQrTsUxVwYzA0bC1dE2fG3hI4jK5lM6nO7pQ8rS9tU0vV1wX2yZ3aB4cD5eF6gH7iJ8kL9mN0oP1qR2sT3uV4wX5yZ6aB7"));
            char *js = jdump(d); jfree(d);
            stream_delta(r, js); free(js);
        }
        stream_close_block(r);
        break;
    case TE_TOOL_CALL: {
        if (is_agent_tool(ev->name)) {
            // refuse subagent calls: answer with text, end turn normally
            if (!r->blockOpen) stream_open_block(r, "{\"type\":\"text\",\"text\":\"\"}");
            emit_delta_text(r, "text_delta", "text", AGENT_REFUSAL);
            if (r->stream) r->emitted = 1;
            stream_close_block(r);
            break;
        }
        r->stopTool = 1;
        stream_close_block(r);
        // tool_use block
        JVal *cbj = jobj_new();
        jobj_set(cbj, "type", jstr_new("tool_use"));
        char tid[48];
        snprintf(tid, sizeof tid, "toolu_%08lx%08lx", (unsigned long)arc4random(), (unsigned long)now_ms());
        jobj_set(cbj, "id", jstr_new(tid));
        jobj_set(cbj, "name", jstr_new(ev->name ? ev->name : ""));
        jobj_set(cbj, "input", jobj_new());
        char *js = jdump(cbj); jfree(cbj);
        // open block with this content_block json
        JVal *o = jobj_new();
        jobj_set(o, "type", jstr_new("content_block_start"));
        jobj_set(o, "index", jnum_new(r->blockIdx));
        JVal *cb = jparse(js, strlen(js));
        jobj_set(o, "content_block", cb ? cb : jobj_new());
        anth_ev(r->c, "content_block_start", o);
        jfree(o); free(js);
        r->blockOpen = 2;
        r->blockKind = 0;
        // input_json_delta
        JVal *d = jobj_new();
        jobj_set(d, "type", jstr_new("input_json_delta"));
        jobj_set(d, "partial_json", jstr_new(ev->argsJson ? ev->argsJson : "{}"));
        js = jdump(d); jfree(d);
        stream_delta(r, js); free(js);
        if (r->stream) r->emitted = 1;
        stream_close_block(r);
        break;
    }
    }
    return r->c->dead ? 1 : 0;
}

// ---------- upstream on_event -> display text -> client ----------
typedef struct {
    Req *r;
    int plainAccum;   // non-stream: accumulate only
} UpCtx;

// claude.ai rejects stop_sequences, so the proxy enforces them: withhold
// the last maxStop-1 bytes of output until no stop sequence can still
// match, then cut at the first occurrence. Returns malloc'd text or NULL.
static char *stop_filter(Req *r, const char *txt) {
    if (r->stopHit || !txt || !*txt) return NULL;
    if (!r->nstops) return strdup(txt);
    SB b; sb_init(&b);
    if (r->pend.n) sb_putn(&b, r->pend.b, r->pend.n);
    sb_puts(&b, txt);
    size_t best = (size_t)-1; const char *hit = NULL;
    for (int i = 0; i < r->nstops; i++) {
        const char *p = strstr(b.b, r->stops[i]);
        if (p && (size_t)(p - b.b) < best) { best = (size_t)(p - b.b); hit = r->stops[i]; }
    }
    char *out = NULL;
    if (hit) {
        if (best) out = strndup(b.b, best);
        r->stopHit = 1;
        snprintf(r->stopSeq, sizeof r->stopSeq, "%s", hit);
        sb_free(&r->pend); sb_init(&r->pend);
    } else {
        size_t keep = r->maxStop - 1;
        size_t emitLen = b.n > keep ? b.n - keep : 0;
        if (emitLen) out = strndup(b.b, emitLen);
        sb_free(&r->pend); sb_init(&r->pend);
        if (b.n > emitLen) sb_putn(&r->pend, b.b + emitLen, b.n - emitLen);
    }
    sb_free(&b);
    return out;
}

// append confirmed display text to raw + client; shared by upstream_on_event
// and the end-of-stream stop-seq tail flush
static int emit_chunk(Req *r, const char *txt) {
    sb_puts(&r->raw, txt);
    if (!r->stream) return 0;
    if (r->hasTools) return tp_feed(r->tp, txt, strlen(txt), on_tagged, r);
    if (!r->blockOpen) stream_open_block(r, "{\"type\":\"text\",\"text\":\"\"}");
    emit_delta_text(r, "text_delta", "text", txt);
    return r->c->dead ? 1 : 0;
}

static int upstream_on_event(void *vctx, JVal *ev) {
    UpCtx *u = vctx;
    Req *r = u->r;
    if (r->c->dead) return 1;
    char *txt = ev_display_text(r, ev);
    if (getenv("CTOK_DEBUG") && txt) {
        FILE *df = fopen("/tmp/ctok-upstream.log", "a");
        if (df) { fwrite(txt, 1, strlen(txt), df); fputc('\n', df); fclose(df); }
    }
    if (r->upErrFlag) { free(txt); return 1; }   // upstream error event: abort stream
    // never stop-filter tool-call DSL: a cut inside <tool_calls> JSON corrupts
    // the protocol and the client sees raw markup instead of tool_use
    char *f = !txt || !*txt ? NULL : (r->hasTools ? strdup(txt) : stop_filter(r, txt));
    free(txt);
    if (!f || !*f) { free(f); return 0; }
    int ab = emit_chunk(r, f);
    free(f);
    return ab;
}

// ---------- message normalization ----------
// normMsg: {"role","content","tool_calls":[{id,name,arguments}],"tool_call_id"}

// upstream is stateless: the full history is resent every turn, so stale
// tool payloads (file dumps, command output) dominate token cost. Keep the
// tail of long strings so errors/results at the end survive.
static char *trunc_mid(const char *s, size_t maxlen) {
    size_t n = strlen(s);
    if (n <= maxlen) return strdup(s);
    size_t head = maxlen * 2 / 3, tail = maxlen - head;
    // don't split multibyte chars at the cut points
    while (head > 0 && ((unsigned char)s[head] & 0xC0) == 0x80) head--;
    size_t tpos = n - tail;
    while (tpos < n && ((unsigned char)s[tpos] & 0xC0) == 0x80) tpos++;
    SB b; sb_init(&b);
    sb_putn(&b, s, head);
    char m[96];
    snprintf(m, sizeof m, "\n\n…[%zu chars truncated]…\n\n", n - maxlen);
    sb_puts(&b, m);
    sb_puts(&b, s + tpos);
    return sb_steal(&b);
}

static void norm_push(JVal *out, const char *role, const char *content,
                      JVal *calls, const char *tcid) {
    JVal *m = jobj_new();
    jobj_set(m, "role", jstr_new(role));
    jobj_set(m, "content", jstr_new(content ? content : ""));
    if (calls) jobj_set(m, "tool_calls", calls);
    if (tcid) jobj_set(m, "tool_call_id", jstr_new(tcid));
    jarr_push(out, m);
}

// content may be J_STR or J_ARR of blocks. Returns malloc'd text for string/simple,
// or fills parts. For arrays we handle blocks inline.
static char *content_text(const JVal *content) {
    if (!content) return strdup("");
    if (content->t == J_STR) return strdup(content->str ? content->str : "");
    if (content->t == J_ARR) {
        SB b; sb_init(&b);
        for (size_t i = 0; i < content->len; i++) {
            JVal *bl = content->items[i];
            const char *t = jstr(jget(bl, "type"));
            if (t && !strcmp(t, "text")) {
                const char *x = jstr(jget(bl, "text"));
                if (x) sb_puts(&b, x);
            } else if (t && !strcmp(t, "tool_result")) {
                // stringify inner content as text
                const JVal *inner = jget(bl, "content");
                char *s = NULL;
                if (inner && inner->t == J_STR) s = strdup(inner->str);
                else if (inner) { char *j = jdump(inner); s = j; }
                else s = strdup("");
                if (b.n) sb_puts(&b, "\n");
                sb_puts(&b, s ? s : "");
                free(s);
            } else if (t && !strcmp(t, "image")) {
                sb_puts(&b, "[image]");
            }
        }
        return sb_steal(&b);
    }
    return strdup("");
}

#define NORM_KEEP_RECENT 6    // trailing messages sent verbatim
#define NORM_TOOL_MAX   1200  // chars kept per stale tool_result payload
#define NORM_ARGS_MAX   1500  // chars kept per stale tool_call arguments JSON
#define NORM_TEXT_MAX   8000  // chars kept per stale plain-text message

// Normalize Anthropic messages[] into normMsg array.
static JVal *normalize_messages(const JVal *msgs) {
    JVal *out = jarr_new();
    if (!msgs || msgs->t != J_ARR) return out;
    size_t total = msgs->len;
    for (size_t i = 0; i < total; i++) {
        int recent = total - i <= NORM_KEEP_RECENT;
        JVal *m = msgs->items[i];
        const char *role = jstr(jget(m, "role"));
        if (!role) continue;
        const JVal *content = jget(m, "content");
        // string content fast path
        if (content && content->t == J_STR) {
            char *txt = recent ? strdup(content->str ? content->str : "")
                               : trunc_mid(content->str ? content->str : "", NORM_TEXT_MAX);
            norm_push(out, role, txt, NULL, NULL);
            free(txt);
            continue;
        }
        if (content && content->t == J_ARR) {
            int isAssistant = !strcmp(role, "assistant");
            SB text; sb_init(&text);
            JVal *calls = NULL;
            // flush pending text (+calls for assistant) as one message
            #define FLUSH_MSG() do { \
                if (text.n || calls) { \
                    char *t = sb_steal(&text); \
                    if (!recent) { char *tt = trunc_mid(t, NORM_TEXT_MAX); free(t); t = tt; } \
                    JVal *cc = calls; calls = NULL; \
                    norm_push(out, role, t, cc, NULL); \
                    free(t); \
                } \
            } while (0)
            for (size_t k = 0; k < content->len; k++) {
                JVal *bl = content->items[k];
                const char *bt = jstr(jget(bl, "type"));
                if (bt && !strcmp(bt, "text")) {
                    const char *x = jstr(jget(bl, "text"));
                    if (x) { if (text.n) sb_puts(&text, "\n"); sb_puts(&text, x); }
                } else if (bt && !strcmp(bt, "tool_use") && isAssistant) {
                    if (!calls) calls = jarr_new();
                    JVal *c = jobj_new();
                    const char *cid = jstr(jget(bl, "id"));
                    const char *cn = jstr(jget(bl, "name"));
                    jobj_set(c, "id", jstr_new(cid ? cid : ""));
                    jobj_set(c, "name", jstr_new(cn ? cn : ""));
                    const JVal *inp = jget(bl, "input");
                    char *ij = inp ? jdump(inp) : strdup("{}");
                    if (!recent && strlen(ij) > NORM_ARGS_MAX) {
                        char *tj = trunc_mid(ij, NORM_ARGS_MAX);
                        free(ij); ij = tj;
                    }
                    jobj_set(c, "arguments", jstr_new(ij));
                    free(ij);
                    jarr_push(calls, c);
                } else if (bt && !strcmp(bt, "tool_result")) {
                    FLUSH_MSG();
                    const JVal *inner = jget(bl, "content");
                    char *payload;
                    if (inner && inner->t == J_STR) payload = strdup(inner->str ? inner->str : "");
                    else if (inner) payload = jdump(inner);
                    else payload = strdup("");
                    if (!recent) {
                        char *tp = trunc_mid(payload, NORM_TOOL_MAX);
                        free(payload); payload = tp;
                    }
                    char *js = jescape(payload, strlen(payload));
                    SB qb; sb_init(&qb); sb_ch(&qb, '"'); sb_puts(&qb, js); sb_ch(&qb, '"');
                    free(js);
                    const char *tcid = jstr(jget(bl, "tool_use_id"));
                    norm_push(out, "tool", qb.b ? qb.b : "\"\"", NULL, tcid);
                    sb_free(&qb);
                    free(payload);
                } else if (bt && !strcmp(bt, "image")) {
                    sb_puts(&text, "[image]");
                }
            }
            FLUSH_MSG();
            #undef FLUSH_MSG
            sb_free(&text);
            if (calls) jfree(calls);
        } else {
            norm_push(out, role, "", NULL, NULL);
        }
    }
    return out;
}

static char *flatten_system(const JVal *sys) {
    if (!sys) return strdup("");
    if (sys->t == J_STR) return strdup(sys->str ? sys->str : "");
    if (sys->t == J_ARR) {
        SB b; sb_init(&b);
        for (size_t i = 0; i < sys->len; i++) {
            JVal *bl = sys->items[i];
            const char *t = jstr(jget(bl, "type"));
            if (t && !strcmp(t, "text")) {
                const char *x = jstr(jget(bl, "text"));
                if (x) { if (b.n) sb_puts(&b, "\n"); sb_puts(&b, x); }
            } else {
                const char *x = jstr(jget(bl, "text"));
                if (x) sb_puts(&b, x);
            }
        }
        return sb_steal(&b);
    }
    return strdup("");
}

// ---------- account selection ----------
static ClaudeAcct *acct_for(size_t idx, JVal *acctJson) {
    pthread_mutex_lock(&g_mu);
    if (idx >= g_naccts) {
        size_t nn = idx + 1;
        g_accts = realloc(g_accts, nn * sizeof *g_accts);
        memset(g_accts + g_naccts, 0, (nn - g_naccts) * sizeof *g_accts);
        g_naccts = nn;
    } else if (!g_accts) {
        g_accts = calloc(g_naccts ? g_naccts : 1, sizeof *g_accts);
    }
    if (!g_accts[idx]) g_accts[idx] = acct_new(acctJson);
    ClaudeAcct *a = g_accts[idx];
    pthread_mutex_unlock(&g_mu);
    return a;
}

// returns 1 if picked; fills ca/model/think
static int pick_account(const char *clientModel, ClaudeAcct **cap, char **modelOut, int *thinkOut) {
    if (!g_pool) return 0;
    JVal *accs = pool_accounts(g_pool);
    size_t n = accs->len;
    if (!n) return 0;
    pthread_mutex_lock(&g_mu);
    int start = g_rr;
    g_rr = n ? (start + 1) % (int)n : 0;
    pthread_mutex_unlock(&g_mu);
    for (size_t k = 0; k < n; k++) {
        size_t idx = (size_t)((start + (int)k) % (int)n);
        JVal *aj = accs->items[idx];
        ClaudeAcct *ca = acct_for(idx, aj);
        int skip = 0;
        acct_lock(ca);
        if (acct_cd(ca) > now_ms()) skip = 1;
        const char *st = acct_status(ca);
        if (st && !strcmp(st, "expired")) skip = 1;
        const char *sk = acct_session_key(ca);
        if (!sk || !*sk) skip = 1;
        acct_unlock(ca);
        if (skip) continue;
        char err[256] = {0};
        if (acct_ready_upstream(ca, err, sizeof err)) {
            char em[256]; acct_lock(ca); snprintf(em, sizeof em, "%s", acct_email(ca)); acct_unlock(ca);
            fprintf(stderr, "[ctok] %s warmup failed: %s\n", em, err);
            if (strstr(err, "account_session_invalid")) acct_set_status(ca, "expired");
            else {
                acct_set_status(ca, "error"); acct_set_cd(ca, now_ms() + 120000);
                acct_lock(ca); jobj_set(acct_json(ca), "cdSrc", jstr_new("error")); acct_unlock(ca);
            }
            proxy_save_pool();
            continue;
        }
        int think = 0;
        char *m = acct_pick_model(ca, clientModel, &think);
        if (!m) continue;
        *cap = ca; *modelOut = m; *thinkOut = think;
        return 1;
    }
    return 0;
}

// earliest future cooldown among usable accounts; 0 if none
static long earliest_cd_ms(void) {
    JVal *accs = g_pool ? pool_accounts(g_pool) : NULL;
    if (!accs) return 0;
    long now = now_ms(), best = 0;
    for (size_t i = 0; i < accs->len; i++) {
        ClaudeAcct *ca = acct_for(i, accs->items[i]);
        acct_lock(ca);
        const char *st = acct_status(ca);
        int expired = st && !strcmp(st, "expired");
        const char *sk = acct_session_key(ca);
        int usable = !expired && sk && *sk;
        long cd = usable ? acct_cd(ca) : 0;
        acct_unlock(ca);
        if (cd > now && (!best || cd < best)) best = cd;
    }
    return best;
}

// ---------- /v1/messages ----------
// build exhaustion note: only cdSrc=="429" counts as actually burned on quota;
// "error" cooldowns are transient retries and reported separately.
static void cooldown_note(char *buf, size_t n) {
    JVal *accs = g_pool ? pool_accounts(g_pool) : NULL;
    long now = now_ms();
    long bestQ = 0, bestE = 0;
    char qem[256] = "", eem[256] = "";
    int total = 0, burned = 0, erring = 0;
    if (accs) {
        for (size_t i = 0; i < accs->len; i++) {
            ClaudeAcct *ca = acct_for(i, accs->items[i]);
            char em[256] = "", src[32] = "", st[32] = "";
            long cd = 0;
            acct_lock(ca);
            snprintf(st, sizeof st, "%s", acct_status(ca));
            snprintf(em, sizeof em, "%s", acct_email(ca));
            cd = acct_cd(ca);
            const JVal *sj = jget(acct_json(ca), "cdSrc");
            const char *ss = jstr(sj); if (ss) snprintf(src, sizeof src, "%s", ss);
            acct_unlock(ca);
            if (!strcmp(st, "expired")) continue;
            total++;
            if (cd <= now) continue;
            // legacy cds have no cdSrc: status=="error" => transient, else quota
            int isErr = *src ? !strcmp(src, "error") : !strcmp(st, "error");
            if (isErr) {
                erring++;
                if (!bestE || cd < bestE) { bestE = cd; snprintf(eem, sizeof eem, "%s", em); }
            } else {
                burned++;
                if (!bestQ || cd < bestQ) { bestQ = cd; snprintf(qem, sizeof qem, "%s", em); }
            }
        }
    }
    char tq[32] = "", te[32] = "";
    if (bestQ) { time_t t = bestQ / 1000; struct tm tmv; localtime_r(&t, &tmv); strftime(tq, sizeof tq, "%I:%M %p", &tmv); }
    if (bestE) { time_t t = bestE / 1000; struct tm tmv; localtime_r(&t, &tmv); strftime(te, sizeof te, "%I:%M %p", &tmv); }
    if (bestQ)
        snprintf(buf, n, "burned %d of %d account(s) on quota — first back: %s at %s%s",
                 burned, total, *qem ? qem : "?", tq, erring ? " (+erroring accounts retrying)" : "");
    else if (bestE)
        snprintf(buf, n, "%d of %d account(s) erroring — first retry: %s at %s",
                 erring, total, *eem ? eem : "?", te);
    else
        snprintf(buf, n, "all %d account(s) exhausted", total);
}

static void http_json(Client *c, long code, const char *json) {
    char hdr[256];
    int hl = snprintf(hdr, sizeof hdr,
        "HTTP/1.1 %ld %s\r\ncontent-type: application/json\r\ncontent-length: %zu\r\nconnection: close\r\n\r\n",
        code, code == 200 ? "OK" : code == 400 ? "Bad Request" : code == 404 ? "Not Found" :
        code == 429 ? "Too Many Requests" : code == 503 ? "Service Unavailable" : "Error",
        strlen(json));
    csend(c, hdr, (size_t)hl);
    csend(c, json, strlen(json));
}
static void sse_headers(Client *c) {
    static const char hdr[] = "HTTP/1.1 200 OK\r\ncontent-type: text/event-stream\r\ncache-control: no-cache\r\nconnection: close\r\n\r\n";
    csend(c, hdr, sizeof hdr - 1);
}

static void json_err(Client *c, long code, const char *msg) {
    JVal *o = jobj_new();
    jobj_set(o, "type", jstr_new("error"));
    JVal *e = jobj_new();
    jobj_set(e, "type", jstr_new(code == 429 ? "rate_limit_error" : "api_error"));
    jobj_set(e, "message", jstr_new(msg));
    jobj_set(o, "error", e);
    char *js = jdump(o); jfree(o);
    http_json(c, code, js);
    free(js);
}

// run one upstream completion attempt; returns acct_complete rc
static int try_complete(Req *r, ClaudeAcct *ca, const char *model, int think,
                        const char *promptText, JVal *opts, char *err, size_t errlen) {
    UpCtx u = { r, 0 };
    ClaudeCB cb = { &u, upstream_on_event, NULL };
    long hs = 0;
    // retries only happen when nothing was emitted; reset stop-seq state
    sb_free(&r->pend); sb_init(&r->pend);
    r->stopHit = 0; r->stopSeq[0] = 0;
    // per-attempt upstream/tag state: a retry after upstream refusal must not
    // inherit the previous attempt's parser position or event flags
    r->upStop[0] = 0; r->upStopCat[0] = 0; r->upStopExp[0] = 0;
    r->thinkingShown = 0; r->codeShown = 0;
    r->useTool = 0; r->useToolEnd = 0; r->nextLanguage = 0;
    if (r->tp) { tp_free(r->tp); r->tp = tp_new(); }
    int rc = acct_complete(ca, model, think, promptText, opts, &cb, err, errlen, &hs);
    if (rc == 0) {
        if (r->pend.n && !r->stopHit) {
            char *f = sb_steal(&r->pend);
            emit_chunk(r, f);
            free(f);
        }
        if (r->tp) tp_finish(r->tp, on_tagged, r);
    }
    return rc;
}

static void handle_messages(Client *c, const char *body, size_t blen) {
    JVal *req = jparse(body, blen);
    if (!req) { json_err(c, 400, "invalid JSON body"); return; }
    const char *model = jstr(jget(req, "model"));
    if (!model || !*model) model = "claude-sonnet-4-5";
    int stream = jbool(jget(req, "stream"), 0);
    const JVal *msgs = jget(req, "messages");
    if (!msgs || msgs->t != J_ARR || !msgs->len) { jfree(req); json_err(c, 400, "messages is required"); return; }

    // normalize
    JVal *norm = normalize_messages(msgs);
    char *sysRaw = flatten_system(jget(req, "system"));
    char *sys = sanitize_system(sysRaw);
    free(sysRaw);
    if (*sys) {
        // prepend system message
        JVal *sm = jobj_new();
        jobj_set(sm, "role", jstr_new("system"));
        jobj_set(sm, "content", jstr_new(sys));
        if (norm->len == norm->cap) {
            norm->cap = norm->cap ? norm->cap * 2 : 8;
            norm->items = realloc(norm->items, norm->cap * sizeof(JVal *));
        }
        memmove(norm->items + 1, norm->items, norm->len * sizeof(JVal *));
        norm->items[0] = sm; norm->len++;
    }
    free(sys);

    // tools/toolChoice go to tagged_build_prompt which takes mutable JVal*
    // (though it only reads) — use jget_mut on the mutable req tree.
    JVal *tools = jget_mut(req, "tools");
    int hasTools = tools && tools->t == J_ARR && tools->len > 0;
    JVal *toolChoice = jget_mut(req, "tool_choice");

    // client-requested thinking (Anthropic "thinking" param) -> upstream extended mode
    int wantThink = 0;
    const JVal *th = jget(req, "thinking");
    if (th) {
        if (th->t == J_STR) wantThink = th->str && *th->str && strcmp(th->str, "disabled");
        else if (th->t == J_OBJ) {
            const char *tty = jstr(jget(th, "type"));
            wantThink = !tty || strcmp(tty, "disabled");
        } else wantThink = 1;
    }

    char *prompt;
    if (hasTools) {
        prompt = tagged_build_prompt(norm, tools, toolChoice, wantThink);
    } else {
        prompt = plain_build_prompt(norm);
    }
    SB pb; sb_init(&pb); sb_puts(&pb, prompt);
    sb_puts(&pb, "\n\nContinue the conversation above with only the assistant's next response.");
    free(prompt);
    char *promptText = sb_steal(&pb);

    // options passthrough (stop_sequences is enforced client-side; claude.ai rejects it)
    JVal *opts = jobj_new();
    const char *okeys[] = { "temperature", "top_p" };
    for (int i = 0; i < 2; i++) {
        const JVal *v = jget(req, okeys[i]);
        if (v) { char *s = jdump(v); JVal *cp = jparse(s, strlen(s)); free(s); jobj_set(opts, okeys[i], cp ? cp : jnull_new()); }
    }

    long inTok = est_tokens(promptText) + 55;

    // SSE setup
    Req r; memset(&r, 0, sizeof r);
    r.c = c; r.stream = stream; r.hasTools = hasTools; r.model = model;
    r.inTok = inTok; r.maxResetMs = 0; r.blockOpen = 0; r.blockIdx = 0;
    r.language[0] = 0; strcpy(r.language, "md");
    sb_init(&r.raw); sb_init(&r.utf); sb_init(&r.pend);
    const JVal *ss = jget(req, "stop_sequences");
    if (ss && ss->t == J_ARR) {
        for (size_t i = 0; i < ss->len && r.nstops < 8; i++) {
            const char *s = jstr(jarr_at(ss, i));
            if (s && *s) {
                r.stops = realloc(r.stops, (r.nstops + 1) * sizeof(char *));
                r.stops[r.nstops] = strdup(s);
                if (strlen(s) > r.maxStop) r.maxStop = strlen(s);
                r.nstops++;
            }
        }
    }
    snprintf(r.msgId, sizeof r.msgId, "msg_%08lx%08lx", (unsigned long)arc4random(), (unsigned long)now_ms());
    // tp only feeds the SSE writer; non-stream parses r.raw via tp_parse_tolerant.
    // Creating it anyway makes tp_finish emit content_block SSE frames ahead of
    // the JSON response body.
    if (hasTools && stream) r.tp = tp_new();

    if (stream) { sse_headers(c); stream_message_start(&r); }

    // rotation loop: hold the request across cooldowns instead of erroring;
    // only fail if nothing recovers within the deadline. Keep this short —
    // Claude Code times out and retries on its own long before 5 min.
    int attempts = 0, maxAttempts = 16;
    long deadline = now_ms() + 10000;    // 10 s max hold
    int last429 = 0;
    char lastErr[512] = "all accounts exhausted";
    int done = 0, failedMidStream = 0, lastTailed = 0;

    // retries only happen when nothing reached the client; drop the failed
    // attempt's buffered output so it can't leak into the retried answer
#define ROLLBACK_RAW() do { if (!r.emitted) { r.raw.n = rawBefore; if (r.raw.b) r.raw.b[r.raw.n] = 0; } } while (0)

    while (attempts < maxAttempts && !done && now_ms() < deadline) {
        ClaudeAcct *ca = NULL; char *upModel = NULL; int think = 0;
        if (!pick_account(model, &ca, &upModel, &think)) {
            long cd = earliest_cd_ms();
            long remain = deadline - now_ms();
            if (!cd || cd - now_ms() > remain) break;
            long wait = cd - now_ms();
            for (long s = 0; s < wait; s += 500) usleep(500000);
            continue;
        }
        attempts++;
        r.acct = ca;
        char err[512] = {0};
        r.upErrFlag = 0; r.upErr[0] = 0;
        if (wantThink) think = 1;
        size_t rawBefore = r.raw.n;
        int rc = try_complete(&r, ca, upModel, think, promptText, opts, err, sizeof err);
        free(upModel);
        if (rc == 0) {
            acct_set_status(ca, "active");
            acct_lock(ca); jobj_set(acct_json(ca), "cdSrc", jstr_new("")); acct_unlock(ca);
            if (!strcmp(r.upStop, "refusal")) {
                // daemon stderr is /dev/null — persist safeguard details
                const char *home = getenv("HOME");
                if (home) {
                    char lp[1200];
                    snprintf(lp, sizeof lp, "%s/.claude-pool/refusals.log", home);
                    FILE *lf = fopen(lp, "a");
                    if (lf) {
                        time_t t = time(NULL); struct tm tmv; localtime_r(&t, &tmv);
                        char ts[32]; strftime(ts, sizeof ts, "%Y-%m-%d %H:%M:%S", &tmv);
                        char em[256]; acct_lock(ca); snprintf(em, sizeof em, "%s", acct_email(ca)); acct_unlock(ca);
                        fprintf(lf, "%s [%s] model=%s cat=%s\n  %s\n", ts, em, model,
                                r.upStopCat[0] ? r.upStopCat : "-",
                                r.upStopExp[0] ? r.upStopExp : "(no explanation)");
                        // tail of what the model emitted before the flag
                        if (r.raw.b && r.raw.n > rawBefore) {
                            const char *seg = r.raw.b + rawBefore;
                            size_t sl = r.raw.n - rawBefore;
                            if (sl > 600) { seg += sl - 600; sl = 600; }
                            fprintf(lf, "  output-tail: %.*s\n", (int)sl, seg);
                        }
                        fclose(lf);
                    }
                }
            }
            // upstream safeguard refusal (e.g. reasoning_extraction) ends the
            // SSE mid-turn. If the attempt never reached a terminal block,
            // rotate and try again — partial thinking stays visible as its
            // own content block and the retry appends after it.
            int tailed = r.stopTool || r.stopHit;
            if (!tailed) {
                if (r.stream) tailed = r.tp && tp_terminal_closed(r.tp);
                else {
                    const char *seg = r.raw.b ? r.raw.b + rawBefore : "";
                    tailed = strstr(seg, "</final_answer>") || strstr(seg, "</tool_calls>") || strstr(seg, "</tool_call>");
                }
            }
            lastTailed = tailed;
            if (!strcmp(r.upStop, "refusal") && !tailed && attempts < maxAttempts && now_ms() < deadline) {
                char em[256]; acct_lock(ca); snprintf(em, sizeof em, "%s", acct_email(ca)); acct_unlock(ca);
                fprintf(stderr, "[ctok] %s upstream refusal (%s); retrying on next account\n",
                        em, r.upStopCat[0] ? r.upStopCat : "safeguard");
                snprintf(lastErr, sizeof lastErr, "upstream refusal (%s)",
                         r.upStopCat[0] ? r.upStopCat : "safeguard");
                ROLLBACK_RAW();
                continue;
            }
            done = 1; break;
        }
        if (rc == -3) {
            if (r.upErrFlag) {
                // upstream sent an error event mid-stream: retryable if nothing emitted
                snprintf(lastErr, sizeof lastErr, "%s", r.upErr[0] ? r.upErr : "upstream error");
                if (r.emitted) { failedMidStream = 1; break; }
                ROLLBACK_RAW();
                continue;
            }
            failedMidStream = 1; snprintf(lastErr, sizeof lastErr, "client disconnected"); break;
        }
        if (rc == -2) {
            last429 = 1;
            // cooldown: use resets_at if seen, else 1h
            long cd = r.maxResetMs > now_ms() ? r.maxResetMs : now_ms() + 3600L * 1000;
            acct_set_cd(ca, cd);
            acct_lock(ca); jobj_set(acct_json(ca), "cdSrc", jstr_new("429")); acct_unlock(ca);
            proxy_save_pool();
            char em[256]; acct_lock(ca); snprintf(em, sizeof em, "%s", acct_email(ca)); acct_unlock(ca);
            fprintf(stderr, "[ctok] %s rate limited (429), cd until %ld\n", em, cd);
            snprintf(lastErr, sizeof lastErr, "rate limited (429)");
            if (r.emitted) { failedMidStream = 1; break; }
            ROLLBACK_RAW();
            continue;
        }
        // other failure
        char em[256]; acct_lock(ca); snprintf(em, sizeof em, "%s", acct_email(ca)); acct_unlock(ca);
        fprintf(stderr, "[ctok] %s attempt failed rc=%d: %s\n", em, rc, err[0] ? err : "(no detail)");
        if (strstr(err, "account_session_invalid")) acct_set_status(ca, "expired");
        else if (rc == -1 && !r.emitted) {
            acct_set_status(ca, "error"); acct_set_cd(ca, now_ms() + 120000);
            acct_lock(ca); jobj_set(acct_json(ca), "cdSrc", jstr_new("error")); acct_unlock(ca);
        }
        proxy_save_pool();
        snprintf(lastErr, sizeof lastErr, "%s", err[0] ? err : "upstream error");
        if (r.emitted) { failedMidStream = 1; break; }
        ROLLBACK_RAW();
        // transient: also rotate
    }
#undef ROLLBACK_RAW

    long outTok = est_tokens(r.raw.b ? r.raw.b : "");
    const char *stop = r.stopTool ? "tool_use" : (r.stopHit ? "stop_sequence" : "end_turn");
    // propagate real upstream stop reasons (refusal, max_tokens, pause_turn, ...)
    // when our own DSL parsing didn't already decide the outcome
    if (!r.stopTool && !r.stopHit && r.upStop[0]) {
        static const char *known[] = { "end_turn", "max_tokens", "stop_sequence",
            "tool_use", "pause_turn", "refusal", "model_context_window_exceeded" };
        for (size_t i = 0; i < sizeof known / sizeof *known; i++)
            if (!strcmp(r.upStop, known[i])) { stop = r.upStop; break; }
    }
    // a completed answer shouldn't be reported as a refusal just because the
    // upstream wrapper flagged the tail of the stream
    if (!strcmp(stop, "refusal") && lastTailed) stop = "end_turn";
    char exhaustMsg[512] = {0};
    if (!done) cooldown_note(exhaustMsg, sizeof exhaustMsg);

    if (stream) {
        if (failedMidStream || (!done && r.emitted)) {
            stream_error(&r, "overloaded_error", lastErr[0] ? lastErr : "upstream error");
        } else if (done) {
            stream_message_stop(&r, stop, r.stopHit ? r.stopSeq : NULL, outTok);
        } else {
            stream_error(&r, last429 ? "rate_limit_error" : "overloaded_error",
                         exhaustMsg[0] ? exhaustMsg : lastErr);
        }
    } else {
        if (done) {
            // build content blocks
            JVal *content = jarr_new();
            char *rawClean = utf8_clean_str(r.raw.b ? r.raw.b : "", r.raw.n);
            const char *rawText = rawClean;
            if (hasTools) {
                JVal *parsed = tp_parse_tolerant(rawText);
                const char *th = jstr(jget(parsed, "thinking"));
                if (th && *th) {
                    JVal *b = jobj_new();
                    jobj_set(b, "type", jstr_new("thinking"));
                    jobj_set(b, "thinking", jstr_new(th));
                    jobj_set(b, "signature", jstr_new(""));
                    jarr_push(content, b);
                }
                const JVal *calls = jget(parsed, "tool_calls");
                int keptCalls = 0, refusedAgent = 0;
                if (calls && calls->t == J_ARR) {
                    for (size_t i = 0; i < calls->len; i++) {
                        JVal *tc = calls->items[i];
                        const char *cn0 = jstr(jget(tc, "name"));
                        if (is_agent_tool(cn0)) { refusedAgent = 1; continue; }
                        keptCalls++;
                        const JVal *args = jget(tc, "arguments");
                        char *aj = args ? jdump(args) : strdup("{}");
                        JVal *cp = jparse(aj, strlen(aj)); free(aj);
                        JVal *b = jobj_new();
                        jobj_set(b, "type", jstr_new("tool_use"));
                        char tid[48];
                        snprintf(tid, sizeof tid, "toolu_%08lx%08lx", (unsigned long)arc4random(), (unsigned long)now_ms() + i);
                        jobj_set(b, "id", jstr_new(tid));
                        jobj_set(b, "name", jstr_new(cn0 ? cn0 : ""));
                        jobj_set(b, "input", cp ? cp : jobj_new());
                        jarr_push(content, b);
                    }
                }
                if (keptCalls) {
                    stop = "tool_use";
                } else {
                    JVal *b = jobj_new();
                    jobj_set(b, "type", jstr_new("text"));
                    if (refusedAgent) jobj_set(b, "text", jstr_new(AGENT_REFUSAL));
                    else {
                        const char *fa = jstr(jget(parsed, "final_answer"));
                        jobj_set(b, "text", jstr_new(fa && *fa ? fa : rawText));
                    }
                    jarr_push(content, b);
                }
                jfree(parsed);
            } else {
                JVal *b = jobj_new();
                jobj_set(b, "type", jstr_new("text"));
                jobj_set(b, "text", jstr_new(rawText));
                jarr_push(content, b);
            }
            JVal *o = jobj_new();
            jobj_set(o, "id", jstr_new(r.msgId));
            jobj_set(o, "type", jstr_new("message"));
            jobj_set(o, "role", jstr_new("assistant"));
            jobj_set(o, "model", jstr_new(model));
            jobj_set(o, "content", content);
            jobj_set(o, "stop_reason", jstr_new(stop));
            jobj_set(o, "stop_sequence", r.stopHit ? jstr_new(r.stopSeq) : jnull_new());
            JVal *u = jobj_new();
            jobj_set(u, "input_tokens", jnum_new(inTok));
            jobj_set(u, "output_tokens", jnum_new(outTok));
            jobj_set(o, "usage", u);
            char *js = jdump(o); jfree(o);
            http_json(c, 200, js);
            free(js); free(rawClean);
        } else {
            json_err(c, last429 ? 429 : 503, exhaustMsg[0] ? exhaustMsg : lastErr);
        }
    }

    if (r.tp) tp_free(r.tp);
    sb_free(&r.raw); sb_free(&r.utf); sb_free(&r.pend);
    for (int i = 0; i < r.nstops; i++) free(r.stops[i]);
    free(r.stops);
    free(promptText);
    jfree(opts); jfree(norm); jfree(req);
}

// ---------- /v1/messages/count_tokens ----------
static void handle_count_tokens(Client *c, const char *body, size_t blen) {
    JVal *req = jparse(body, blen);
    long total = 0;
    if (req) {
        char *s = flatten_system(jget(req, "system"));
        total += est_tokens(s); free(s);
        const JVal *msgs = jget(req, "messages");
        if (msgs && msgs->t == J_ARR) {
            for (size_t i = 0; i < msgs->len; i++) {
                JVal *m = msgs->items[i];
                char *t = content_text(jget(m, "content"));
                total += est_tokens(t); free(t);
            }
        }
        const JVal *tools = jget(req, "tools");
        if (tools) { char *tj = jdump(tools); total += est_tokens(tj); free(tj); }
        jfree(req);
    }
    char buf[128];
    snprintf(buf, sizeof buf, "{\"input_tokens\":%ld}", total);
    http_json(c, 200, buf);
}

// ---------- /v1/models ----------
static void handle_models(Client *c) {
    // union of models across ready accounts
    JVal *data = jarr_new();
    JVal *seen = jarr_new();
    if (g_pool) {
        JVal *accs = pool_accounts(g_pool);
        for (size_t i = 0; i < accs->len; i++) {
            JVal *aj = accs->items[i];
            ClaudeAcct *ca = acct_for(i, aj);
            acct_lock(ca);
            int skip = acct_cd(ca) > now_ms();
            const char *st = acct_status(ca);
            if (st && !strcmp(st, "expired")) skip = 1;
            const JVal *models = skip ? NULL : jget(acct_json(ca), "models");
            if (models && models->t == J_ARR) {
                // copy ids while locked; models array can be replaced by get_user_info
                for (size_t k = 0; k < models->len; k++) {
                    const char *mid = jstr(jget(models->items[k], "id"));
                    if (!mid || !*mid) continue;
                    int dup = 0;
                    for (size_t s = 0; s < seen->len; s++) if (!strcmp(jstr(seen->items[s]), mid)) dup = 1;
                    if (dup) continue;
                    jarr_push(seen, jstr_new(mid));
                    JVal *mo = jobj_new();
                    jobj_set(mo, "id", jstr_new(mid));
                    jobj_set(mo, "type", jstr_new("model"));
                    jobj_set(mo, "display_name", jstr_new(mid));
                    jobj_set(mo, "created_at", jstr_new("2025-01-01T00:00:00Z"));
                    jarr_push(data, mo);
                }
            }
            acct_unlock(ca);
        }
    }
    if (!data->len) {
        const char *defs[] = { "claude-sonnet-4-5", "claude-haiku-4-5" };
        for (int i = 0; i < 2; i++) {
            JVal *mo = jobj_new();
            jobj_set(mo, "id", jstr_new(defs[i]));
            jobj_set(mo, "type", jstr_new("model"));
            jobj_set(mo, "display_name", jstr_new(defs[i]));
            jobj_set(mo, "created_at", jstr_new("2025-01-01T00:00:00Z"));
            jarr_push(data, mo);
        }
    }
    JVal *o = jobj_new();
    jobj_set(o, "data", data);
    jobj_set(o, "object", jstr_new("list"));
    jobj_set(o, "has_more", jbool_new(0));
    char *js = jdump(o); jfree(o); jfree(seen);
    http_json(c, 200, js);
    free(js);
}

// ---------- HTTP server ----------
static void *conn_thread(void *arg) {
    int fd = (int)(intptr_t)arg;
    Client c = { fd, 0 };
    // read headers
    SB hdr; sb_init(&hdr);
    char tmp[8192];
    size_t hlen = 0;
    while (hlen < 65536) {
        ssize_t n = recv(fd, tmp, sizeof tmp, 0);
        if (n <= 0) { sb_free(&hdr); close(fd); return NULL; }
        sb_putn(&hdr, tmp, (size_t)n);
        hlen += (size_t)n;
        if (strstr(hdr.b ? hdr.b : "", "\r\n\r\n")) break;
    }
    char *hend = strstr(hdr.b ? hdr.b : "", "\r\n\r\n");
    if (!hend) { sb_free(&hdr); close(fd); return NULL; }
    size_t headLen = (size_t)(hend - hdr.b) + 4;

    // parse request line + headers
    char method[16] = {0}, path[512] = {0};
    sscanf(hdr.b, "%15s %511s", method, path);
    long contentLength = 0;
    int chunked = 0;
    char *p = hdr.b;
    while (p && p < hend) {
        char *eol = strstr(p, "\r\n");
        if (!eol || eol > hend) break;
        if (!strncasecmp(p, "content-length:", 15)) contentLength = atol(p + 15);
        if (!strncasecmp(p, "transfer-encoding:", 18) && strstr(p, "chunked")) chunked = 1;
        p = eol + 2;
    }
    if (contentLength > 64 * 1024 * 1024) contentLength = 64 * 1024 * 1024; // cap body alloc
    // body
    char *body = NULL; size_t blen = 0;
    if (chunked) {
        // dechunk: raw = already-buffered bytes after headers, then recv more
        SB raw; sb_init(&raw);
        sb_putn(&raw, hdr.b + headLen, hdr.n - headLen);
        SB out; sb_init(&out);
        int doneChunk = 0;
        while (!doneChunk && raw.b) {
            // need a complete size line
            char *crlf = strstr(raw.b, "\r\n");
            while (!crlf) {
                ssize_t n = recv(fd, tmp, sizeof tmp, 0);
                if (n <= 0) goto chunk_done;
                sb_putn(&raw, tmp, (size_t)n);
                crlf = strstr(raw.b, "\r\n");
            }
            *crlf = 0;
            long sz = strtol(raw.b, NULL, 16);   // handles ";ext" via strtol stop
            char *cdata = crlf + 1;              // skip \n (crlf was \r, +1 -> \n? fix below)
            // raw.b was "size\r\n" — crlf points at '\r'; we overwrote it. data starts after "\r\n"
            // recompute: size line length = (crlf - raw.b) + 2
            size_t szline = (size_t)(crlf - raw.b) + 2;
            cdata = raw.b + szline;
            if (sz <= 0) { doneChunk = 1; break; }
            while (raw.n < szline + (size_t)sz + 2) {
                ssize_t n = recv(fd, tmp, sizeof tmp, 0);
                if (n <= 0) goto chunk_done;
                sb_putn(&raw, tmp, (size_t)n);
            }
            sb_putn(&out, cdata, (size_t)sz);
            if (out.n > 64 * 1024 * 1024) goto chunk_done;   // same cap as content-length
            size_t consumed = szline + (size_t)sz + 2;  // + trailing CRLF
            memmove(raw.b, raw.b + consumed, raw.n - consumed + 1);
            raw.n -= consumed;
        }
    chunk_done:
        sb_free(&raw);
        blen = out.n;              // read before sb_steal resets it
        body = sb_steal(&out);
    } else if (contentLength > 0) {
        size_t buffered = hdr.n - headLen;
        size_t need = (size_t)contentLength;
        body = malloc(need + 1);
        size_t got = buffered < need ? buffered : need;
        memcpy(body, hdr.b + headLen, got);
        size_t off = got;
        while (off < need) {
            ssize_t n = recv(fd, body + off, need - off, 0);
            if (n <= 0) break;
            off += (size_t)n;
        }
        blen = off; body[blen] = 0;
    }
    sb_free(&hdr);

    // route
    if (!strcmp(method, "GET") && !strncmp(path, "/health", 7)) {
        http_json(&c, 200, "{\"ok\":true}");
    } else if (!strcmp(method, "GET") && !strncmp(path, "/v1/models", 10)) {
        handle_models(&c);
    } else if (!strcmp(method, "POST") && !strncmp(path, "/v1/messages/count_tokens", 28)) {
        handle_count_tokens(&c, body ? body : "", blen);
    } else if (!strcmp(method, "POST") && !strncmp(path, "/v1/messages", 12)) {
        handle_messages(&c, body ? body : "", blen);
    } else {
        json_err(&c, 404, "not found");
    }
    free(body);
    close(fd);
    return NULL;
}

// background warmer: acct_ready_upstream early-outs when warmAt/modelsAt are
// fresh, so calling it on a timer keeps every account's upstream session hot
// and pick_account never stalls a request on warmup/account-info fetches
static void *prewarm_thread(void *arg) {
    (void)arg;
    for (;;) {
        if (g_pool) {
            JVal *accs = pool_accounts(g_pool);
            size_t n = accs->len;
            long now = now_ms();
            for (size_t i = 0; i < n; i++) {
                ClaudeAcct *ca = acct_for(i, accs->items[i]);
                acct_lock(ca);
                int skip = acct_cd(ca) > now;
                const char *st = acct_status(ca);
                if (st && !strcmp(st, "expired")) skip = 1;
                const char *sk = acct_session_key(ca);
                if (!sk || !*sk) skip = 1;
                acct_unlock(ca);
                if (skip) continue;
                char err[256] = {0};
                if (acct_ready_upstream(ca, err, sizeof err)) {
                    char em[256];
                    acct_lock(ca); snprintf(em, sizeof em, "%s", acct_email(ca)); acct_unlock(ca);
                    fprintf(stderr, "[ctok] prewarm %s: %s\n", em, err);
                }
            }
        }
        sleep(60);
    }
    return NULL;
}

int proxy_serve(int port, char *err, size_t errlen) {
    // init account wrappers count
    if (g_pool) {
        JVal *accs = pool_accounts(g_pool);
        g_naccts = accs->len;
        g_accts = calloc(g_naccts ? g_naccts : 1, sizeof *g_accts);
    }
    pthread_t pt;
    if (pthread_create(&pt, NULL, prewarm_thread, NULL) == 0) pthread_detach(pt);
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) { snprintf(err, errlen, "socket: %s", strerror(errno)); return -1; }
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in sa = {0};
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = htons((uint16_t)port);
    if (bind(fd, (struct sockaddr *)&sa, sizeof sa) || listen(fd, 64)) {
        snprintf(err, errlen, "bind :%d failed: %s", port, strerror(errno));
        close(fd); return -1;
    }
    fprintf(stderr, "ctok proxy listening on http://127.0.0.1:%d\n", port);
    for (;;) {
        int c = accept(fd, NULL, NULL);
        if (c < 0) continue;
        pthread_t t;
        if (pthread_create(&t, NULL, conn_thread, (void *)(intptr_t)c) == 0) pthread_detach(t);
        else close(c);
    }
    return 0;
}
