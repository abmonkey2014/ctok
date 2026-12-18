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

// API key for authenticated proxy requests: $CTOK_API_KEY, else first key
// in ~/.claude-pool/apikeys.txt. Returns NULL when none is available.
static const char *mcp_key(void) {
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
    const char *mkey = mcp_key();
    if (mkey) {
        char kh[300];
        snprintf(kh, sizeof kh, "x-api-key: %s", mkey);
        hdr = curl_slist_append(hdr, kh);
    }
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

// ---------- desktop tools (X11/Xvfb + xdotool/scrot) ----------
// Available when DISPLAY is set and xdotool exists — used by agents driving
// a virtual XFCE desktop (Unity etc.). Screenshot returns an MCP image block
// for vision models plus a file path text-only models can Read.

static int desktop_available(void) {
    const char *d = getenv("DISPLAY");
    if (!d || !*d) return 0;
    return system("command -v xdotool >/dev/null 2>&1 && (command -v scrot >/dev/null 2>&1 || command -v import >/dev/null 2>&1)") == 0;
}

static char *sh_capture(const char *cmd) {
    FILE *f = popen(cmd, "r");
    if (!f) return NULL;
    Buf b = {0};
    char tmp[4096]; size_t n;
    while ((n = fread(tmp, 1, sizeof tmp, f)) > 0) buf_add(&b, tmp, n);
    int rc = pclose(f);
    if (rc != 0 && !b.n) { free(b.b); return NULL; }
    return b.b ? b.b : strdup("");
}

static char *b64_encode(const unsigned char *in, size_t n) {
    static const char *t = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t outn = ((n + 2) / 3) * 4 + 1;
    char *out = malloc(outn);
    size_t o = 0;
    for (size_t i = 0; i < n; i += 3) {
        unsigned v = in[i] << 16 | (i + 1 < n ? in[i+1] << 8 : 0) | (i + 2 < n ? in[i+2] : 0);
        out[o++] = t[(v >> 18) & 63]; out[o++] = t[(v >> 12) & 63];
        out[o++] = i + 1 < n ? t[(v >> 6) & 63] : '=';
        out[o++] = i + 2 < n ? t[v & 63] : '=';
    }
    out[o] = 0;
    return out;
}

static JVal *desktop_shot(int *is_err) {
    char path[256];
    snprintf(path, sizeof path, "/tmp/ctok-desktop-%ld.png", (long)getpid());
    char cmd[600];
    snprintf(cmd, sizeof cmd,
        "scrot -o '%s' 2>/dev/null || import -window root '%s' 2>/dev/null", path, path);
    char *r = sh_capture(cmd);
    free(r);
    FILE *f = fopen(path, "rb");
    if (!f) { *is_err = 1; return NULL; }
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    unsigned char *png = malloc(sz ? sz : 1);
    if (sz > 0 && fread(png, 1, sz, f) != (size_t)sz) { fclose(f); free(png); *is_err = 1; return NULL; }
    fclose(f);
    char *b64 = b64_encode(png, sz);
    free(png);
    JVal *res = jobj_new();
    JVal *content = jarr_new();
    JVal *img = jobj_new();
    jobj_set(img, "type", jstr_new("image"));
    jobj_set(img, "data", jstr_new(b64));
    jobj_set(img, "mimeType", jstr_new("image/png"));
    jarr_push(content, img);
    free(b64);
    JVal *it = jobj_new();
    char note[600];
    snprintf(note, sizeof note, "screenshot saved to %s (Read it for a closer look)", path);
    jobj_set(it, "type", jstr_new("text"));
    jobj_set(it, "text", jstr_new(note));
    jarr_push(content, it);
    jobj_set(res, "content", content);
    return res;
}

// run an xdotool command built from tool args; returns text result
static JVal *desktop_run(const char *tool, JVal *args, int *is_err) {
    char cmd[4096];
    const char *a_x = args ? jstr(jget(args, "x")) : NULL;
    const char *a_y = args ? jstr(jget(args, "y")) : NULL;
    const char *a_text = args ? jstr(jget(args, "text")) : NULL;
    const char *a_keys = args ? jstr(jget(args, "keys")) : NULL;
    const char *a_button = args ? jstr(jget(args, "button")) : NULL;
    const char *a_delta = args ? jstr(jget(args, "delta")) : NULL;
    int x = a_x ? atoi(a_x) : -1, y = a_y ? atoi(a_y) : -1;

    if (!strcmp(tool, "desktop_click")) {
        int b = a_button ? atoi(a_button) : 1;
        if (x < 0 || y < 0) { *is_err = 1; return NULL; }
        snprintf(cmd, sizeof cmd, "xdotool mousemove %d %d click %d", x, y, b);
    } else if (!strcmp(tool, "desktop_move")) {
        if (x < 0 || y < 0) { *is_err = 1; return NULL; }
        snprintf(cmd, sizeof cmd, "xdotool mousemove %d %d", x, y);
    } else if (!strcmp(tool, "desktop_type")) {
        if (!a_text || !*a_text) { *is_err = 1; return NULL; }
        // --file avoids all shell quoting issues with arbitrary text
        char tf[256];
        snprintf(tf, sizeof tf, "/tmp/ctok-type-%ld.txt", (long)getpid());
        FILE *f = fopen(tf, "w");
        if (!f) { *is_err = 1; return NULL; }
        fwrite(a_text, 1, strlen(a_text), f); fclose(f);
        snprintf(cmd, sizeof cmd, "xdotool type --file '%s'; rm -f '%s'", tf, tf);
    } else if (!strcmp(tool, "desktop_key")) {
        if (!a_keys || !*a_keys) { *is_err = 1; return NULL; }
        snprintf(cmd, sizeof cmd, "xdotool key -- '%s'", a_keys);
    } else if (!strcmp(tool, "desktop_scroll")) {
        int d = a_delta ? atoi(a_delta) : -1;
        if (x < 0 || y < 0) { *is_err = 1; return NULL; }
        int btn = d < 0 ? 5 : 4;
        int reps = d < 0 ? (-d > 10 ? 10 : -d) : (d > 10 ? 10 : d);
        if (reps < 1) reps = 1;
        snprintf(cmd, sizeof cmd, "xdotool mousemove %d %d click --repeat %d %d", x, y, reps, btn);
    } else if (!strcmp(tool, "desktop_active_window")) {
        snprintf(cmd, sizeof cmd, "xdotool getactivewindow getwindowname 2>/dev/null");
    } else { *is_err = 1; return NULL; }

    char *out = sh_capture(cmd);
    JVal *res = jobj_new();
    JVal *content = jarr_new();
    JVal *it = jobj_new();
    char msg[1200];
    if (!out || !*out) snprintf(msg, sizeof msg, "%s: ok", tool);
    else snprintf(msg, sizeof msg, "%s: %s", tool, out);
    jobj_set(it, "type", jstr_new("text"));
    jobj_set(it, "text", jstr_new(msg));
    jarr_push(content, it);
    jobj_set(res, "content", content);
    free(out);
    return res;
}

static JVal *desktop_tool_def(const char *name, const char *desc, const char **props, const char **req) {
    JVal *t = jobj_new();
    jobj_set(t, "name", jstr_new(name));
    jobj_set(t, "description", jstr_new(desc));
    JVal *sch = jobj_new();
    jobj_set(sch, "type", jstr_new("object"));
    JVal *pa = jobj_new();
    for (int i = 0; props[i]; i += 3) {
        JVal *p = jobj_new();
        jobj_set(p, "type", jstr_new(props[i + 1]));
        jobj_set(p, "description", jstr_new(props[i + 2] ? props[i + 2] : ""));
        jobj_set(pa, props[i], p);
    }
    jobj_set(sch, "properties", pa);
    if (req && req[0]) {
        JVal *r = jarr_new();
        for (int i = 0; req[i]; i++) jarr_push(r, jstr_new(req[i]));
        jobj_set(sch, "required", r);
    }
    jobj_set(t, "inputSchema", sch);
    return t;
}

static void append_desktop_defs(JVal *arr) {
    if (!desktop_available()) return;
    static const char *sp[] = {NULL};
    jarr_push(arr, desktop_tool_def("desktop_screenshot",
        "Capture the virtual desktop screen as a PNG image. Returns the image inline for vision models plus a file path.", sp, NULL));
    static const char *cp[] = {"x","number","x pixel","y","number","y pixel","button","number","mouse button (1=left,2=middle,3=right)",NULL};
    static const char *cr[] = {"x","y",NULL};
    jarr_push(arr, desktop_tool_def("desktop_click", "Move the mouse to (x,y) and click.", cp, cr));
    static const char *mp[] = {"x","number","x pixel","y","number","y pixel",NULL};
    jarr_push(arr, desktop_tool_def("desktop_move", "Move the mouse to (x,y) without clicking.", mp, cr));
    static const char *tp[] = {"text","string","text to type literally",NULL};
    static const char *tr[] = {"text",NULL};
    jarr_push(arr, desktop_tool_def("desktop_type", "Type literal text at the current mouse/keyboard focus.", tp, tr));
    static const char *kp[] = {"keys","string","xdotool key names e.g. Return, ctrl+a, Escape, Tab",NULL};
    static const char *kr[] = {"keys",NULL};
    jarr_push(arr, desktop_tool_def("desktop_key", "Press a key or key combo (xdotool syntax).", kp, kr));
    static const char *scp[] = {"x","number","x pixel","y","number","y pixel","delta","number","scroll amount, negative=down",NULL};
    jarr_push(arr, desktop_tool_def("desktop_scroll", "Scroll the mouse wheel at (x,y).", scp, cr));
    jarr_push(arr, desktop_tool_def("desktop_active_window",
        "Get the title of the currently focused window.", sp, NULL));
}

static int is_desktop_tool(const char *name) {
    return name && !strncmp(name, "desktop_", 8);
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
    char *idjs, *name, *prompt, *model, *argsjs;
    int port;
} CallJob;

static void *call_thread(void *arg) {
    CallJob *j = arg;
    JVal *id = j->idjs ? jparse(j->idjs, strlen(j->idjs)) : NULL;
    const char *name = j->name;
    if (is_desktop_tool(name)) {
        JVal *dargs = j->argsjs ? jparse(j->argsjs, strlen(j->argsjs)) : NULL;
        int derr = 0;
        JVal *dres = !strcmp(name, "desktop_screenshot")
            ? desktop_shot(&derr)
            : desktop_run(name, dargs, &derr);
        if (dres) send_result(id, dres);
        else send_error(id, -32603, "desktop tool failed (DISPLAY/xdotool/scrot unavailable?)");
        if (dargs) jfree(dargs);
        goto out;
    }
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
    free(j->idjs); free(j->name); free(j->prompt); free(j->model); free(j->argsjs); free(j);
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
    j->argsjs = args ? jdump(args) : NULL;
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
            append_desktop_defs(arr);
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
        int done = 0;
        if (g_bridge_tools) {
            TB out = {0};
            int rc = tb_call(name ? name : "", (JVal *)args, &out);
            jobj_set(it, "text", jstrn_new(out.b ? out.b : "", out.n));
            free(out.b);
            if (rc) jobj_set(res, "isError", jbool_new(1));
        } else if (is_desktop_tool(name)) {
            int derr = 0;
            JVal *dres = !strcmp(name, "desktop_screenshot")
                ? desktop_shot(&derr)
                : desktop_run(name, (JVal *)args, &derr);
            if (dres) {
                jfree(content); jfree(it); jfree(res);
                res = dres; done = 1;
            } else {
                jobj_set(it, "text", jstr_new("desktop tool failed (DISPLAY/xdotool/scrot unavailable?)"));
                jobj_set(res, "isError", jbool_new(1));
            }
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
        if (!done) {
            jarr_push(content, it);
            jobj_set(res, "content", content);
        }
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
                append_desktop_defs(arr);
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
