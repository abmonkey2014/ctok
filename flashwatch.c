// flashwatch — readonly live viewer for ctok flash-agent jobs.
// Tails a remote (or local) agent.log over ssh, parses claude stream-json
// events, and renders a Claude-Code-style screen in ncurses. Redraws only
// changed cells (ncurses doupdate diffing), ~20fps.
//
// usage: flashwatch <job> <ssh-host>     (host required; FLASHWATCH_FILE watches a local file)
//        FLASHWATCH_FILE=/path/file flashwatch <job>   # local file, no ssh
//        keys: q quit, r force reconnect

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <time.h>
#include <stdarg.h>
#include <sys/select.h>
#include <ncurses.h>

#include "json.h"

#define MAXLINES 20000
#define LIVECAP  (256 * 1024)

typedef struct {
    char **v;
    size_t n, cap;
} Lines;

static Lines T;          // transcript scrollback
static char *live = NULL; // current streaming message
static size_t live_n = 0, live_cap = 0;
static char status[512] = "connecting";
static char model[128] = "";
static int round_no = 0, round_max = 0;
static time_t round_t = 0, last_data = 0;
static int connected = 0;

static void die(const char *m) { endwin(); fprintf(stderr, "%s\n", m); exit(1); }

static void lines_pushn(Lines *l, const char *s, size_t n) {
    if (l->n == MAXLINES) {           // drop oldest half when full
        size_t drop = MAXLINES / 2;
        for (size_t i = 0; i < drop; i++) free(l->v[i]);
        memmove(l->v, l->v + drop, (l->n - drop) * sizeof(char *));
        l->n -= drop;
    }
    if (l->n == l->cap) {
        l->cap = l->cap ? l->cap * 2 : 1024;
        l->v = realloc(l->v, l->cap * sizeof(char *));
        if (!l->v) die("oom");
    }
    l->v[l->n] = malloc(n + 1);
    if (!l->v[l->n]) die("oom");
    memcpy(l->v[l->n], s, n);
    l->v[l->n][n] = 0;
    l->n++;
}

static void lines_push(Lines *l, const char *s) { lines_pushn(l, s, strlen(s)); }

// split s on '\n' and push each piece (empty pieces kept as blank lines)
static void lines_push_text(Lines *l, const char *s) {
    const char *p = s;
    while (1) {
        const char *nl = strchr(p, '\n');
        if (!nl) { lines_push(l, p); break; }
        lines_pushn(l, p, (size_t)(nl - p));
        p = nl + 1;
    }
}

static void live_add(const char *s, size_t n) {
    if (live_n + n + 1 > LIVECAP) {    // keep tail only
        size_t drop = live_n + n + 1 - LIVECAP;
        memmove(live, live + drop, live_n - drop);
        live_n -= drop;
    }
    if (!live) { live_cap = LIVECAP; live = malloc(live_cap); if (!live) die("oom"); }
    memcpy(live + live_n, s, n);
    live_n += n;
    live[live_n] = 0;
}

static void live_clear(void) {
    if (live) { free(live); live = NULL; }
    live_n = live_cap = 0;
}

// promote live buffer into transcript
static void live_commit(Lines *l) {
    if (live && live_n) lines_push_text(l, live);
    live_clear();
}

static const char *jstr_(const JVal *o, const char *k) {
    const JVal *v = jget(o, k);
    return (v && v->t == J_STR) ? v->str : NULL;
}
static double jnum_(const JVal *o, const char *k) {
    const JVal *v = jget(o, k);
    return (v && v->t == J_NUM) ? v->num : 0;
}
static int jbool_(const JVal *o, const char *k) {
    const JVal *v = jget(o, k);
    return (v && v->t == J_BOOL) ? v->boolean : 0;
}

static void trunc_line(char *dst, size_t cap, const char *src) {
    size_t n = strlen(src);
    if (n >= cap) n = cap - 1;
    memcpy(dst, src, n); dst[n] = 0;
    for (char *p = dst; *p; p++) if (*p == '\n' || *p == '\r') *p = ' ';
}

static void pushf(Lines *l, const char *fmt, ...) {
    char buf[1024];
    va_list ap; va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    lines_push(l, buf);
}

// extract first text from tool_result content (string or block array)
static void tool_result_text(const JVal *c, char *out, size_t cap) {
    out[0] = 0;
    if (!c) return;
    if (c->t == J_STR) { trunc_line(out, cap, c->str); return; }
    if (c->t == J_ARR) {
        for (size_t i = 0; i < c->len; i++) {
            const JVal *b = c->items[i];
            const char *t = jstr_(b, "text");
            if (t) { trunc_line(out, cap, t); return; }
        }
    }
}

static void handle_json(const char *line) {
    JVal *o = jparse(line, strlen(line));
    if (!o) { lines_push(&T, line); return; }   // not json -> raw
    const char *type = jstr_(o, "type");
    if (!type) { jfree(o); return; }

    if (!strcmp(type, "system")) {
        const char *sub = jstr_(o, "subtype");
        const char *m = jstr_(o, "model");
        if (m) { snprintf(model, sizeof model, "%s", m); }
        if (sub && !strcmp(sub, "init")) {
            snprintf(status, sizeof status, "session %s",
                     jstr_(o, "session_id") ? jstr_(o, "session_id") : "?");
        }
    } else if (!strcmp(type, "stream_event")) {
        const JVal *ev = jget(o, "event");
        const char *et = ev ? jstr_(ev, "type") : NULL;
        if (et && !strcmp(et, "content_block_delta")) {
            const JVal *d = jget(ev, "delta");
            const char *dt = d ? jstr_(d, "type") : NULL;
            const char *tx = d ? jstr_(d, "text") : NULL;
            if (tx && dt && (!strcmp(dt, "text_delta") || !strcmp(dt, "thinking_delta")))
                live_add(tx, strlen(tx));
        } else if (et && !strcmp(et, "message_start")) {
            const JVal *msg = jget(ev, "message");
            const char *m = msg ? jstr_(msg, "model") : NULL;
            if (m) snprintf(model, sizeof model, "%s", m);
        }
    } else if (!strcmp(type, "assistant")) {
        const JVal *msg = jget(o, "message");
        const JVal *content = msg ? jget(msg, "content") : NULL;
        int promoted = 0;
        if (live && live_n) { live_commit(&T); promoted = 1; }
        if (content && content->t == J_ARR) {
            for (size_t i = 0; i < content->len; i++) {
                const JVal *b = content->items[i];
                const char *bt = jstr_(b, "type");
                if (!bt) continue;
                if (!strcmp(bt, "tool_use")) {
                    const char *nm = jstr_(b, "name");
                    const JVal *in = jget(b, "input");
                    char *js = in ? jdump(in) : NULL;
                    char sum[160]; trunc_line(sum, sizeof sum, js ? js : "{}");
                    free(js);
                    pushf(&T, "  %s %s", nm ? nm : "?", sum);
                } else if (!strcmp(bt, "thinking")) {
                    const char *t = jstr_(b, "thinking");
                    if (t && *t) pushf(&T, "  ~ %s", t);
                } else if (!strcmp(bt, "text") && !promoted) {
                    const char *t = jstr_(b, "text");
                    if (t) lines_push_text(&T, t);
                }
            }
        }
    } else if (!strcmp(type, "user")) {
        const JVal *msg = jget(o, "message");
        const JVal *content = msg ? jget(msg, "content") : NULL;
        if (content && content->t == J_ARR) {
            for (size_t i = 0; i < content->len; i++) {
                const JVal *b = content->items[i];
                if (jstr_(b, "type") && !strcmp(jstr_(b, "type"), "tool_result")) {
                    char txt[200];
                    tool_result_text(jget(b, "content"), txt, sizeof txt);
                    pushf(&T, "  %s", txt[0] ? txt : "(empty result)");
                } else if (jstr_(b, "type") && !strcmp(jstr_(b, "type"), "text")) {
                    const char *t = jstr_(b, "text");
                    if (t) lines_push_text(&T, t);
                }
            }
        }
    } else if (!strcmp(type, "result")) {
        int err = jbool_(o, "is_error");
        const char *sub = jstr_(o, "subtype");
        double ms = jnum_(o, "duration_ms");
        long turns = (long)jnum_(o, "num_turns");
        snprintf(status, sizeof status, "%s | %ld turns | %.1fs%s",
                 sub ? sub : "done", turns, ms / 1000.0, err ? " | ERROR" : "");
        if (err) {
            const char *r = jstr_(o, "result");
            if (r) { char t2[300]; trunc_line(t2, sizeof t2, r); pushf(&T, "!! %s", t2); }
        }
    }
    jfree(o);
}

static void handle_line(char *line) {
    // strip trailing newline
    size_t n = strlen(line);
    while (n && (line[n-1] == '\n' || line[n-1] == '\r')) line[--n] = 0;
    if (!n) return;
    last_data = time(NULL);

    if (!strncmp(line, "[flash-agent]", 13)) {
        // "[flash-agent] JOB round 12/1000000 21:08:03" or error/done notes
        char job[64];
        int r = 0, m = 0;
        if (sscanf(line, "[flash-agent] %63s round %d/%d", job, &r, &m) == 3) {
            round_no = r; round_max = m; round_t = time(NULL);
            snprintf(status, sizeof status, "round %d/%d", r, m);
        } else {
            snprintf(status, sizeof status, "%s", line + 13);
            while (*status == ' ') memmove(status, status + 1, strlen(status));
        }
        return;
    }
    if (line[0] == '{') handle_json(line);
    else lines_push(&T, line);
}

// ---------- io ----------
static const char *flash_root(void) {
    const char *r = getenv("FLASHWATCH_ROOT");
    return r && *r ? r : "/srv/ctok-stack/ctok-data";
}

static FILE *open_src(const char *job, const char *host) {
    char cmd[1024];
    const char *f = getenv("FLASHWATCH_FILE");
    if (f) { snprintf(cmd, sizeof cmd, "tail -f -n 40 '%s'", f); }
    else {
        char path[512];
        snprintf(path, sizeof path, "%s/workspaces/%s/agent.log", flash_root(), job);
        snprintf(cmd, sizeof cmd,
                 "ssh -o BatchMode=yes -o ServerAliveInterval=15 -o ConnectTimeout=8 %s "
                 "'tail -f -n 40 %s'", host, path);
    }
    return popen(cmd, "r");
}

static void render(void) {
    int Y = LINES, X = COLS;
    if (Y < 8 || X < 40) return;

    // status bar
    attron(A_REVERSE);
    mvhline(0, 0, ' ', X);
    mvprintw(0, 1, " %s ", "flashwatch");
    attroff(A_REVERSE);
    char bar[600];
    time_t now = time(NULL);
    const char *spin = connected ? "●" : "○";
    if (round_no && model[0])
        snprintf(bar, sizeof bar, "%s round %d/%d | %s | %s | %s",
                 spin, round_no, round_max, model, status,
                 round_t ? "" : "");
    else
        snprintf(bar, sizeof bar, "%s %s | %s", spin, status, model);
    // append clock
    char clk[16]; strftime(clk, sizeof clk, "%H:%M:%S", localtime(&now));
    strncat(bar, " | ", sizeof bar - strlen(bar) - 1);
    strncat(bar, clk, sizeof bar - strlen(bar) - 1);
    mvprintw(0, 14, "%s", bar);
    if (round_t) {
        long el = (long)difftime(now, round_t);
        mvprintw(0, X - 12, "%lds", el);
    }

    // transcript: last lines that fit
    int area = Y - 5;                    // rows 1 .. Y-5
    size_t start = T.n > (size_t)area ? T.n - area : 0;
    int row = 1;
    for (size_t i = start; i < T.n && row < Y - 4; i++, row++) {
        const char *s = T.v[i];
        // crude wrap at screen width
        while (*s && row < Y - 4) {
            int w = X - 1;
            int cls = 0;
            const char *p = s;
            // color hints baked into pushed lines via prefixes
            if (!strncmp(p, "!! ", 3)) { wattron(stdscr, COLOR_PAIR(2)); cls = 2; p += 3; }
            else if (!strncmp(p, "  ~ ", 4)) { wattron(stdscr, COLOR_PAIR(3)); cls = 3; p += 4; }
            mvwaddnstr(stdscr, row, 0, p, w);
            if (cls) wattroff(stdscr, COLOR_PAIR(cls));
            // advance s past w display cols (approx by bytes; utf8 may clip)
            int adv = 0; const char *q = p;
            while (*q && adv < w) { adv += (*q & 0xC0) != 0x80 ? 1 : 0; q++; }
            s = q;
            if (!*s) break;
            row++;
        }
        row--; // for-loop also increments
    }

    // live streaming region: last few lines of livebuf, dim
    int live_rows = Y - row - 2;
    if (live_rows > 4) live_rows = 4;
    if (live && live_n && live_rows > 0) {
        // find start of last live_rows newlines
        const char *p = live + live_n;
        int lines_left = live_rows;
        while (p > live && lines_left > 0) {
            if (*--p == '\n') lines_left--;
        }
        if (lines_left > 0) p = live;
        // render up to live_rows lines
        int lr = 0;
        wattron(stdscr, COLOR_PAIR(3));
        while (*p && lr < live_rows) {
            const char *nl = strchr(p, '\n');
            int len = nl ? (int)(nl - p) : (int)strlen(p);
            mvwaddnstr(stdscr, Y - 3 - live_rows + 1 + lr, 1, p, X - 2 > len ? len : X - 2);
            lr++;
            if (!nl) break;
            p = nl + 1;
        }
        wattroff(stdscr, COLOR_PAIR(3));
        mvprintw(Y - 3 - live_rows + 1 + lr < Y - 1 ? Y - 3 - live_rows + 1 + lr : Y - 2, 0, "");
        // cursor-ish marker on first live line
        mvprintw(Y - 3 - live_rows + 1, 0, "▌");
    }

    // footer
    attron(A_DIM);
    mvhline(Y - 1, 0, ' ', X);
    mvprintw(Y - 1, 1, " q quit | r reconnect | %zu lines", T.n);
    attroff(A_DIM);

    refresh();   // ncurses sends only changed cells
}

int main(int argc, char **argv) {
    const char *job = argc > 1 ? argv[1] : "gilla-il2cpp";
    const char *host = argc > 2 ? argv[2] : NULL;
    if (!host && !getenv("FLASHWATCH_FILE")) {
        fprintf(stderr, "usage: flashwatch <job> <ssh-host>   (or FLASHWATCH_FILE=<path>)\n");
        return 2;
    }
    if (!strcmp(job, "-h") || !strcmp(job, "--help")) {
        fprintf(stderr,
            "flashwatch <job> [ssh-host]   live readonly viewer for a ctok flash job\n"
            "  host: user@host (required unless FLASHWATCH_FILE)\n"
            "  env FLASHWATCH_FILE=<path>  watch a local file instead of ssh\n"
            "  FLASHWATCH_DUMP=1            headless: print parsed state and exit\n"
            "  keys: q quit, r reconnect\n");
        return 0;
    }

    if (getenv("FLASHWATCH_DUMP")) {   // headless test: process then print state
        char cmd[1024];
        const char *f = getenv("FLASHWATCH_FILE");
        if (f) snprintf(cmd, sizeof cmd, "tail -n 2000 '%s'", f);
        else {
            char path[512];
            snprintf(path, sizeof path, "%s/workspaces/%s/agent.log", flash_root(), job);
            snprintf(cmd, sizeof cmd, "ssh -o BatchMode=yes %s 'tail -n 200 %s'", host, path);
        }
        FILE *df = popen(cmd, "r");
        if (!df) { fprintf(stderr, "no src\n"); return 1; }
        ssize_t n;
        // FILE* from popen is buffered text; use fread loop
        char buf[65536]; size_t used = 0; static char acc[1 << 20];
        while ((n = fread(buf, 1, sizeof buf, df)) > 0) {
            memcpy(acc + used, buf, n); used += n; acc[used] = 0;
            char *p = acc, *e;
            while ((e = memchr(p, '\n', used - (size_t)(p - acc)))) {
                *e = 0; handle_line(p);
                size_t adv = (size_t)(e - acc) + 1;
                memmove(acc, acc + adv, used - adv); used -= adv;
                p = acc;
            }
        }
        pclose(df);
        printf("STATUS: %s | round %d/%d | model %s\n", status, round_no, round_max, model);
        for (size_t i = 0; i < T.n; i++) printf("%s\n", T.v[i]);
        if (live && live_n) printf("LIVE> %s\n", live);
        return 0;
    }

    initscr();
    cbreak(); noecho(); keypad(stdscr, TRUE);
    nodelay(stdscr, TRUE);
    use_default_colors();
    if (has_colors()) {
        start_color();
        init_pair(1, COLOR_CYAN, -1);
        init_pair(2, COLOR_RED, -1);
        init_pair(3, COLOR_WHITE, -1);   // dim-ish via A_DIM attr instead
    }
    scrollok(stdscr, FALSE);

    FILE *fp = NULL;
    char *rbuf = NULL; size_t rlen = 0, rcap = 0;
    int last_ch = ERR;

    while (1) {
        // (re)connect
        if (!fp) {
            fp = open_src(job, host);
            if (!fp) { snprintf(status, sizeof status, "ssh failed — retrying"); }
            else connected = 1;
        }

        // pump available bytes (nonblocking-ish via select)
        if (fp) {
            int fd = fileno(fp);
            fd_set rf; FD_ZERO(&rf); FD_SET(fd, &rf);
            struct timeval tv = {0, 50000};   // 50ms = 20fps
            int sr = select(fd + 1, &rf, NULL, NULL, &tv);
            if (sr > 0 && FD_ISSET(fd, &rf)) {
                char chunk[65536];
                ssize_t n = read(fd, chunk, sizeof chunk - 1);
                if (n > 0) {
                    chunk[n] = 0;
                    if (rlen + n + 1 > rcap) {
                        rcap = (rlen + n + 1) * 2;
                        rbuf = realloc(rbuf, rcap);
                        if (!rbuf) die("oom");
                    }
                    memcpy(rbuf + rlen, chunk, n);
                    rlen += n; rbuf[rlen] = 0;
                    // extract complete lines
                    char *p = rbuf, *e;
                    size_t keep = 0;
                    while ((e = strchr(p, '\n'))) {
                        *e = 0;
                        handle_line(p);
                        keep = (size_t)(e - rbuf) + 1;
                        p = e + 1;
                    }
                    // move remainder to front
                    size_t rem = rlen - keep;
                    memmove(rbuf, rbuf + keep, rem);
                    rlen = rem; rbuf[rlen] = 0;
                } else {
                    // EOF / error -> reconnect
                    pclose(fp); fp = NULL; connected = 0;
                    free(rbuf); rbuf = NULL; rlen = rcap = 0;
                    snprintf(status, sizeof status, "disconnected — reconnecting");
                    usleep(1000000);
                    continue;
                }
            } else if (sr < 0) {
                die("select failed");
            }
        } else {
            struct timespec ts = {0, 50000000};
            nanosleep(&ts, NULL);
        }

        // keys
        last_ch = wgetch(stdscr);
        if (last_ch == 'q' || last_ch == 'Q') break;
        if (last_ch == 'r') {
            if (fp) { pclose(fp); fp = NULL; connected = 0; }
            free(rbuf); rbuf = NULL; rlen = rcap = 0;
        }

        render();
    }

    if (fp) pclose(fp);
    free(rbuf); free(live);
    for (size_t i = 0; i < T.n; i++) free(T.v[i]);
    free(T.v);
    endwin();
    return 0;
}
