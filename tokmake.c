// tokmake — build CTK1 .tok files for `ctok import`.
//
//   tokmake seal <pass> <out.tok>                      JSON payload on stdin -> .tok
//   tokmake aimode <pass> <out.tok> <jar> [email] [name]
//       build an aimode account payload from a Netscape cookie jar
//       (e.g. ~/.claude-pool/jars/aimode-XXXX-aim.jar) and seal it.
//
// Build (macOS):
//   clang -O2 -std=gnu11 -D_DARWIN_C_SOURCE -I. -o tokmake tokmake.c json.c tok.c \
//       -framework CoreFoundation -framework Security -lcrypto 2>/dev/null || \
//   clang -O2 -std=gnu11 -D_DARWIN_C_SOURCE -I. -o tokmake tokmake.c json.c tok.c

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <CommonCrypto/CommonCrypto.h>

#include "json.h"
#include "tok.h"

static char *slurp_stdin(size_t *n) {
    size_t cap = 1 << 20, len = 0;
    char *b = malloc(cap);
    size_t r;
    while ((r = fread(b + len, 1, cap - len, stdin)) > 0) {
        len += r;
        if (len == cap) { cap *= 2; b = realloc(b, cap); }
    }
    b[len] = 0; *n = len;
    return b;
}

static int do_seal(const char *pass, const char *out, const char *json, size_t n) {
    JVal *payload = jparse(json, n);
    if (!payload) { fprintf(stderr, "payload parse failed: %s\n", jerr()); return 1; }
    unsigned char salt[16], dk[64];
    arc4random_buf(salt, sizeof salt);
    tok_derive(pass, salt, 16, dk);
    char err[512];
    if (tok_write_dk(out, salt, dk, payload, err, sizeof err)) {
        fprintf(stderr, "write failed: %s\n", err); return 1;
    }
    jfree(payload);
    memset(dk, 0, sizeof dk);
    return 0;
}

static int do_aimode(const char *pass, const char *out, const char *jarpath,
                     const char *email, const char *name) {
    FILE *fp = fopen(jarpath, "r");
    if (!fp) { perror(jarpath); return 1; }
    JVal *cookies = jarr_new();
    char line[8192];
    int nck = 0;
    while (fgets(line, sizeof line, fp)) {
        char *dom = line;
        if (!strncmp(dom, "#HttpOnly_", 10)) dom += 10;
        else if (dom[0] == '#' || dom[0] == '\n' || dom[0] == '\r' || dom[0] == 0) continue;
        // tabs: domain flag path secure expiry name value
        char *fields[7]; int nf = 0;
        char *p = dom;
        while (nf < 7) {
            fields[nf++] = p;
            char *t = strchr(p, '\t');
            if (!t) break;
            *t = 0; p = t + 1;
        }
        if (nf < 7) continue;
        char *value = fields[6];
        char *nl = strpbrk(value, "\r\n"); if (nl) *nl = 0;
        if (!*fields[5] || !*value) continue;
        char dombuf[256];
        if (fields[0][0] != '.') {
            snprintf(dombuf, sizeof dombuf, ".%s", fields[0]);
            fields[0] = dombuf;
        }
        JVal *c = jobj_new();
        jobj_set(c, "name", jstr_new(fields[5]));
        jobj_set(c, "value", jstr_new(value));
        jobj_set(c, "domain", jstr_new(fields[0]));
        jobj_set(c, "path", jstr_new(*fields[2] ? fields[2] : "/"));
        jobj_set(c, "secure", jbool_new(!strcmp(fields[3], "TRUE")));
        jarr_push(cookies, c);
        nck++;
    }
    fclose(fp);
    if (!nck) { fprintf(stderr, "no cookies parsed from %s\n", jarpath); jfree(cookies); return 1; }

    // account id from jar basename: aimode-XXXX-aim.jar -> aimode-XXXX
    const char *base = strrchr(jarpath, '/');
    base = base ? base + 1 : jarpath;
    char id[256]; snprintf(id, sizeof id, "%s", base);
    char *dot = strstr(id, ".jar"); if (dot) *dot = 0;
    char *dash = strstr(id, "-aim"); if (dash) *dash = 0;

    JVal *acct = jobj_new();
    jobj_set(acct, "id", jstr_new(id));
    jobj_set(acct, "type", jstr_new("aimode"));
    jobj_set(acct, "email", jstr_new(email && *email ? email : "aimode@local"));
    jobj_set(acct, "name", jstr_new(name && *name ? name : "aimode"));

    JVal *sess = jobj_new();
    JVal *sc = jarr_new();
    for (size_t i = 0; i < cookies->len; i++) {
        JVal *c = cookies->items[i];
        JVal *co = jobj_new();
        jobj_set(co, "name", jstr_new(jstr(jget(c, "name"))));
        jobj_set(co, "value", jstr_new(jstr(jget(c, "value"))));
        jobj_set(co, "domain", jstr_new(jstr(jget(c, "domain"))));
        jobj_set(co, "path", jstr_new(jstr(jget(c, "path"))));
        jobj_set(co, "secure", jbool_new(jbool(jget(c, "secure"), 1)));
        jarr_push(sc, co);
    }
    jobj_set(sess, "cookies", sc);

    JVal *payload = jobj_new();
    jobj_set(payload, "v", jnum_new(1));
    JVal *accs = jarr_new(); jarr_push(accs, acct);
    jobj_set(payload, "accounts", accs);
    JVal *sessions = jobj_new();
    jobj_set(sessions, id, sess);
    jobj_set(payload, "sessions", sessions);

    char *json = jdump(payload);
    int rc = do_seal(pass, out, json, strlen(json));
    free(json); jfree(payload); jfree(cookies);
    if (!rc) fprintf(stderr, "wrote %s (%d cookies, account %s)\n", out, nck, id);
    return rc;
}

int main(int argc, char **argv) {
    if (argc == 4 && !strcmp(argv[1], "seal")) {
        size_t n; char *j = slurp_stdin(&n);
        int rc = do_seal(argv[2], argv[3], j, n);
        free(j); return rc;
    }
    if (!strcmp(argv[1], "aimode") && argc >= 5) {
        // tokmake aimode <pass> <out.tok> <jar> [email] [name]
        return do_aimode(argv[2], argv[3], argv[4], argc > 5 ? argv[5] : NULL, argc > 6 ? argv[6] : NULL);
    }
    fprintf(stderr,
        "usage:\n"
        "  tokmake seal   <pass> <out.tok>              (JSON payload on stdin)\n"
        "  tokmake aimode <pass> <out.tok> <jar> [email] [name]\n");
    return 2;
}
