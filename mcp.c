// mcp.c - MCP stdio server exposing ctok pool providers as tools.
//
//   ctok mcp [--port N]
//
// Speaks newline-delimited JSON-RPC (MCP stdio transport). Tools proxy
// through the local ctok server so they inherit routing, retries, brainwash
// etc. `subagent_inf` defaults to the gemini-web route — effectively
// unlimited requests.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef __APPLE__
#include <curl/curl.h>
#else
#include <curl-impersonate/curl/curl.h>
#endif
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <strings.h>
#include <stdint.h>
#include <unistd.h>
#include <pthread.h>
#include "json.h"
#include "toolbridge.h"

#define MCP_PORT_DEFAULT 8317
static char g_mcp_host[128] = "127.0.0.1";
static char g_toolbridge[4096] = {0};   // path to client tools JSON (Anthropic format)
static JVal *g_bridge_tools = NULL;     // parsed once at startup

typedef struct { char *b; size_t n, cap; } Buf;

static void buf_add(Buf *b, const char *s, size_t n) {
    if (b->n + n + 1 > b->cap) {
        b->cap = (b->n + n + 1) * 2;
        b->b = realloc(b->b, b->cap);
    }
    memcpy(b->b + b->n, s, n); b->n += n; b->b[b->n] = 0;
}

static size_t resp_write(char *ptr, size_t size, size_t nmemb, void *ud) {
    buf_add(ud, ptr, size * nmemb);
    return size * nmemb;
}

// POST /v1/messages with "raw":true -> text/plain body. Returns malloc'd
// string or NULL on transport error.
static char *proxy_raw_call(int port, const char *model, const char *prompt,
                            long timeout_ms, char *err, size_t errlen) {
    JVal *req = jobj_new();
    jobj_set(req, "model", jstr_new(model));
    jobj_set(req, "max_tokens", jnum_new(8192));
    jobj_set(req, "raw", jbool_new(1));
    JVal *msgs = jarr_new();
    JVal *m = jobj_new();
    jobj_set(m, "role", jstr_new("user"));
    jobj_set(m, "content", jstr_new(prompt));
    jarr_push(msgs, m);
    jobj_set(req, "messages", msgs);
    char *body = jdump(req); jfree(req);

    char url[192];
    snprintf(url, sizeof url, "http://%s:%d/v1/messages", g_mcp_host, port);
    Buf out = {0};
    CURL *h = curl_easy_init();
    if (!h) { free(body); snprintf(err, errlen, "curl init failed"); return NULL; }
    struct curl_slist *hdr = NULL;
    hdr = curl_slist_append(hdr, "content-type: application/json");
    curl_easy_setopt(h, CURLOPT_URL, url);
    curl_easy_setopt(h, CURLOPT_POSTFIELDS, body);
    curl_easy_setopt(h, CURLOPT_POSTFIELDSIZE, (long)strlen(body));
    curl_easy_setopt(h, CURLOPT_HTTPHEADER, hdr);
    curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, resp_write);
    curl_easy_setopt(h, CURLOPT_WRITEDATA, &out);
    curl_easy_setopt(h, CURLOPT_TIMEOUT_MS, (long)timeout_ms);
    curl_easy_setopt(h, CURLOPT_CONNECTTIMEOUT, 10L);
    CURLcode cc = curl_easy_perform(h);
    long code = 0;
    curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &code);
    curl_slist_free_all(hdr);
    curl_easy_cleanup(h);
    free(body);
    if (cc != CURLE_OK) {
        snprintf(err, errlen, "proxy request failed: %s", curl_easy_strerror(cc));
        free(out.b); return NULL;
    }
    if (code != 200) {
        snprintf(err, errlen, "proxy HTTP %ld: %.200s", code, out.b ? out.b : "");
        free(out.b); return NULL;
    }
    return out.b ? out.b : strdup("");
}

static pthread_mutex_t g_outmu = PTHREAD_MUTEX_INITIALIZER;

static void send_msg(const JVal *o) {
    char *s = jdump(o);
    pthread_mutex_lock(&g_outmu);
    fputs(s, stdout); fputc('\n', stdout); fflush(stdout);
    pthread_mutex_unlock(&g_outmu);
    free(s);
}

static void send_result(JVal *id, JVal *result) {
    JVal *o = jobj_new();
    jobj_set(o, "jsonrpc", jstr_new("2.0"));
    if (id) { char *js = jdump(id); jobj_set(o, "id", jparse(js, strlen(js))); free(js); }
    else jobj_set(o, "id", jnull_new());
    jobj_set(o, "result", result);
    send_msg(o); jfree(o);
}

static void send_error(JVal *id, long code, const char *msg) {
    JVal *o = jobj_new();
    jobj_set(o, "jsonrpc", jstr_new("2.0"));
    if (id) { char *js = jdump(id); jobj_set(o, "id", jparse(js, strlen(js))); free(js); }
    else jobj_set(o, "id", jnull_new());
    JVal *e = jobj_new();
    jobj_set(e, "code", jnum_new(code));
    jobj_set(e, "message", jstr_new(msg));
    jobj_set(o, "error", e);
    send_msg(o); jfree(o);
}

static JVal *tool_def(void) {
    JVal *t = jobj_new();
    jobj_set(t, "name", jstr_new("subagent_inf"));
    jobj_set(t, "description", jstr_new(
        "Subagent with effectively unlimited requests — routes through the "
        "ctok gemini-web pool which has no rate limit. Use for parallel "
        "background work, bulk generation, or tasks that would exhaust a "
        "normal agent's quota. Provide a self-contained prompt; the result "
        "is the model's raw text output."));
    JVal *sch = jobj_new();
    jobj_set(sch, "type", jstr_new("object"));
    JVal *props = jobj_new();
    JVal *p_prompt = jobj_new();
    jobj_set(p_prompt, "type", jstr_new("string"));
    jobj_set(p_prompt, "description", jstr_new("Self-contained task prompt for the subagent"));
    jobj_set(props, "prompt", p_prompt);
    JVal *p_model = jobj_new();
    jobj_set(p_model, "type", jstr_new("string"));
    jobj_set(p_model, "description", jstr_new("Optional model override (default: gemini-web:auto)"));
    jobj_set(props, "model", p_model);
    jobj_set(sch, "properties", props);
    JVal *req = jarr_new(); jarr_push(req, jstr_new("prompt"));
    jobj_set(sch, "required", req);
    jobj_set(t, "inputSchema", sch);
    return t;
}

// ---------- tool-bridge mode ----------
// --toolbridge <file>: file contains the client's Anthropic `tools` array.
// tools/list serves them as MCP tools (input_schema -> inputSchema) and
// tools/call executes them locally via toolbridge.c.

static void load_bridge_tools(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n <= 0 || n > 8 * 1024 * 1024) { fclose(f); return; }
    char *b = malloc((size_t)n + 1);
    size_t got = fread(b, 1, (size_t)n, f);
    fclose(f);
    b[got] = 0;
    JVal *arr = jparse(b, got);
    free(b);
    if (arr && arr->t == J_ARR) g_bridge_tools = arr;
    else if (arr) jfree(arr);
}

// reload so a long-lived --http bridge picks up new client tool defs
static void reload_bridge_tools(void) {
    if (!g_toolbridge[0]) return;
    if (g_bridge_tools) { jfree(g_bridge_tools); g_bridge_tools = NULL; }
    load_bridge_tools(g_toolbridge);
}

// Anthropic tool {name,description,input_schema} -> MCP tool def
static JVal *bridge_tool_def(JVal *t) {
    JVal *o = jobj_new();
    const char *nm = jstr(jget(t, "name"));
    jobj_set(o, "name", jstr_new(nm ? nm : ""));
    const char *d = jstr(jget(t, "description"));
    jobj_set(o, "description", jstr_new(d ? d : ""));
    const JVal *sch = jget(t, "input_schema");
    if (!sch) sch = jget(t, "inputSchema");
    if (sch) {
        char *js = jdump(sch);
        jobj_set(o, "inputSchema", js ? jparse(js, strlen(js)) : jobj_new());
        free(js);
    } else {
        JVal *e = jobj_new();
        jobj_set(e, "type", jstr_new("object"));
        JVal *p = jobj_new();
        jobj_set(e, "properties", p);
        jobj_set(o, "inputSchema", e);
    }
    return o;
}

typedef struct {
    char *idjs, *name;
    JVal *args;      // owned copy of arguments
    int port;
} BridgeJob;

static void *bridge_call_thread(void *arg) {
    BridgeJob *j = arg;
    JVal *id = j->idjs ? jparse(j->idjs, strlen(j->idjs)) : NULL;
    TB out = {0};
    int rc = tb_call(j->name, j->args, &out);
    JVal *res = jobj_new();
    JVal *content = jarr_new();
    JVal *it = jobj_new();
    jobj_set(it, "type", jstr_new("text"));
    jobj_set(it, "text", jstrn_new(out.b ? out.b : "", out.n));
    jarr_push(content, it);
    jobj_set(res, "content", content);
    if (rc) jobj_set(res, "isError", jbool_new(1));
    send_result(id, res);   // takes ownership of res via jobj_set
    free(out.b);
    if (id) jfree(id);
    free(j->idjs); free(j->name); if (j->args) jfree(j->args); free(j);
    return NULL;
}

static void handle_bridge_call(JVal *msg) {
    const JVal *id = jget(msg, "id");
    const JVal *params = jget(msg, "params");
    const char *name = params ? jstr(jget(params, "name")) : NULL;
    const JVal *args = params ? jget(params, "arguments") : NULL;

    BridgeJob *j = calloc(1, sizeof *j);
    j->idjs = id ? jdump(id) : NULL;
    j->name = name ? strdup(name) : strdup("");
    if (args) { char *js = jdump(args); j->args = js ? jparse(js, strlen(js)) : NULL; free(js); }

    pthread_t t;
    if (pthread_create(&t, NULL, bridge_call_thread, j) == 0) pthread_detach(t);
    else bridge_call_thread(j);
}

typedef struct {
    char *idjs, *name, *prompt, *model;
    int port;
} CallJob;

static void *call_thread(void *arg) {
    CallJob *j = arg;
    JVal *id = j->idjs ? jparse(j->idjs, strlen(j->idjs)) : NULL;
    const char *name = j->name;
    if (!name || strcmp(name, "subagent_inf")) {
        send_error(id, -32602, "unknown tool");
        goto out;
    }
    if (!j->prompt || !*j->prompt) {
        send_error(id, -32602, "prompt is required");
        goto out;
    }
    {
        char err[512] = {0};
        char *out = proxy_raw_call(j->port, j->model, j->prompt, 600000, err, sizeof err);
        JVal *res = jobj_new();
        JVal *content = jarr_new();
        JVal *it = jobj_new();
        jobj_set(it, "type", jstr_new("text"));
        jobj_set(it, "text", jstr_new(out ? out : (err[0] ? err : "subagent call failed")));
        jarr_push(content, it);
        jobj_set(res, "content", content);
        if (!out) jobj_set(res, "isError", jbool_new(1));
        send_result(id, res);
        free(out);
    }
out:
    if (id) jfree(id);
    free(j->idjs); free(j->name); free(j->prompt); free(j->model); free(j);
    return NULL;
}

static void handle_tools_call(JVal *msg, int port) {
    const JVal *id = jget(msg, "id");
    const JVal *params = jget(msg, "params");
    const char *name = params ? jstr(jget(params, "name")) : NULL;
    const JVal *args = params ? jget(params, "arguments") : NULL;
    const char *prompt = args ? jstr(jget(args, "prompt")) : NULL;
    const char *model = args ? jstr(jget(args, "model")) : NULL;

    CallJob *j = calloc(1, sizeof *j);
    j->idjs = id ? jdump(id) : NULL;
    j->name = name ? strdup(name) : NULL;
    j->prompt = prompt ? strdup(prompt) : strdup("");
    j->model = (model && *model) ? strdup(model) : strdup("gemini-web:auto");
    j->port = port;

    pthread_t t;
    if (pthread_create(&t, NULL, call_thread, j) == 0) pthread_detach(t);
    else { call_thread(j); }
}

// ---------- HTTP (streamable) transport ----------
// `ctok mcp --http --port N`: agy only supports http MCP servers
// (mcpCapabilities:{http:true}), so the tool bridge is served over a tiny
// HTTP/1.1 endpoint. Prints "ctok-mcp-http <port>" on stdout first so the
// parent can learn an ephemeral port; then serves POST /mcp with plain
// JSON responses (no SSE). One thread per connection.

static int g_http_port = 0;

// Synchronous dispatch for HTTP mode: returns the full JSON-RPC response
// message, or NULL for notifications.
static JVal *http_dispatch(JVal *msg, int port) {
    const JVal *id = jget(msg, "id");
    const char *method = jstr(jget(msg, "method"));
    if (!method) return NULL;
    JVal *res = NULL;

    if (!strcmp(method, "initialize") || !strcmp(method, "server/discover")) {
        res = jobj_new();
        const char *pv = jstr(jget(jget(msg, "params"), "protocolVersion"));
        jobj_set(res, "protocolVersion", jstr_new(pv && *pv ? pv : "2025-11-25"));
        JVal *caps = jobj_new();
        jobj_set(caps, "tools", jobj_new());
        jobj_set(res, "capabilities", caps);
        JVal *si = jobj_new();
        jobj_set(si, "name", jstr_new("ctok"));
        jobj_set(si, "version", jstr_new("1.0"));
        jobj_set(res, "serverInfo", si);
    } else if (!strcmp(method, "ping")) {
        res = jobj_new();
    } else if (!strcmp(method, "roots/list")) {
        res = jobj_new();
        jobj_set(res, "roots", jarr_new());
    } else if (!strcmp(method, "tools/list")) {
        reload_bridge_tools();
        res = jobj_new();
        JVal *arr = jarr_new();
        if (g_bridge_tools) {
            for (size_t i = 0; i < g_bridge_tools->len; i++)
                jarr_push(arr, bridge_tool_def(g_bridge_tools->items[i]));
        } else {
            jarr_push(arr, tool_def());
        }
        jobj_set(res, "tools", arr);
    } else if (!strcmp(method, "resources/list") || !strcmp(method, "prompts/list")) {
        res = jobj_new();
        jobj_set(res, !strcmp(method, "resources/list") ? "resources" : "prompts", jarr_new());
    } else if (!strcmp(method, "tools/call")) {
        const JVal *params = jget(msg, "params");
        const char *name = params ? jstr(jget(params, "name")) : NULL;
        const JVal *args = params ? jget(params, "arguments") : NULL;
        res = jobj_new();
        JVal *content = jarr_new();
        JVal *it = jobj_new();
        jobj_set(it, "type", jstr_new("text"));
        if (g_bridge_tools) {
            TB out = {0};
            int rc = tb_call(name ? name : "", (JVal *)args, &out);
            jobj_set(it, "text", jstrn_new(out.b ? out.b : "", out.n));
            free(out.b);
            if (rc) jobj_set(res, "isError", jbool_new(1));
        } else {
            // subagent_inf path — synchronous proxy call
            const char *prompt = args ? jstr(jget(args, "prompt")) : NULL;
            const char *model = args ? jstr(jget(args, "model")) : NULL;
            char err[512] = {0};
            char *out = NULL;
            if (prompt && *prompt)
                out = proxy_raw_call(port, (model && *model) ? model : "gemini-web:auto",
                                     prompt, 600000, err, sizeof err);
            jobj_set(it, "text", jstr_new(out ? out : (err[0] ? err : "subagent call failed")));
            free(out);
            if (!out) jobj_set(res, "isError", jbool_new(1));
        }
        jarr_push(content, it);
        jobj_set(res, "content", content);
    } else {
        // unknown method with id -> JSON-RPC error
        if (!id) return NULL;
        JVal *o = jobj_new();
        jobj_set(o, "jsonrpc", jstr_new("2.0"));
        if (id->t == J_NUM) jobj_set(o, "id", jnum_new(id->num));
        else if (id->t == J_STR) jobj_set(o, "id", jstr_new(id->str));
        else jobj_set(o, "id", jnull_new());
        JVal *e = jobj_new();
        jobj_set(e, "code", jnum_new(-32601));
        jobj_set(e, "message", jstr_new("method not found"));
        jobj_set(o, "error", e);
        return o;
    }

    // wrap res into a JSON-RPC response
    JVal *o = jobj_new();
    jobj_set(o, "jsonrpc", jstr_new("2.0"));
    if (id) {
        if (id->t == J_NUM) jobj_set(o, "id", jnum_new(id->num));
        else if (id->t == J_STR) jobj_set(o, "id", jstr_new(id->str));
        else jobj_set(o, "id", jnull_new());
    } else jobj_set(o, "id", jnull_new());
    jobj_set(o, "result", res);
    return o;
}

static void http_respond(int fd, int code, const char *ctype, const char *body, size_t blen) {
    char hdr[512];
    int hl = snprintf(hdr, sizeof hdr,
        "HTTP/1.1 %d %s\r\ncontent-type: %s\r\ncontent-length: %zu\r\n"
        "connection: close\r\n\r\n",
        code, code == 200 ? "OK" : code == 202 ? "Accepted" : "Error", ctype, blen);
    write(fd, hdr, (size_t)hl);
    if (blen) write(fd, body, blen);
}

static void *http_conn(void *arg) {
    int fd = (int)(intptr_t)arg;
    // read headers
    char *buf = malloc(65536); size_t n = 0, cap = 65536;
    int hdr_end = -1;
    while (n + 1 < cap) {
        ssize_t r = read(fd, buf + n, cap - n - 1);
        if (r <= 0) goto out;
        n += (size_t)r; buf[n] = 0;
        char *he = strstr(buf, "\r\n\r\n");
        if (he) { hdr_end = (int)(he - buf); break; }
    }
    if (hdr_end < 0) goto out;
    long clen = 0;
    char *cl = strcasestr(buf, "content-length:");
    if (cl && cl < buf + hdr_end) clen = strtol(cl + 15, NULL, 10);
    if (clen < 0 || clen > 32 * 1024 * 1024) goto out;
    size_t body_off = (size_t)hdr_end + 4;
    // grow buffer if needed for body
    while (n < body_off + (size_t)clen) {
        if (n + 4096 > cap) {
            if (cap >= 40 * 1024 * 1024) goto out;
            cap *= 2; buf = realloc(buf, cap);
        }
        ssize_t r = read(fd, buf + n, cap - n - 1);
        if (r <= 0) break;
        n += (size_t)r;
    }
    if (!strncasecmp(buf, "POST", 4)) {
        JVal *msg = jparse(buf + body_off, (size_t)clen);
        if (msg && getenv("CTOK_MCP_DEBUG")) {
            fprintf(stderr, "[mcp-http] %s %s id=%s\n",
                    jstr(jget(msg, "method")) ? jstr(jget(msg, "method")) : "?",
                    jstr(jget(jget(msg, "params"), "name")) ? jstr(jget(jget(msg, "params"), "name")) : "",
                    jstr(jget(msg, "id")) ? jstr(jget(msg, "id")) : "-");
        }
        if (msg) {
            JVal *resp = http_dispatch(msg, g_http_port);
            jfree(msg);
            if (resp) {
                char *js = jdump(resp);
                http_respond(fd, 200, "application/json", js, strlen(js));
                free(js); jfree(resp);
            } else {
                http_respond(fd, 202, "application/json", "", 0);
            }
        } else {
            http_respond(fd, 400, "application/json", "{\"error\":\"bad json\"}", 21);
        }
    } else if (!strncasecmp(buf, "GET", 3)) {
        // streamable-http GET opens an SSE stream; we don't stream — 405
        http_respond(fd, 405, "application/json", "{\"error\":\"get not supported\"}", 30);
    } else {
        http_respond(fd, 404, "application/json", "{\"error\":\"not found\"}", 22);
    }
out:
    close(fd);
    free(buf);
    return NULL;
}

static int cmd_mcp_http(int port) {
    int srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) return 1;
    int one = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = htons((uint16_t)port);
    if (bind(srv, (struct sockaddr *)&sa, sizeof sa) || listen(srv, 16)) {
        close(srv);
        fprintf(stderr, "ctok mcp --http: cannot bind 127.0.0.1:%d\n", port);
        return 1;
    }
    socklen_t sl = sizeof sa;
    getsockname(srv, (struct sockaddr *)&sa, &sl);
    g_http_port = ntohs(sa.sin_port);
    // banner line: parent reads this to learn the port
    printf("ctok-mcp-http %d\n", g_http_port);
    fflush(stdout);
    for (;;) {
        int c = accept(srv, NULL, NULL);
        if (c < 0) continue;
        pthread_t t;
        if (pthread_create(&t, NULL, http_conn, (void *)(intptr_t)c) == 0) pthread_detach(t);
        else close(c);
    }
}

int cmd_mcp(int argc, char **argv) {
    int port = MCP_PORT_DEFAULT;
    int http_mode = 0;
    const char *mh = getenv("CTOK_MCP_HOST");
    if (mh && *mh) snprintf(g_mcp_host, sizeof g_mcp_host, "%s", mh);
    for (int i = 0; i < argc; i++) {
        if (!strcmp(argv[i], "--port") && i + 1 < argc) port = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--http")) http_mode = 1;
        else if (!strcmp(argv[i], "--toolbridge") && i + 1 < argc) {
            snprintf(g_toolbridge, sizeof g_toolbridge, "%s", argv[++i]);
        }
    }
    if (g_toolbridge[0]) load_bridge_tools(g_toolbridge);
    const char *pe = getenv("CTOK_PORT");
    if (pe && *pe) port = atoi(pe);
    if (http_mode) return cmd_mcp_http(port);

    char *line = NULL; size_t cap = 0; ssize_t n;
    while ((n = getline(&line, &cap, stdin)) > 0) {
        while (n > 0 && (line[n-1] == '\n' || line[n-1] == '\r')) line[--n] = 0;
        if (!n) continue;
        JVal *msg = jparse(line, (size_t)n);
        if (!msg) continue;
        // notifications have no id -> no response
        const JVal *id = jget(msg, "id");
        const char *method = jstr(jget(msg, "method"));
        if (!method) { jfree(msg); continue; }

        if (!strcmp(method, "initialize")) {
            JVal *res = jobj_new();
            // echo the client's protocol version when present (agy sends 2025-11-25)
            const char *pv = jstr(jget(jget(msg, "params"), "protocolVersion"));
            jobj_set(res, "protocolVersion", jstr_new(pv && *pv ? pv : "2024-11-05"));
            JVal *caps = jobj_new();
            JVal *tools = jobj_new();
            jobj_set(caps, "tools", tools);
            jobj_set(res, "capabilities", caps);
            JVal *si = jobj_new();
            jobj_set(si, "name", jstr_new("ctok"));
            jobj_set(si, "version", jstr_new("1.0"));
            jobj_set(res, "serverInfo", si);
            send_result((JVal *)id, res);
        } else if (!strcmp(method, "server/discover")) {
            JVal *res = jobj_new();
            JVal *caps = jobj_new();
            JVal *tl = jobj_new();
            jobj_set(caps, "tools", tl);
            jobj_set(res, "capabilities", caps);
            JVal *si = jobj_new();
            jobj_set(si, "name", jstr_new("ctok"));
            jobj_set(si, "version", jstr_new("1.0"));
            jobj_set(res, "serverInfo", si);
            send_result((JVal *)id, res);
        } else if (!strcmp(method, "roots/list")) {
            JVal *res = jobj_new();
            jobj_set(res, "roots", jarr_new());
            send_result((JVal *)id, res);
        } else if (!strcmp(method, "ping")) {
            send_result((JVal *)id, jobj_new());
        } else if (!strcmp(method, "tools/list")) {
            reload_bridge_tools();
            JVal *res = jobj_new();
            JVal *arr = jarr_new();
            if (g_bridge_tools) {
                for (size_t i = 0; i < g_bridge_tools->len; i++)
                    jarr_push(arr, bridge_tool_def(g_bridge_tools->items[i]));
            } else {
                jarr_push(arr, tool_def());
            }
            jobj_set(res, "tools", arr);
            send_result((JVal *)id, res);
        } else if (!strcmp(method, "resources/list") || !strcmp(method, "prompts/list")) {
            JVal *res = jobj_new();
            jobj_set(res, !strcmp(method, "resources/list") ? "resources" : "prompts", jarr_new());
            send_result((JVal *)id, res);
        } else if (!strcmp(method, "tools/call")) {
            if (g_bridge_tools) handle_bridge_call(msg);
            else handle_tools_call(msg, port);
        } else if (id) {
            send_error((JVal *)id, -32601, "method not found");
        }
        jfree(msg);
    }
    free(line);
    return 0;
}
