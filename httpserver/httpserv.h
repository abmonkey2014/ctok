// httpserv — minimal HTTP/1.1 server core for ctok.
// Raw sockets, one thread per connection, connection: close.
// Transport only: request parse, body decode (content-length + chunked),
// client IO helpers, and a single route callback. All route logic lives
// in proxy.c so this dylib rarely needs rebuilding.
#ifndef HTTPSERV_H
#define HTTPSERV_H

#include <stddef.h>
#include <pthread.h>

typedef struct {
    int fd; int dead; char prio[64]; int shim;
    char apikey[160];        // presented API key (authorization / x-api-key)
    int unauthed;            // route marked this request as keyless
    volatile int ping_on;   // SSE keepalive thread active
    pthread_t ping_tid;
    void *ssl;              // TLS connection (SecureTransport), NULL = plain
} Client;

int csend(Client *c, const char *p, size_t n);
int csendf(Client *c, const char *fmt, ...);
int sse_ev(Client *c, const char *ev, const char *json);
void sse_frame(Client *c, const char *ev, const char *json, size_t n);
void http_json(Client *c, long code, const char *json);
void http_text(Client *c, long code, const char *txt, size_t n);
void sse_headers(Client *c);

typedef void (*CtRoute)(Client *c, const char *method, const char *path,
                        const char *body, size_t blen);

// bind+listen+accept loop; calls route() per request on a detached thread.
// returns -1 with err set on bind failure; never returns on success.
int hs_serve(int port, const char *bindAddr, CtRoute route,
             char *err, size_t errlen);

#endif
