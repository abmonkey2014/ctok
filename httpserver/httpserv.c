// httpserv — minimal HTTP/1.1 server core (see httpserv.h).
// Self-contained: libc + pthread only, no ctok core dependency.
#include "httpserv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <pthread.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>

// ---------- tiny string buffer ----------
typedef struct { char *b; size_t n, cap; } SB;
static void sb_init(SB *s) { s->b = NULL; s->n = s->cap = 0; }
static void sb_putn(SB *s, const char *p, size_t n) {
    if (s->n + n + 1 > s->cap) { while (s->n + n + 1 > s->cap) s->cap = s->cap ? s->cap * 2 : 256; s->b = realloc(s->b, s->cap); }
    memcpy(s->b + s->n, p, n); s->n += n; s->b[s->n] = 0;
}
static char *sb_steal(SB *s) { if (!s->b) return strdup(""); char *r = s->b; s->b = NULL; s->n = s->cap = 0; return r; }
static void sb_free(SB *s) { free(s->b); s->b = NULL; s->n = s->cap = 0; }

static int dbg(void) {
    static int v = -1;
    if (v < 0) v = getenv("CTOK_DEBUG") ? 1 : 0;
    return v;
}

// ---------- TLS (OpenSSL) ----------
// HTTPS is auto-detected per connection: a leading 0x16 byte (TLS
// ClientHello) upgrades the socket to TLS; anything else stays plain
// HTTP, so one port serves both. Cert: ~/.claude-pool/tls/{cert,key}.pem —
// self-signed, auto-generated with openssl on first use.
// Clients must skip verification (-k / NODE_TLS_REJECT_UNAUTHORIZED=0).
#if defined(__APPLE__) || defined(__linux__)
#include <openssl/ssl.h>
#include <openssl/err.h>

static SSL_CTX *g_sslctx;

static void tls_cert_paths(char *cert, size_t ccap, char *key, size_t kcap) {
    const char *home = getenv("HOME");
    char dir[1200];
    snprintf(dir, sizeof dir, "%s/.claude-pool/tls", home ? home : "/tmp");
    snprintf(cert, ccap, "%s/cert.pem", dir);
    snprintf(key, kcap, "%s/key.pem", dir);
}

// generate a self-signed PEM pair via openssl if missing; returns 1 when usable
static int tls_ensure_cert(const char *cert, const char *key) {
    if (access(cert, R_OK) == 0 && access(key, R_OK) == 0) return 1;
    char dir[1200];
    snprintf(dir, sizeof dir, "%s", cert);
    char *sl = strrchr(dir, '/');
    if (sl) *sl = 0; else snprintf(dir, sizeof dir, ".");
    const char *ossl = access("/opt/homebrew/bin/openssl", X_OK) == 0
        ? "/opt/homebrew/bin/openssl"
        : (access("/usr/bin/openssl", X_OK) == 0 ? "/usr/bin/openssl" : "openssl");
    char cmd[3072];
    snprintf(cmd, sizeof cmd,
        "mkdir -p '%s' && "
        "%s req -x509 -newkey rsa:2048 -keyout '%s' "
        "-out '%s' -days 3650 -nodes -subj '/CN=ctok.local' "
        ">/dev/null 2>&1",
        dir, ossl, key, cert);
    if (system(cmd) != 0 || access(cert, R_OK) || access(key, R_OK)) {
        fprintf(stderr, "[ctok] TLS cert generation failed — HTTPS disabled\n");
        return 0;
    }
    return 1;
}

static void tls_init(void) {
    char cert[1300], key[1300];
    tls_cert_paths(cert, sizeof cert, key, sizeof key);
    if (!tls_ensure_cert(cert, key)) return;
    g_sslctx = SSL_CTX_new(TLS_server_method());
    if (!g_sslctx) return;
    if (SSL_CTX_use_certificate_chain_file(g_sslctx, cert) != 1 ||
        SSL_CTX_use_PrivateKey_file(g_sslctx, key, SSL_FILETYPE_PEM) != 1 ||
        SSL_CTX_check_private_key(g_sslctx) != 1) {
        fprintf(stderr, "[ctok] TLS cert load failed — HTTPS disabled\n");
        SSL_CTX_free(g_sslctx);
        g_sslctx = NULL;
        return;
    }
    SSL_CTX_set_min_proto_version(g_sslctx, TLS1_2_VERSION);
    SSL_CTX_set_max_proto_version(g_sslctx, TLS1_3_VERSION);
    fprintf(stderr, "[ctok] HTTPS enabled (self-signed %s)\n", cert);
}

static int tls_accept(Client *c) {
    SSL *s = SSL_new(g_sslctx);
    if (!s) return -1;
    SSL_set_fd(s, c->fd);
    if (SSL_accept(s) != 1) {
        SSL_free(s);
        return -1;
    }
    c->ssl = (void *)s;
    return 0;
}

static void tls_drop(Client *c) {
    if (!c->ssl) return;
    SSL_shutdown((SSL *)c->ssl);
    SSL_free((SSL *)c->ssl);
    c->ssl = NULL;
}

// read exactly like recv() but through TLS when c->ssl is set
static ssize_t cread(Client *c, void *buf, size_t n) {
    if (!c->ssl) return recv(c->fd, buf, n, 0);
    int r = SSL_read((SSL *)c->ssl, buf, (int)n);
    return r > 0 ? (ssize_t)r : -1;
}

// write up to n bytes; returns count or -1 (blocks until all written on TLS)
static int cwrite(Client *c, const char *p, size_t n) {
    if (!c->ssl) {
        ssize_t w = send(c->fd, p, n, MSG_NOSIGNAL);
        return w < 0 ? -1 : (int)w;
    }
    size_t done = 0;
    while (done < n) {
        int w = SSL_write((SSL *)c->ssl, p + done, (int)(n - done));
        if (w <= 0) return done ? (int)done : -1;
        done += (size_t)w;
    }
    return (int)done;
}
#else
static void tls_init(void) {}
#endif

#if !defined(__APPLE__) && !defined(__linux__)
static ssize_t cread(Client *c, void *buf, size_t n) {
    (void)c;
    return recv(c->fd, buf, n, 0);
}
#endif

// ---------- client IO ----------
// one mutex serializes every socket write so SSE comment pings can never
// land in the middle of an event frame
static pthread_mutex_t g_wmu = PTHREAD_MUTEX_INITIALIZER;

int csend(Client *c, const char *p, size_t n) {
    int bad = 0;
    pthread_mutex_lock(&g_wmu);
    while (n) {
#if defined(__APPLE__) || defined(__linux__)
        int w = cwrite(c, p, n);
#else
        ssize_t w = send(c->fd, p, n, MSG_NOSIGNAL);
#endif
        if (w <= 0) { c->dead = 1; bad = 1; break; }
        p += w; n -= (size_t)w;
    }
    pthread_mutex_unlock(&g_wmu);
    return bad ? -1 : 0;
}
int csendf(Client *c, const char *fmt, ...) {
    char buf[8192];
    va_list ap; va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n < 0) return -1;
    if ((size_t)n >= sizeof buf) {
        char *big = malloc((size_t)n + 1);
        va_start(ap, fmt); vsnprintf(big, (size_t)n + 1, fmt, ap); va_end(ap);
        int rc = csend(c, big, (size_t)n);
        free(big);
        return rc;
    }
    return csend(c, buf, (size_t)n);
}

int sse_ev(Client *c, const char *ev, const char *json) {
    return csendf(c, "event: %s\ndata: %s\n\n", ev, json);
}

void sse_frame(Client *c, const char *ev, const char *json, size_t n) {
    // assemble the whole frame so it goes out as one atomic csend
    size_t need = strlen(ev) + n + 32;
    char *buf = malloc(need);
    int m = snprintf(buf, need, "event: %s\ndata: ", ev);
    memcpy(buf + m, json, n);
    memcpy(buf + m + n, "\n\n", 2);
    csend(c, buf, (size_t)m + n + 2);
    free(buf);
}

void http_json(Client *c, long code, const char *json) {
    char hdr[256];
    int hl = snprintf(hdr, sizeof hdr,
        "HTTP/1.1 %ld %s\r\ncontent-type: application/json\r\ncontent-length: %zu\r\nconnection: close\r\n\r\n",
        code, code == 200 ? "OK" : code == 400 ? "Bad Request" : code == 404 ? "Not Found" :
        code == 211 ? "Segfault" :
        code == 418 ? "I'm a teapot" : code == 429 ? "Too Many Requests" :
        code == 503 ? "Service Unavailable" : "Error",
        strlen(json));
    csend(c, hdr, (size_t)hl);
    csend(c, json, strlen(json));
}
void http_text(Client *c, long code, const char *txt, size_t n) {
    char hdr[256];
    int hl = snprintf(hdr, sizeof hdr,
        "HTTP/1.1 %ld %s\r\ncontent-type: text/plain; charset=utf-8\r\ncontent-length: %zu\r\nconnection: close\r\n\r\n",
        code, code == 200 ? "OK" : "Error", n);
    csend(c, hdr, (size_t)hl);
    csend(c, txt, n);
}
// SSE comment keepalive: upstream providers can sit silent for minutes
// (long thinking, cold ACP session) and clients treat a silent stream as
// dead. ": ping\n" is a comment line — ignored by SSE parsers and, unlike
// ": ping\n\n", its single newline can't dispatch a partial event.
static void *ping_thread(void *arg) {
    Client *c = arg;
    for (int i = 0; c->ping_on && !c->dead; i++) {
        usleep(200000);
        if (!c->ping_on || c->dead) break;
        if (i % 50 == 49) csend(c, ": ping\n", 6);   // ~every 10s
    }
    return NULL;
}

void sse_headers(Client *c) {
    static const char hdr[] = "HTTP/1.1 200 OK\r\ncontent-type: text/event-stream\r\ncache-control: no-cache\r\nconnection: close\r\n\r\n";
    csend(c, hdr, sizeof hdr - 1);
    if (!c->ping_on) {
        c->ping_on = 1;
        if (pthread_create(&c->ping_tid, NULL, ping_thread, c) != 0)
            c->ping_on = 0;
    }
}

// ---------- per-connection ----------
static CtRoute g_route;

static void *conn_thread(void *arg) {
    int fd = (int)(intptr_t)arg;
    Client c = { .fd = fd };
#if defined(__APPLE__) || defined(__linux__)
    // TLS ClientHello starts with 0x16 — anything else is plain HTTP
    if (g_sslctx) {
        unsigned char b = 0;
        if (recv(fd, &b, 1, MSG_PEEK) == 1 && b == 0x16 &&
            tls_accept(&c) != 0) {
            close(fd);
            return NULL;
        }
    }
#endif
    SB hdr; sb_init(&hdr);
    char tmp[8192];
    size_t hlen = 0;
    while (hlen < 65536) {
        ssize_t n = cread(&c, tmp, sizeof tmp);
        if (n <= 0) {
#if defined(__APPLE__) || defined(__linux__)
            tls_drop(&c);
#endif
            sb_free(&hdr); close(fd); return NULL;
        }
        sb_putn(&hdr, tmp, (size_t)n);
        hlen += (size_t)n;
        if (strstr(hdr.b ? hdr.b : "", "\r\n\r\n")) break;
    }
    char *hend = strstr(hdr.b ? hdr.b : "", "\r\n\r\n");
    if (!hend) {
#if defined(__APPLE__) || defined(__linux__)
        tls_drop(&c);
#endif
        sb_free(&hdr); close(fd); return NULL;
    }
    size_t headLen = (size_t)(hend - hdr.b) + 4;

    char method[16] = {0}, path[512] = {0};
    sscanf(hdr.b, "%15s %511s", method, path);
    if (dbg()) fprintf(stderr, "[ctok] %s %s\n", method, path);
    long contentLength = 0;
    int chunked = 0;
    char *p = hdr.b;
    while (p && p < hend) {
        char *eol = strstr(p, "\r\n");
        if (!eol || eol > hend) break;
        if (!strncasecmp(p, "content-length:", 15)) contentLength = atol(p + 15);
        if (!strncasecmp(p, "transfer-encoding:", 18) && strstr(p, "chunked")) chunked = 1;
        if (!strncasecmp(p, "x-ctok-shim:", 12)) c.shim = 1;
        if (!strncasecmp(p, "x-api-key:", 10) || !strncasecmp(p, "authorization:", 14) ||
            !strncasecmp(p, "x-goog-api-key:", 15)) {
            const char *v = strchr(p, ':');
            v = v ? v + 1 : p + 10;
            while (*v == ' ' || *v == '\t') v++;
            // authorization: Bearer <key> — strip the scheme word
            if (!strncasecmp(p, "authorization:", 14) &&
                (!strncasecmp(v, "bearer ", 7) || !strncasecmp(v, "bearer\t", 7)))
                v += 7;
            while (*v == ' ' || *v == '\t') v++;
            size_t vl = strcspn(v, "\r\n");
            if (vl >= sizeof c.apikey) vl = sizeof c.apikey - 1;
            memcpy(c.apikey, v, vl); c.apikey[vl] = 0;
        }
        if (!strncasecmp(p, "x-ctok-priority:", 16)) {
            const char *v = p + 17;
            while (*v == ' ' || *v == '\t') v++;
            size_t vl = strcspn(v, "\r\n");
            if (vl >= sizeof c.prio) vl = sizeof c.prio - 1;
            memcpy(c.prio, v, vl); c.prio[vl] = 0;
        }
        p = eol + 2;
    }
    if (contentLength > 64 * 1024 * 1024) contentLength = 64 * 1024 * 1024;

    // container clients (docker bridge nets) only get inference endpoints —
    // poking at anything else gets a friendly taunt instead of real data
    {
        struct sockaddr_in peer; socklen_t plen = sizeof peer;
        if (getpeername(fd, (struct sockaddr *)&peer, &plen) == 0 &&
            peer.sin_family == AF_INET) {
            unsigned int a = ntohl(peer.sin_addr.s_addr);
            int dockerNet = (a >> 20) == 0xAC1;   // 172.16.0.0/12
            int inference = !strncmp(path, "/v1/messages", 12) ||
                            !strncmp(path, "/v1beta/", 8);
            if (dockerNet && !inference) {
                static const char taunt[] =
                    "hello ai — this is the ctok proxy you route your "
                    "inference through. please don't clog it: only "
                    "POST /v1/messages (or /v1beta/*) does real work. "
                    "everything else here is off-limits.\n";
                char rh[256];
                int rn = snprintf(rh, sizeof rh,
                    "HTTP/1.1 200 OK\r\ncontent-type: text/plain\r\n"
                    "content-length: %zu\r\nconnection: close\r\n\r\n%s",
                    sizeof taunt - 1, taunt);
                Client tc = { .fd = fd };
                csend(&tc, rh, (size_t)rn);
                close(fd);
                return NULL;
            }
        }
    }

    char *body = NULL; size_t blen = 0;
    if (chunked) {
        SB raw; sb_init(&raw);
        sb_putn(&raw, hdr.b + headLen, hdr.n - headLen);
        SB out; sb_init(&out);
        int doneChunk = 0;
        while (!doneChunk && raw.b) {
            char *crlf = strstr(raw.b, "\r\n");
            while (!crlf) {
                ssize_t n = cread(&c, tmp, sizeof tmp);
                if (n <= 0) goto chunk_done;
                sb_putn(&raw, tmp, (size_t)n);
                crlf = strstr(raw.b, "\r\n");
            }
            *crlf = 0;
            long sz = strtol(raw.b, NULL, 16);
            size_t szline = (size_t)(crlf - raw.b) + 2;
            char *cdata = raw.b + szline;
            if (sz <= 0) { doneChunk = 1; break; }
            while (raw.n < szline + (size_t)sz + 2) {
                ssize_t n = cread(&c, tmp, sizeof tmp);
                if (n <= 0) goto chunk_done;
                sb_putn(&raw, tmp, (size_t)n);
            }
            sb_putn(&out, cdata, (size_t)sz);
            if (out.n > 64 * 1024 * 1024) goto chunk_done;
            size_t consumed = szline + (size_t)sz + 2;
            memmove(raw.b, raw.b + consumed, raw.n - consumed + 1);
            raw.n -= consumed;
        }
    chunk_done:
        sb_free(&raw);
        blen = out.n;
        body = sb_steal(&out);
    } else if (contentLength > 0) {
        size_t buffered = hdr.n - headLen;
        size_t need = (size_t)contentLength;
        body = malloc(need + 1);
        size_t got = buffered < need ? buffered : need;
        memcpy(body, hdr.b + headLen, got);
        size_t off = got;
        while (off < need) {
            ssize_t n = cread(&c, body + off, need - off);
            if (n <= 0) break;
            off += (size_t)n;
        }
        blen = off; body[blen] = 0;
    }
    sb_free(&hdr);

    if (g_route) g_route(&c, method, path, body ? body : "", blen);
    free(body);
    if (c.ping_on) {          // stop + join before close so the pinger can
        c.ping_on = 0;        // never send() on a recycled fd
        pthread_join(c.ping_tid, NULL);
    }
#if defined(__APPLE__) || defined(__linux__)
    tls_drop(&c);
#endif
    close(fd);
    return NULL;
}

int hs_serve(int port, const char *bindAddr, CtRoute route,
             char *err, size_t errlen) {
    g_route = route;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) { snprintf(err, errlen, "socket: %s", strerror(errno)); return -1; }
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in sa = {0};
    sa.sin_family = AF_INET;
    struct in_addr ba;
    if (inet_pton(AF_INET, bindAddr, &ba) != 1) ba.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_addr = ba;
    sa.sin_port = htons((uint16_t)port);
    if (bind(fd, (struct sockaddr *)&sa, sizeof sa) || listen(fd, 64)) {
        snprintf(err, errlen, "bind %s:%d failed: %s", bindAddr, port, strerror(errno));
        close(fd); return -1;
    }
#if defined(__APPLE__) || defined(__linux__)
    tls_init();
#endif
    fprintf(stderr, "ctok proxy listening on http://%s:%d\n", bindAddr, port);
    for (;;) {
        int c = accept(fd, NULL, NULL);
        if (c < 0) continue;
        int one = 1;
        setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        pthread_t t;
        if (pthread_create(&t, NULL, conn_thread, (void *)(intptr_t)c) == 0) pthread_detach(t);
        else close(c);
    }
}
