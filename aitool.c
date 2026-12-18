// aitool — minimal AI chat client for the ctok proxy.
// Built as an optional dylib (libs/libctok_aitool.dylib) and run via
// `ctok aitool`. Talks plain HTTP/1.1 + SSE to /v1/messages, lists models
// from /v1/models and per-account usage from /v1/accounts.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <time.h>
#include <stdarg.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
#include "json.h"

#define AITOOL_VERSION "1.0.0"
#define AITOOL_API "v1"

// ---------- tiny string buffer ----------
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
static void sb_printf(SB *s, const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    char tmp[1024];
    vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    sb_puts(s, tmp);
}
static void sb_free(SB *s) { free(s->b); s->b = NULL; s->n = s->cap = 0; }

// ---------- http ----------
static int tcp_connect(const char *host, int port) {
    struct addrinfo hints = {0}, *res = NULL;
    hints.ai_family = AF_UNSPEC; hints.ai_socktype = SOCK_STREAM;
    char ps[16]; snprintf(ps, sizeof ps, "%d", port);
    if (getaddrinfo(host, ps, &hints, &res) || !res) return -1;
    int fd = -1;
    for (struct addrinfo *ai = res; ai && fd < 0; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) continue;
        if (connect(fd, ai->ai_addr, ai->ai_addrlen)) { close(fd); fd = -1; }
    }
    freeaddrinfo(res);
    return fd;
}

static int write_all(int fd, const char *p, size_t n) {
    while (n) {
        ssize_t w = send(fd, p, n, MSG_NOSIGNAL);
        if (w < 0) { if (errno == EINTR) continue; return -1; }
        p += w; n -= (size_t)w;
    }
    return 0;
}

// API key for authenticated requests: $CTOK_API_KEY, else first key in
// ~/.claude-pool/apikeys.txt. Returns NULL when none is available.
static const char *aitool_key(void) {
    static char key[256];
    static int tried;
    if (tried) return key[0] ? key : NULL;
    tried = 1;
    const char *e = getenv("CTOK_API_KEY");
    if (e && *e) { snprintf(key, sizeof key, "%s", e); return key; }
    const char *home = getenv("HOME");
    if (!home) return NULL;
    char path[1200];
    snprintf(path, sizeof path, "%s/.claude-pool/apikeys.txt", home);
    FILE *f = fopen(path, "r");
    if (!f) return NULL;
    char line[256];
    while (fgets(line, sizeof line, f)) {
        char *s = line;
        while (*s == ' ' || *s == '\t') s++;
        size_t l = strlen(s);
        while (l && (s[l-1] == '\n' || s[l-1] == '\r' || s[l-1] == ' ' || s[l-1] == '\t')) s[--l] = 0;
        if (!*s || *s == '#') continue;
        if (l >= sizeof key) l = sizeof key - 1;
        memcpy(key, s, l); key[l] = 0;
        break;
    }
    fclose(f);
    return key[0] ? key : NULL;
}

// send request, read status line + headers; returns fd, or -1.
// *code gets the HTTP status; *pre gets any body bytes already received
// past the header terminator (may be empty). Caller reads the rest.
static int http_open(const char *host, int port, const char *method, const char *path,
                     const char *body, size_t blen, long *code, SB *pre) {
    int fd = tcp_connect(host, port);
    if (fd < 0) return -1;
    SB h; sb_init(&h);
    sb_printf(&h, "%s %s HTTP/1.1\r\nhost: %s\r\nuser-agent: ctok-aitool/%s\r\n"
                  "accept: */*\r\n", method, path, host, AITOOL_VERSION);
    const char *key = aitool_key();
    if (key) sb_printf(&h, "x-api-key: %s\r\n", key);
    if (body) {
        sb_printf(&h, "content-type: application/json\r\ncontent-length: %zu\r\n", blen);
    }
    sb_puts(&h, "connection: close\r\n\r\n");
    if (write_all(fd, h.b, h.n) || (body && write_all(fd, body, blen))) {
        sb_free(&h); close(fd); return -1;
    }
    sb_free(&h);
    // read until end of headers
    SB hdr; sb_init(&hdr);
    char tmp[8192];
    while (!strstr(hdr.b ? hdr.b : "", "\r\n\r\n")) {
        ssize_t r = recv(fd, tmp, sizeof tmp, 0);
        if (r <= 0) { sb_free(&hdr); close(fd); return -1; }
        sb_putn(&hdr, tmp, (size_t)r);
        if (hdr.n > 1 << 20) { sb_free(&hdr); close(fd); return -1; }
    }
    *code = strtol(hdr.b + 9, NULL, 10);
    // keep bytes past the header terminator — they are the start of the body
    char *eoh = strstr(hdr.b, "\r\n\r\n");
    if (eoh) sb_putn(pre, eoh + 4, hdr.n - (size_t)(eoh + 4 - hdr.b));
    sb_free(&hdr);
    return fd;
}

// read entire remaining body (for JSON endpoints); pre = bytes http_open
// already pulled past the headers
static char *http_read_all(int fd, SB *pre, size_t *outLen) {
    SB b = *pre;
    char tmp[16384];
    for (;;) {
        ssize_t r = recv(fd, tmp, sizeof tmp, 0);
        if (r <= 0) break;
        sb_putn(&b, tmp, (size_t)r);
        if (b.n > 32 << 20) break;
    }
    close(fd);
    *outLen = b.n;
    if (!b.b) { *outLen = 0; return strdup(""); }
    return b.b;
}

// GET json endpoint -> parsed JVal (caller frees) or NULL
static JVal *http_json_get(const char *host, int port, const char *path, long *codeOut) {
    long code = 0;
    SB pre; sb_init(&pre);
    int fd = http_open(host, port, "GET", path, NULL, 0, &code, &pre);
    if (fd < 0) { sb_free(&pre); return NULL; }
    if (codeOut) *codeOut = code;
    size_t len = 0;
    char *body = http_read_all(fd, &pre, &len);
    JVal *j = len ? jparse(body, len) : NULL;
    free(body);
    return j;
}

// ---------- display helpers ----------
static int g_color = 1;
static void cprt(const char *code, const char *txt) {
    if (g_color && isatty(fileno(stdout))) printf("\033[%sm%s\033[0m", code, txt);
    else fputs(txt, stdout);
}
static void dim(const char *s) { cprt("2", s); }

// ---------- conversation ----------
typedef struct {
    char host[256]; int port;
    char model[128];
    char mode[32];
    JVal *models;      // cached /v1/models id list (J_ARR of strings)
    JVal *history;     // J_ARR of {role, content:[{type:text,text}]}
} Ait;

static JVal *jstr_arr_from_ids(JVal *modelsResp) {
    JVal *out = jarr_new();
    const JVal *data = jget(modelsResp, "data");
    if (data && data->t == J_ARR)
        for (size_t i = 0; i < data->len; i++) {
            const char *id = jstr(jget(data->items[i], "id"));
            if (id && *id) jarr_push(out, jstr_new(id));
        }
    return out;
}

static void hist_push_user(Ait *a, const char *text) {
    JVal *m = jobj_new();
    jobj_set(m, "role", jstr_new("user"));
    JVal *c = jarr_new();
    JVal *b = jobj_new();
    jobj_set(b, "type", jstr_new("text"));
    jobj_set(b, "text", jstr_new(text));
    jarr_push(c, b);
    jobj_set(m, "content", c);
    jarr_push(a->history, m);
}

static void hist_push_assistant_text(Ait *a, const char *text) {
    if (!text || !*text) return;
    JVal *m = jobj_new();
    jobj_set(m, "role", jstr_new("assistant"));
    JVal *c = jarr_new();
    JVal *b = jobj_new();
    jobj_set(b, "type", jstr_new("text"));
    jobj_set(b, "text", jstr_new(text));
    jarr_push(c, b);
    jobj_set(m, "content", c);
    jarr_push(a->history, m);
}

// ---------- modes ----------
// modes resolve to a model id via keyword match against /v1/models;
// "auto" sends model "auto" and lets the proxy pick the best account/model.
static void mode_apply(Ait *a, const char *mode) {
    snprintf(a->mode, sizeof a->mode, "%s", mode && *mode ? mode : "auto");
    if (!strcmp(a->mode, "auto")) { snprintf(a->model, sizeof a->model, "auto"); return; }
    // keyword preference per mode
    const char *keys[8]; int nk = 0;
    if (!strcmp(a->mode, "fast")) { keys[nk++] = "haiku"; keys[nk++] = "flash-lite"; keys[nk++] = "lite"; keys[nk++] = "mini"; }
    else if (!strcmp(a->mode, "deep")) { keys[nk++] = "opus"; keys[nk++] = "pro"; keys[nk++] = "argon"; keys[nk++] = "carbon"; }
    else if (!strcmp(a->mode, "smart")) { keys[nk++] = "sonnet"; keys[nk++] = "flash"; keys[nk++] = "pro"; }
    else { snprintf(a->model, sizeof a->model, "%s", a->mode); return; }  // raw model id
    const char *pick = NULL;
    if (a->models && a->models->t == J_ARR)
        for (size_t i = 0; i < a->models->len && !pick; i++) {
            const char *id = jstr(a->models->items[i]);
            if (!id) continue;
            for (int k = 0; k < nk; k++)
                if (strstr(id, keys[k])) { pick = id; break; }
        }
    if (pick) snprintf(a->model, sizeof a->model, "%s", pick);
    else snprintf(a->model, sizeof a->model, "auto");
}

// ---------- streaming request ----------
// state for one streamed response
typedef struct {
    SB text;          // assembled assistant text (for history)
    int inThink;
    char toolName[128];
    SB toolArgs;
    int toolOpen;
    int aborted;
    int thShown;
} StreamSt;

static void st_reset(StreamSt *s) {
    memset(s, 0, sizeof *s); sb_init(&s->text); sb_init(&s->toolArgs);
}
static void st_free(StreamSt *s) { sb_free(&s->text); sb_free(&s->toolArgs); }
static void hist_push_assistant_text_cur(StreamSt *s, SB *t);

static void emit_tool_start(StreamSt *s) {
    if (s->toolOpen) return;
    s->toolOpen = 1; s->toolArgs.n = 0; if (s->toolArgs.b) s->toolArgs.b[0] = 0;
    printf("\n\033[35m⚙ %s(\033[0m", s->toolName[0] ? s->toolName : "tool");
    fflush(stdout);
}
static void emit_tool_args(StreamSt *s, const char *j) {
    if (!s->toolOpen) emit_tool_start(s);
    // print args compactly as they arrive
    fputs(j, stdout); fflush(stdout);
    sb_puts(&s->toolArgs, j);
}
static void emit_tool_end(StreamSt *s) {
    if (!s->toolOpen) return;
    s->toolOpen = 0;
    printf("\033[35m)\033[0m\n");
    fflush(stdout);
    // record in history as text so the model sees its own call
    SB t; sb_init(&t);
    sb_printf(&t, "[tool_use %s %s]", s->toolName, s->toolArgs.b ? s->toolArgs.b : "");
    hist_push_assistant_text_cur(s, &t);
    sb_free(&t);
}

// current Ait for history push from stream callbacks (single-threaded REPL)
static Ait *g_cur;
static void hist_push_assistant_text_cur(StreamSt *s, SB *t) {
    (void)s;
    if (g_cur) {
        JVal *m = jobj_new();
        jobj_set(m, "role", jstr_new("assistant"));
        JVal *c = jarr_new();
        JVal *b = jobj_new();
        jobj_set(b, "type", jstr_new("text"));
        jobj_set(b, "text", jstr_new(t->b ? t->b : ""));
        jarr_push(c, b);
        jobj_set(m, "content", c);
        jarr_push(g_cur->history, m);
    }
}

// handle one SSE "data:" JSON payload
static void sse_event(Ait *a, StreamSt *s, const char *data, size_t dlen) {
    (void)a;
    JVal *ev = jparse(data, dlen);
    if (!ev) return;
    const char *t = jstr(jget(ev, "type"));
    if (t && !strcmp(t, "content_block_start")) {
        const JVal *blk = jget(ev, "content_block");
        const char *bt = blk ? jstr(jget(blk, "type")) : NULL;
        if (blk && bt && !strcmp(bt, "tool_use")) {
            const char *nm = jstr(jget(blk, "name"));
            snprintf(s->toolName, sizeof s->toolName, "%s", nm ? nm : "tool");
            emit_tool_start(s);
        } else if (blk && bt && !strcmp(bt, "thinking")) {
            s->inThink = 1;
        }
    } else if (t && !strcmp(t, "content_block_delta")) {
        const JVal *d = jget(ev, "delta");
        const char *dt = d ? jstr(jget(d, "type")) : NULL;
        const char *txt = d ? jstr(jget(d, dt && strstr(dt, "thinking") ? "thinking" : "text")) : NULL;
        if (!txt) txt = d ? jstr(jget(d, "text")) : NULL;
        if (txt && *txt) {
            if (s->inThink) {
                if (!s->thShown) { dim("‹thinking› "); s->thShown = 1; }
                dim(txt);
            } else {
                fputs(txt, stdout); fflush(stdout);
                sb_puts(&s->text, txt);
            }
        }
        const char *pj = d ? jstr(jget(d, "partial_json")) : NULL;
        if (pj) emit_tool_args(s, pj);
    } else if (t && !strcmp(t, "content_block_stop")) {
        emit_tool_end(s);
        if (s->inThink) { dim(" ‹/thinking›\n"); s->inThink = 0; }
    } else if (t && !strcmp(t, "message_delta")) {
        // stop_reason arrives here; nothing to print
    } else if (t && !strcmp(t, "error")) {
        const JVal *e = jget(jget(ev, "error"), "message");
        fprintf(stderr, "\n[aitool] upstream error: %s\n", e ? jstr(e) : "unknown");
        s->aborted = 1;
    }
    jfree(ev);
}

// POST /v1/messages stream:true; prints deltas live. returns 0 ok.
static int chat_stream(Ait *a, const char *userText) {
    JVal *req = jobj_new();
    jobj_set(req, "model", jstr_new(a->model));
    jobj_set(req, "max_tokens", jnum_new(8192));
    jobj_set(req, "stream", jbool_new(1));
    hist_push_user(a, userText);
    // msgs borrows history item pointers (not a deep copy)
    JVal *msgs = jarr_new();
    for (size_t i = 0; i < a->history->len; i++) jarr_push(msgs, a->history->items[i]);
    jobj_set(req, "messages", msgs);
    char *body = jdump(req);
    // msgs shares item pointers with a->history — empty it before jfree(req)
    // so history nodes aren't freed here (double-free on exit otherwise)
    for (size_t i = 0; i < req->klen; i++)
        if (!strcmp(req->keys[i], "messages")) {
            free(req->vals[i]->items);
            req->vals[i]->items = NULL; req->vals[i]->len = req->vals[i]->cap = 0;
            break;
        }
    jfree(req);
    if (!body) return -1;

    long code = 0;
    SB pre; sb_init(&pre);
    int fd = http_open(a->host, a->port, "POST", "/v1/messages", body, strlen(body), &code, &pre);
    free(body);
    if (fd < 0) { sb_free(&pre); fprintf(stderr, "[aitool] connect failed\n"); return -1; }
    if (code != 200) {
        size_t l; char *rb = http_read_all(fd, &pre, &l);
        fprintf(stderr, "[aitool] HTTP %ld: %.200s\n", code, rb ? rb : "");
        free(rb);
        return -1;
    }

    StreamSt st; st_reset(&st);
    g_cur = a;
    SB line = pre;   // adopt leftover body bytes
    char tmp[16384];
    int done = 0;
    while (!done) {
        ssize_t r = recv(fd, tmp, sizeof tmp, 0);
        if (r <= 0) break;
        sb_putn(&line, tmp, (size_t)r);
        // extract complete lines
        for (;;) {
            char *nl = memchr(line.b, '\n', line.n);
            if (!nl) break;
            size_t ll = (size_t)(nl - line.b);
            char *ln = strndup(line.b, ll);
            memmove(line.b, nl + 1, line.n - ll - 1);
            line.n -= ll + 1; line.b[line.n] = 0;
            if (!strncmp(ln, "data:", 5)) {
                char *d = ln + 5;
                while (*d == ' ') d++;
                if (!strcmp(d, "[DONE]")) done = 1;
                else sse_event(a, &st, d, strlen(d));
            }
            free(ln);
        }
        if (line.n > 4 << 20) { sb_free(&line); break; }
    }
    close(fd);
    sb_free(&line);
    if (!st.aborted) {
        // flush any unterminated tool call / thinking
        emit_tool_end(&st);
        if (st.inThink) { dim(" ‹/thinking›\n"); st.inThink = 0; }
        hist_push_assistant_text(a, st.text.b ? st.text.b : "");
    }
    st_free(&st);
    g_cur = NULL;
    printf("\n");
    return st.aborted ? -1 : 0;
}

// ---------- slash commands ----------
static void print_help(void) {
    printf(
        "commands:\n"
        "  /model <id|auto>   set model (auto = proxy picks best)\n"
        "  /mode <name>       auto | fast | smart | deep | <raw model id>\n"
        "  /models            list every model the pool can serve\n"
        "  /accounts          per-account usage: provider, status, cooldown, models\n"
        "  /usage             alias for /accounts\n"
        "  /clear             clear conversation history\n"
        "  /version           versions + supported endpoints\n"
        "  /help              this text\n"
        "  /exit              quit\n");
}

static JVal *ids_refetch(Ait *a);

static void cmd_models(Ait *a) {
    long code = 0;
    JVal *r = http_json_get(a->host, a->port, "/v1/models", &code);
    if (!r) { printf("[aitool] /v1/models failed\n"); return; }
    JVal *ids = jstr_arr_from_ids(r);
    printf("%zu models:\n", ids->len);
    for (size_t i = 0; i < ids->len; i++) {
        const char *id = jstr(ids->items[i]);
        printf("  %s%s\n", id, !strcmp(id, a->model) ? "   <- current" : "");
    }
    jfree(ids); jfree(r);
    // refresh cache
    jfree(a->models);
    a->models = ids_refetch(a);
}

static JVal *ids_refetch(Ait *a) {
    JVal *r = http_json_get(a->host, a->port, "/v1/models", NULL);
    if (!r) return jarr_new();
    JVal *ids = jstr_arr_from_ids(r);
    jfree(r);
    return ids;
}

static void cmd_accounts(Ait *a) {
    long code = 0;
    JVal *r = http_json_get(a->host, a->port, "/v1/accounts", &code);
    if (!r) { printf("[aitool] /v1/accounts failed (proxy too old?)\n"); return; }
    const JVal *accs = jget(r, "accounts");
    if (!accs || accs->t != J_ARR) { jfree(r); printf("[aitool] no active accounts\n"); return; }
    // per-type availability summary
    char types[16][32]; long tcnt[16] = {0}; int nt = 0;
    for (size_t i = 0; i < accs->len; i++) {
        const char *tp = jstr(jget(accs->items[i], "type"));
        if (!tp) tp = "?";
        int k;
        for (k = 0; k < nt; k++) if (!strcmp(types[k], tp)) break;
        if (k == nt && nt < 16) { snprintf(types[nt], 32, "%s", tp); nt++; }
        if (k < 16) tcnt[k]++;
    }
    printf("available: ");
    for (int k = 0; k < nt; k++) printf("%s×%ld%s", types[k], tcnt[k], k + 1 < nt ? "  " : "\n");
    printf("%-10s %-10s %s\n", "type", "cooldown", "models");
    for (size_t i = 0; i < accs->len; i++) {
        const JVal *x = accs->items[i];
        const char *tp = jstr(jget(x, "type"));
        double cd = jnum(jget(x, "cooldown_s"), 0);
        long mc = (long)jnum(jget(x, "models"), 0);
        char cdstr[32];
        if (cd > 0) snprintf(cdstr, sizeof cdstr, "%.0fs", cd);
        else snprintf(cdstr, sizeof cdstr, "ready");
        printf("%-10s %-10s %ld\n", tp ? tp : "?", cdstr, mc);
    }
    jfree(r);
}

static void cmd_version(Ait *a) {
    printf("ctok aitool v%s (proxy api %s)\n", AITOOL_VERSION, AITOOL_API);
    printf("  endpoint : http://%s:%d\n", a->host, a->port);
    printf("  model    : %s  (mode: %s)\n", a->model, a->mode);
    printf("  supports : /v1/messages (stream+tools), /v1/models, /v1/accounts,\n"
           "             modes auto|fast|smart|deep, live tool display\n");
}

// ---------- main ----------
int aitool_main(int argc, char **argv) {
    const char *host = "127.0.0.1";
    int port = 8317;
    const char *modelArg = NULL;
    const char *promptArg = NULL;
    int askAddr = 1;
    g_color = isatty(fileno(stdout));

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--host") && i + 1 < argc) { host = argv[++i]; askAddr = 0; }
        else if (!strcmp(argv[i], "--port") && i + 1 < argc) { port = atoi(argv[++i]); askAddr = 0; }
        else if (!strcmp(argv[i], "--model") && i + 1 < argc) { modelArg = argv[++i]; askAddr = 0; }
        else if (!strcmp(argv[i], "--prompt") && i + 1 < argc) { promptArg = argv[++i]; askAddr = 0; }
        else if (!strcmp(argv[i], "--version") || !strcmp(argv[i], "-v")) {
            Ait tmp; memset(&tmp, 0, sizeof tmp);
            snprintf(tmp.host, sizeof tmp.host, "%s", host);
            tmp.port = port; snprintf(tmp.mode, sizeof tmp.mode, "auto");
            snprintf(tmp.model, sizeof tmp.model, "auto");
            cmd_version(&tmp);
            return 0;
        } else if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) {
            print_help();
            return 0;
        }
    }

    // ask for the proxy address unless flags supplied it
    if (askAddr && isatty(fileno(stdin))) {
        char line[256];
        printf("ctok aitool v%s — proxy address [127.0.0.1:8317]: ", AITOOL_VERSION);
        fflush(stdout);
        if (fgets(line, sizeof line, stdin)) {
            line[strcspn(line, "\r\n")] = 0;
            if (*line) {
                char *colon = strrchr(line, ':');
                if (colon && colon != line) {
                    *colon = 0;
                    host = strdup(line);
                    port = atoi(colon + 1);
                } else if (*line) {
                    host = strdup(line);
                }
            }
        }
    }

    Ait a; memset(&a, 0, sizeof a);
    snprintf(a.host, sizeof a.host, "%s", host);
    a.port = port;
    snprintf(a.mode, sizeof a.mode, "auto");
    snprintf(a.model, sizeof a.model, "%s", modelArg ? modelArg : "auto");
    if (modelArg) snprintf(a.mode, sizeof a.mode, "custom");
    a.history = jarr_new();
    a.models = ids_refetch(&a);

    // health check
    long hc = 0;
    JVal *h = http_json_get(a.host, a.port, "/health", &hc);
    if (h) { jfree(h); }
    else {
        fprintf(stderr, "[aitool] cannot reach http://%s:%d/health — is `ctok serve` running?\n",
                a.host, a.port);
        jfree(a.history); jfree(a.models);
        return 1;
    }

    printf("ctok aitool v%s — %zu models available\n", AITOOL_VERSION, a.models->len);
    printf("type /help for commands, /exit to quit\n\n");
    cmd_version(&a);
    printf("\n");

    // one-shot mode
    if (promptArg) {
        chat_stream(&a, promptArg);
        return 0;
    }

    char *line = NULL; size_t lcap = 0; ssize_t ln;
    for (;;) {
        printf("\033[36maitool[%s·%s]> \033[0m", a.mode, a.model);
        fflush(stdout);
        ln = getline(&line, &lcap, stdin);
        if (ln < 0) break;
        while (ln > 0 && (line[ln-1] == '\n' || line[ln-1] == '\r')) line[--ln] = 0;
        if (!*line) continue;

        if (line[0] == '/') {
            char *sp = strchr(line, ' ');
            char cmd[64] = {0}, arg[512] = {0};
            if (sp) { snprintf(cmd, sizeof cmd, "%.*s", (int)(sp - line > 63 ? 63 : sp - line), line); snprintf(arg, sizeof arg, "%s", sp + 1); }
            else snprintf(cmd, sizeof cmd, "%s", line);
            if (!strcmp(cmd, "/exit") || !strcmp(cmd, "/quit")) break;
            else if (!strcmp(cmd, "/help")) print_help();
            else if (!strcmp(cmd, "/clear")) { jfree(a.history); a.history = jarr_new(); printf("history cleared\n"); }
            else if (!strcmp(cmd, "/version") || !strcmp(cmd, "/v")) cmd_version(&a);
            else if (!strcmp(cmd, "/models")) cmd_models(&a);
            else if (!strcmp(cmd, "/accounts") || !strcmp(cmd, "/usage")) cmd_accounts(&a);
            else if (!strcmp(cmd, "/model")) {
                if (!*arg) { printf("model: %s\n", a.model); }
                else if (!strcmp(arg, "auto")) { snprintf(a.model, sizeof a.model, "auto"); snprintf(a.mode, sizeof a.mode, "auto"); }
                else { snprintf(a.model, sizeof a.model, "%s", arg); snprintf(a.mode, sizeof a.mode, "custom"); }
            }
            else if (!strcmp(cmd, "/mode")) {
                if (!*arg) { printf("mode: %s (model: %s)\n", a.mode, a.model); }
                else { mode_apply(&a, arg); printf("mode: %s -> model: %s\n", a.mode, a.model); }
            }
            else printf("unknown command — /help\n");
            continue;
        }

        chat_stream(&a, line);
    }
    free(line);
    jfree(a.history); jfree(a.models);
    return 0;
}
