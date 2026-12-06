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
#include <pthread.h>
#include "json.h"

#define MCP_PORT_DEFAULT 8317
static char g_mcp_host[128] = "127.0.0.1";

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

int cmd_mcp(int argc, char **argv) {
    int port = MCP_PORT_DEFAULT;
    const char *mh = getenv("CTOK_MCP_HOST");
    if (mh && *mh) snprintf(g_mcp_host, sizeof g_mcp_host, "%s", mh);
    for (int i = 0; i < argc; i++) {
        if (!strcmp(argv[i], "--port") && i + 1 < argc) port = atoi(argv[++i]);
    }
    const char *pe = getenv("CTOK_PORT");
    if (pe && *pe) port = atoi(pe);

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
            jobj_set(res, "protocolVersion", jstr_new("2024-11-05"));
            JVal *caps = jobj_new();
            JVal *tools = jobj_new();
            jobj_set(caps, "tools", tools);
            jobj_set(res, "capabilities", caps);
            JVal *si = jobj_new();
            jobj_set(si, "name", jstr_new("ctok"));
            jobj_set(si, "version", jstr_new("1.0"));
            jobj_set(res, "serverInfo", si);
            send_result((JVal *)id, res);
        } else if (!strcmp(method, "ping")) {
            send_result((JVal *)id, jobj_new());
        } else if (!strcmp(method, "tools/list")) {
            JVal *res = jobj_new();
            JVal *arr = jarr_new();
            jarr_push(arr, tool_def());
            jobj_set(res, "tools", arr);
            send_result((JVal *)id, res);
        } else if (!strcmp(method, "resources/list") || !strcmp(method, "prompts/list")) {
            JVal *res = jobj_new();
            jobj_set(res, !strcmp(method, "resources/list") ? "resources" : "prompts", jarr_new());
            send_result((JVal *)id, res);
        } else if (!strcmp(method, "tools/call")) {
            handle_tools_call(msg, port);
        } else if (id) {
            send_error((JVal *)id, -32601, "method not found");
        }
        jfree(msg);
    }
    free(line);
    return 0;
}
