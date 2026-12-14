// toolbridge.c - local execution of client (Claude Code) tool calls for the
// ctok MCP bridge. agy/devin sessions get the request's Anthropic `tools`
// array exposed as MCP tools; tools/call lands here and runs against the
// local machine — same trust level as the client itself.
//
// Covered: Read, Write, Edit, MultiEdit, Bash, Glob, Grep, LS, WebFetch,
// TodoWrite. Anything else returns an isError result so the model can fall
// back to the tagged-DSL text path.
#include "json.h"
#include "toolbridge.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdarg.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <dirent.h>
#include <errno.h>
#include <fnmatch.h>
#include <time.h>
#ifdef __APPLE__
#include <curl/curl.h>
#else
#include <curl-impersonate/curl/curl.h>
#endif

// ---------- SB ----------
static void tb_putn(TB *s, const char *p, size_t n) {
    if (!n) return;
    if (s->n + n + 1 > s->cap) {
        while (s->n + n + 1 > s->cap) s->cap = s->cap ? s->cap * 2 : 4096;
        s->b = realloc(s->b, s->cap);
    }
    memcpy(s->b + s->n, p, n); s->n += n; s->b[s->n] = 0;
}
static void tb_puts(TB *s, const char *p) { if (p) tb_putn(s, p, strlen(p)); }
static void tb_ch(TB *s, char c) { tb_putn(s, &c, 1); }
static void tb_fmt(TB *s, const char *fmt, ...) {
    char tmp[8192];
    va_list ap; va_start(ap, fmt); vsnprintf(tmp, sizeof tmp, fmt, ap); va_end(ap);
    tb_puts(s, tmp);
}
static void tb_free(TB *s) { free(s->b); s->b = NULL; s->n = s->cap = 0; }

static const char *jstrdef(const JVal *o, const char *k, const char *d) {
    const char *s = jstr(jget(o, k));
    return (s && *s) ? s : d;
}
static long jnumdef(const JVal *o, const char *k, long d) {
    return jnum(jget(o, k), d);
}

// ---------- subprocess with timeout, merged stdout+stderr, capped output ----------
#define TB_OUT_CAP (200 * 1024)
static long mono_ms(void) {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000;
}

static int run_cmd(const char *cmd, const char *cwd, long timeout_ms, TB *out) {
    int pfd[2];
    if (pipe(pfd)) return -1;
    pid_t pid = fork();
    if (pid == 0) {
        dup2(pfd[1], STDOUT_FILENO);
        dup2(pfd[1], STDERR_FILENO);
        close(pfd[0]); close(pfd[1]);
        if (cwd && *cwd) (void)chdir(cwd);
        execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
        _exit(127);
    }
    close(pfd[1]);
    fcntl(pfd[0], F_SETFL, O_NONBLOCK);
    long deadline = timeout_ms > 0 ? mono_ms() + timeout_ms : 0;
    char buf[8192];
    int killed = 0;
    for (;;) {
        struct pollfd fd = { .fd = pfd[0], .events = POLLIN };
        int pr = poll(&fd, 1, 200);
        if (pr > 0 && (fd.revents & (POLLIN | POLLHUP))) {
            ssize_t n = read(pfd[0], buf, sizeof buf);
            if (n > 0) {
                if (out->n < TB_OUT_CAP) tb_putn(out, buf, (size_t)n);
            } else if (n == 0) break;   // EOF: child exited and pipe drained
        }
        if (deadline && mono_ms() >= deadline) { kill(pid, SIGKILL); killed = 1; break; }
        if (pr == 0 && !deadline) {
            if (waitpid(pid, NULL, WNOHANG) == pid) break;
        }
    }
    // drain whatever is left
    for (;;) {
        ssize_t n = read(pfd[0], buf, sizeof buf);
        if (n <= 0) break;
        if (out->n < TB_OUT_CAP) tb_putn(out, buf, (size_t)n);
    }
    close(pfd[0]);
    int st = 0;
    waitpid(pid, &st, 0);
    if (killed) tb_puts(out, "\n[command timed out and was killed]");
    if (WIFEXITED(st)) return WEXITSTATUS(st);
    return 128;
}

static const char *def_cwd(void) {
    const char *c = getenv("CTOK_BRIDGE_CWD");
    if (c && *c) return c;
    c = getenv("HOME");
    return (c && *c) ? c : "/tmp";
}

// shell-quote a string for embedding in a sh -c command
static void shq(TB *o, const char *s) {
    tb_ch(o, '\'');
    for (; s && *s; s++) {
        if (*s == '\'') tb_puts(o, "'\\''");
        else tb_ch(o, *s);
    }
    tb_ch(o, '\'');
}

static char *read_file_n(const char *path, size_t *lenOut) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n < 0 || n > 64L * 1024 * 1024) { fclose(f); return NULL; }
    char *b = malloc((size_t)n + 1);
    if (!b) { fclose(f); return NULL; }
    size_t got = fread(b, 1, (size_t)n, f);
    fclose(f);
    b[got] = 0;
    if (lenOut) *lenOut = got;
    return b;
}

static int write_file_n(const char *path, const char *data, size_t len) {
    char *dir = strdup(path);
    char *sl = strrchr(dir, '/');
    if (sl && sl != dir) {
        *sl = 0;
        TB c = {0};
        tb_puts(&c, "mkdir -p "); shq(&c, dir);
        TB o = {0};
        run_cmd(c.b ? c.b : "", NULL, 10000, &o);
        tb_free(&c); tb_free(&o);
    }
    free(dir);
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    size_t w = fwrite(data, 1, len, f);
    fclose(f);
    return w == len ? 0 : -1;
}

// ---------- individual tools ----------
static void t_read(JVal *a, TB *o) {
    const char *path = jstr(jget(a, "file_path"));
    if (!path) { tb_puts(o, "error: file_path required"); return; }
    long off = jnumdef(a, "offset", 1);
    long lim = jnumdef(a, "limit", 0);
    FILE *f = fopen(path, "rb");
    if (!f) { tb_fmt(o, "error: cannot open %s: %s", path, strerror(errno)); return; }
    char *line = NULL; size_t lcap = 0; ssize_t ln;
    long idx = 0, shown = 0;
    TB body = {0};
    if (lim <= 0) lim = 2000;   // match Read's default page size
    while ((ln = getline(&line, &lcap, f)) > 0) {
        idx++;
        if (idx < off) continue;
        if (shown >= lim) break;
        tb_fmt(&body, "%5ld\t", idx);
        tb_putn(&body, line, (size_t)ln);
        shown++;
    }
    free(line); fclose(f);
    if (!body.n) tb_puts(o, "(empty or offset past end)");
    else {
        tb_puts(o, body.b);
        tb_fmt(o, "\n(%ld lines shown)", shown);
    }
    tb_free(&body);
}

static void t_write(JVal *a, TB *o) {
    const char *path = jstr(jget(a, "file_path"));
    const char *content = jstr(jget(a, "content"));
    if (!path || !content) { tb_puts(o, "error: file_path and content required"); return; }
    if (write_file_n(path, content, strlen(content))) {
        tb_fmt(o, "error: failed to write %s: %s", path, strerror(errno));
        return;
    }
    tb_fmt(o, "Wrote %zu bytes to %s", strlen(content), path);
}

// apply old->new replacement to buf; returns malloc'd new buffer or NULL on
// error (msg in o). Frees buf on success.
static char *apply_edit(char *buf, size_t n, const char *old_s, const char *new_s,
                        int replace_all, size_t *outLen, TB *o) {
    (void)n;
    if (!old_s || !*old_s) { tb_puts(o, "error: old_string empty"); return NULL; }
    size_t olen = strlen(old_s);
    char *p = buf;
    long count = 0;
    while ((p = strstr(p, old_s)) != NULL) {
        if (++count > 1 && !replace_all) break;
        p += olen;
    }
    if (!count) { tb_puts(o, "error: old_string not found in file"); return NULL; }
    if (count > 1 && !replace_all) {
        tb_puts(o, "error: old_string is not unique in file (add context or use replace_all)");
        return NULL;
    }
    TB r = {0};
    char *cur = buf;
    for (;;) {
        char *m = strstr(cur, old_s);
        if (!m) break;
        tb_putn(&r, cur, (size_t)(m - cur));
        tb_puts(&r, new_s);
        cur = m + olen;
        if (!replace_all) break;
    }
    tb_puts(&r, cur);
    free(buf);
    *outLen = r.n;
    return r.b;
}

static void t_edit(JVal *a, TB *o) {
    const char *path = jstr(jget(a, "file_path"));
    const char *old_s = jstr(jget(a, "old_string"));
    const char *new_s = jstr(jget(a, "new_string"));
    int rall = jbool(jget(a, "replace_all"), 0);
    if (!path || !old_s || !new_s) { tb_puts(o, "error: file_path, old_string, new_string required"); return; }
    size_t n = 0;
    char *buf = read_file_n(path, &n);
    if (!buf) { tb_fmt(o, "error: cannot read %s", path); return; }
    size_t nl = 0;
    char *nb = apply_edit(buf, n, old_s, new_s, rall, &nl, o);
    if (!nb) { free(buf); return; }
    if (write_file_n(path, nb, nl)) tb_fmt(o, "error: write to %s failed", path);
    else tb_fmt(o, "Edited %s", path);
    free(nb);
}

static void t_multiedit(JVal *a, TB *o) {
    const char *path = jstr(jget(a, "file_path"));
    const JVal *edits = jget(a, "edits");
    if (!path || !edits || edits->t != J_ARR || !edits->len) {
        tb_puts(o, "error: file_path and edits[] required"); return;
    }
    size_t n = 0;
    char *buf = read_file_n(path, &n);
    if (!buf) { tb_fmt(o, "error: cannot read %s", path); return; }
    size_t applied = 0;
    for (size_t i = 0; i < edits->len; i++) {
        JVal *e = edits->items[i];
        TB em = {0};
        size_t nl = 0;
        char *nb = apply_edit(buf, n, jstr(jget(e, "old_string")),
                              jstr(jget(e, "new_string")), 0, &nl, &em);
        if (!nb) {
            tb_fmt(o, "error: edit %zu failed: %s", i + 1, em.b ? em.b : "?");
            tb_free(&em);
            free(buf);
            return;
        }
        tb_free(&em);
        buf = nb; n = nl;
        applied++;
    }
    if (write_file_n(path, buf, n)) tb_fmt(o, "error: write to %s failed", path);
    else tb_fmt(o, "Applied %zu edit(s) to %s", applied, path);
    free(buf);
}

static void t_bash(JVal *a, TB *o) {
    const char *cmd = jstr(jget(a, "command"));
    if (!cmd || !*cmd) { tb_puts(o, "error: command required"); return; }
    long tmo = jnumdef(a, "timeout", 0);
    // Claude Code's Bash timeout is milliseconds (default 120s, max 600s)
    long ms = tmo > 0 ? tmo : 120000;
    if (ms < 1000) ms = 1000;
    if (ms > 600000) ms = 600000;
    TB r = {0};
    run_cmd(cmd, def_cwd(), ms, &r);
    if (!r.n) tb_puts(o, "(no output)");
    else {
        tb_putn(o, r.b, r.n);
        if (r.n >= TB_OUT_CAP) tb_puts(o, "\n[output truncated]");
    }
    tb_free(&r);
}

static void t_ls(JVal *a, TB *o) {
    const char *path = jstrdef(a, "path", ".");
    DIR *d = opendir(path);
    if (!d) { tb_fmt(o, "error: cannot open %s: %s", path, strerror(errno)); return; }
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        char full[4096];
        snprintf(full, sizeof full, "%s/%s", path, de->d_name);
        struct stat st;
        if (stat(full, &st) == 0 && S_ISDIR(st.st_mode)) tb_fmt(o, "%s/\n", de->d_name);
        else tb_fmt(o, "%s\n", de->d_name);
    }
    closedir(d);
}

static void t_glob(JVal *a, TB *o) {
    const char *pat = jstr(jget(a, "pattern"));
    const char *base = jstrdef(a, "path", def_cwd());
    if (!pat) { tb_puts(o, "error: pattern required"); return; }
    TB cmd = {0};
    tb_puts(&cmd, "rg --files --no-ignore -g "); shq(&cmd, pat); tb_ch(&cmd, ' '); shq(&cmd, base);
    TB r = {0};
    int rc = run_cmd(cmd.b ? cmd.b : "", NULL, 30000, &r);
    tb_free(&cmd);
    if (rc > 1) {   // rg missing/errored — stderr was merged into r
        tb_free(&r);
        r.b = NULL; r.n = r.cap = 0;
    }
    if (r.n) {
        tb_putn(o, r.b, r.n);
        tb_free(&r);
        return;
    }
    tb_free(&r);
    // fallback: find + fnmatch on basename and relative path
    TB fc = {0};
    tb_puts(&fc, "find "); shq(&fc, base); tb_puts(&fc, " -type f 2>/dev/null | head -20000");
    TB all = {0};
    run_cmd(fc.b ? fc.b : "", NULL, 30000, &all);
    tb_free(&fc);
    if (!all.b) { tb_puts(o, "(no matches)"); return; }
    char *save = NULL;
    long hits = 0;
    for (char *line = strtok_r(all.b, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        const char *bn = strrchr(line, '/');
        bn = bn ? bn + 1 : line;
        const char *rel = line;
        size_t bl = strlen(base);
        if (!strncmp(line, base, bl) && line[bl] == '/') rel = line + bl + 1;
        if (fnmatch(pat, bn, 0) == 0 || fnmatch(pat, rel, 0) == 0) {
            tb_puts(o, line); tb_ch(o, '\n');
            if (++hits >= 500) { tb_puts(o, "... (truncated)\n"); break; }
        }
    }
    if (!hits) tb_puts(o, "(no matches)");
    tb_free(&all);
}

static void t_grep(JVal *a, TB *o) {
    const char *pat = jstr(jget(a, "pattern"));
    if (!pat) { tb_puts(o, "error: pattern required"); return; }
    const char *path = jstrdef(a, "path", def_cwd());
    const char *glob = jstr(jget(a, "glob"));
    int icase = jbool(jget(a, "case_insensitive"), 0);
    TB cmd = {0};
    tb_puts(&cmd, "grep -rIn");
    if (icase) tb_ch(&cmd, 'i');
    tb_ch(&cmd, 'E');
    tb_puts(&cmd, " --exclude-dir=.git --exclude-dir=node_modules --exclude-dir=.next");
    if (glob) { tb_puts(&cmd, " --include="); shq(&cmd, glob); }
    tb_ch(&cmd, ' '); shq(&cmd, pat); tb_ch(&cmd, ' '); shq(&cmd, path);
    TB r = {0};
    int rc = run_cmd(cmd.b ? cmd.b : "", NULL, 60000, &r);
    tb_free(&cmd);
    if (rc > 1) {   // grep error (missing binary, bad pattern, ...)
        tb_fmt(o, "error: %s", (r.b && *r.b) ? r.b : "grep failed");
        tb_free(&r);
        return;
    }
    if (!r.n) tb_puts(o, "(no matches)");
    else {
        tb_putn(o, r.b, r.n);
        if (r.n >= TB_OUT_CAP) tb_puts(o, "\n[output truncated]");
    }
    tb_free(&r);
}

// ---------- WebFetch ----------
typedef struct { char *b; size_t n, cap; } WB;
#define WB_CAP (4 * 1024 * 1024)
static size_t wb_wr(char *p, size_t s, size_t nm, void *ud) {
    WB *w = ud;
    size_t n = s * nm;
    if (w->n < WB_CAP) {
        size_t take = w->n + n + 1 > WB_CAP ? WB_CAP - w->n : n;
        if (w->n + take + 1 > w->cap) { w->cap = (w->n + take + 1) * 2; w->b = realloc(w->b, w->cap); }
        memcpy(w->b + w->n, p, take); w->n += take; w->b[w->n] = 0;
    }
    return n;
}

static void html_to_text(const char *in, size_t n, TB *o) {
    TB t = {0};
    const char *p = in, *end = in + n;
    while (p < end && t.n < 200000) {
        if (*p == '<') {
            if (!strncmp(p, "<!--", 4)) {
                const char *e = strstr(p + 4, "-->");
                p = e ? e + 3 : end;
                continue;
            }
            const char *e = memchr(p, '>', (size_t)(end - p));
            if (!e) break;
            size_t tl = (size_t)(e - p);
            if (tl >= 7 && !strncasecmp(p, "<script", 7)) {
                const char *ce = strstr(e + 1, "</script>");
                p = ce ? ce + 9 : end;
                continue;
            }
            if (tl >= 6 && !strncasecmp(p, "<style", 6)) {
                const char *ce = strstr(e + 1, "</style>");
                p = ce ? ce + 8 : end;
                continue;
            }
            int br = (tl >= 3 && (!strncasecmp(p, "<br", 3) || !strncasecmp(p, "</p", 4) ||
                      !strncasecmp(p, "</div", 5) || !strncasecmp(p, "</li", 4) ||
                      !strncasecmp(p, "</h", 3) || !strncasecmp(p, "</tr", 4))) ? 1 : 0;
            tb_ch(&t, br ? '\n' : ' ');
            p = e + 1;
        } else {
            tb_ch(&t, *p++);
        }
    }
    TB r = {0};
    int sp = 0;
    for (char *q = t.b; q && *q;) {
        if (*q == '&') {
            char *sc = strchr(q, ';');
            if (sc && sc - q < 10) {
                size_t el = (size_t)(sc - q + 1);
                char ent[16]; memcpy(ent, q, el); ent[el] = 0;
                const char *rep = NULL;
                if (!strcmp(ent, "&amp;")) rep = "&";
                else if (!strcmp(ent, "&lt;")) rep = "<";
                else if (!strcmp(ent, "&gt;")) rep = ">";
                else if (!strcmp(ent, "&quot;")) rep = "\"";
                else if (!strcmp(ent, "&#39;") || !strcmp(ent, "&apos;")) rep = "'";
                else if (!strcmp(ent, "&nbsp;")) rep = " ";
                if (rep) { tb_puts(&r, rep); q = sc + 1; continue; }
            }
        }
        if (*q == ' ' || *q == '\t' || *q == '\r') { sp = 1; q++; continue; }
        if (*q == '\n') {
            if (r.n && r.b[r.n-1] != '\n') tb_ch(&r, '\n');
            sp = 0; q++; continue;
        }
        if (sp && r.n && r.b[r.n-1] != '\n') tb_ch(&r, ' ');
        tb_ch(&r, *q++);
        sp = 0;
    }
    char *s = r.b ? r.b : "";
    while (*s == ' ' || *s == '\n') s++;
    size_t l = strlen(s);
    while (l && (s[l-1] == ' ' || s[l-1] == '\n')) s[--l] = 0;
    int nl = 0;
    for (char *q = s; *q && o->n < 60000; q++) {
        if (*q == '\n') { if (++nl > 2) continue; }
        else nl = 0;
        tb_ch(o, *q);
    }
    tb_free(&t); tb_free(&r);
}

static void t_webfetch(JVal *a, TB *o) {
    const char *url = jstr(jget(a, "url"));
    if (!url || !*url) { tb_puts(o, "error: url required"); return; }
    WB w = {0};
    CURL *h = curl_easy_init();
    if (!h) { tb_puts(o, "error: curl init failed"); return; }
    curl_easy_setopt(h, CURLOPT_URL, url);
    curl_easy_setopt(h, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(h, CURLOPT_MAXREDIRS, 5L);
    curl_easy_setopt(h, CURLOPT_TIMEOUT, 30L);
    curl_easy_setopt(h, CURLOPT_USERAGENT, "ctok-toolbridge/1.0");
    curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, wb_wr);
    curl_easy_setopt(h, CURLOPT_WRITEDATA, &w);
    CURLcode cc = curl_easy_perform(h);
    long code = 0;
    curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &code);
    curl_easy_cleanup(h);
    if (cc != CURLE_OK) { tb_fmt(o, "error: fetch failed: %s", curl_easy_strerror(cc)); free(w.b); return; }
    if (code >= 400) { tb_fmt(o, "error: HTTP %ld", code); free(w.b); return; }
    if (w.b && w.n > 5 && (!strncasecmp(w.b, "<html", 5) || strstr(w.b, "<html"))) {
        html_to_text(w.b, w.n, o);
    } else {
        tb_putn(o, w.b ? w.b : "", w.n > 60000 ? 60000 : w.n);
        if (w.n > 60000) tb_puts(o, "\n[truncated]");
    }
    free(w.b);
}

// ---------- TodoWrite (in-memory per process) ----------
static JVal *g_todos = NULL;
static void t_todowrite(JVal *a, TB *o) {
    const JVal *todos = jget(a, "todos");
    if (todos && todos->t == J_ARR) {
        if (g_todos) jfree(g_todos);
        char *js = jdump(todos);
        g_todos = js ? jparse(js, strlen(js)) : NULL;
        free(js);
    }
    tb_fmt(o, "Todos updated (%zu items)", todos && todos->t == J_ARR ? todos->len : 0);
}

// ---------- dispatcher ----------
// returns 0 ok (o has result text), -1 -> caller marks isError
int tb_call(const char *name, JVal *args, TB *o) {
    memset(o, 0, sizeof *o);
    if (!name) { tb_puts(o, "error: missing tool name"); return -1; }
    JVal *tmpArgs = NULL;
    if (!args) { tmpArgs = jobj_new(); args = tmpArgs; }
    if (!strcmp(name, "Read") || !strcmp(name, "read")) t_read(args, o);
    else if (!strcmp(name, "Write") || !strcmp(name, "write")) t_write(args, o);
    else if (!strcmp(name, "Edit") || !strcmp(name, "edit")) t_edit(args, o);
    else if (!strcmp(name, "MultiEdit") || !strcmp(name, "multiedit")) t_multiedit(args, o);
    else if (!strcmp(name, "Bash") || !strcmp(name, "bash")) t_bash(args, o);
    else if (!strcmp(name, "Glob") || !strcmp(name, "glob")) t_glob(args, o);
    else if (!strcmp(name, "Grep") || !strcmp(name, "grep")) t_grep(args, o);
    else if (!strcmp(name, "LS") || !strcmp(name, "ls") || !strcmp(name, "ListDir")) t_ls(args, o);
    else if (!strcmp(name, "WebFetch") || !strcmp(name, "webfetch")) t_webfetch(args, o);
    else if (!strcmp(name, "TodoWrite") || !strcmp(name, "todowrite")) t_todowrite(args, o);
    else {
        tb_fmt(o, "error: tool \"%s\" is not implemented in the ctok tool bridge", name);
        if (tmpArgs) jfree(tmpArgs);
        return -1;
    }
    if (tmpArgs) jfree(tmpArgs);
    if (o->b && !strncmp(o->b, "error", 5)) return -1;
    return 0;
}
