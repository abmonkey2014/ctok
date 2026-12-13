// acct.c - generic per-account wrapper (provider-agnostic).
// One ClaudeAcct per pooled account regardless of upstream provider;
// provider dylibs implement the actual upstream protocol.
#include "claude.h"
#include "acct_int.h"
#include "pool.h"
#include "tok.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <stdint.h>
#include <sys/stat.h>

// deterministic UUID-shaped id from a seed string (per-account fingerprint)
static void seed_uuid(const char *seed, char out[40]) {
    uint64_t h1 = 1469598103934665603ULL, h2 = 0x9e3779b97f4a7c15ULL;
    for (const unsigned char *p = (const unsigned char *)seed; p && *p; p++) {
        h1 ^= *p; h1 *= 1099511628211ULL;
        h2 ^= (uint64_t)*p + 0x9e; h2 *= 1099511628211ULL; h2 ^= h2 >> 29;
    }
    snprintf(out, 40, "%08x-%04x-%04x-%04x-%04x%08x",
             (unsigned)(h1 >> 32), (unsigned)((h1 >> 16) & 0xffff),
             (unsigned)(((h1 & 0xffff) & 0x0fff) | 0x4000),
             (unsigned)(((h2 >> 48) & 0x3fff) | 0x8000),
             (unsigned)(h2 & 0xffff), (unsigned)((h2 >> 16) & 0xffffffff));
}

// ---------- accessors over the account JSON ----------
ClaudeAcct *acct_new(JVal *acctJson) {
    ClaudeAcct *a = calloc(1, sizeof *a);
    pthread_mutex_init(&a->mu, NULL);
    a->j = acctJson;
    const char *id = jstr(jget(acctJson, "id"));
    const char *em = jstr(jget(acctJson, "email"));
    const char *type = jstr(jget(acctJson, "type"));
    if (type && *type && strcmp(type, "claude") != 0) {
        return a;
    }
    char seed[600];
    snprintf(seed, sizeof seed, "%s|%s", em && *em ? em : "", id ? id : "");
    seed_uuid(seed, a->anonId);
    seed_uuid(seed + 7, a->deviceId);
    char *jp = pool_file("jars");
    ensure_dir(jp);
    mkdir(jp, 0755);
    char name[256];
    snprintf(name, sizeof name, "%s.jar", id ? id : "acct");
    a->jar = malloc(strlen(jp) + strlen(name) + 2);
    sprintf(a->jar, "%s/%s", jp, name);
    free(jp);
    // seed jar with the full exported cookie set if file missing/empty
    FILE *f = fopen(a->jar, "r");
    int exists = 0;
    if (f) { exists = fgetc(f) != EOF; fclose(f); }
    if (!exists) {
        f = fopen(a->jar, "w");
        if (f) {
            const JVal *cookies = jget(acctJson, "cookies");
            if (cookies && cookies->t == J_ARR) {
                for (size_t i = 0; i < cookies->len; i++) {
                    JVal *c = cookies->items[i];
                    const char *cn = jstr(jget(c, "name"));
                    const char *cv = jstr(jget(c, "value"));
                    const char *cd = jstr(jget(c, "domain"));
                    const char *cpa = jstr(jget(c, "path"));
                    int sec = jbool(jget(c, "secure"), 1);
                    if (!cn || !cv || !cd) continue;
                    // Netscape format: domain \t includeSub \t path \t secure \t expires \t name \t value
                    int sub = cd[0] == '.';
                    fprintf(f, "%s\t%d\t%s\t%d\t0\t%s\t%s\n",
                            cd, sub, (cpa && *cpa) ? cpa : "/", sec, cn, cv);
                }
            } else {
                const char *sk = acct_session_key(a);
                if (sk) fprintf(f, ".claude.ai\tTRUE\t/\tTRUE\t0\tsessionKey\t%s\n", sk);
            }
            fclose(f); chmod(a->jar, 0600);
        }
    }
    return a;
}
void acct_free(ClaudeAcct *a) { if (a) { pthread_mutex_destroy(&a->mu); free(a->jar); free(a); } }
void acct_lock(ClaudeAcct *a) { pthread_mutex_lock(&a->mu); }
void acct_unlock(ClaudeAcct *a) { pthread_mutex_unlock(&a->mu); }
JVal *acct_json(ClaudeAcct *a) { return a->j; }
const char *acct_email(ClaudeAcct *a) { const char *s = jstr(jget(a->j, "email")); return s ? s : ""; }
const char *acct_name(ClaudeAcct *a) { const char *s = jstr(jget(a->j, "name")); return s ? s : acct_email(a); }
const char *acct_id(ClaudeAcct *a) { const char *s = jstr(jget(a->j, "id")); return s ? s : ""; }
const char *acct_session_key(ClaudeAcct *a) { const char *s = jstr(jget(a->j, "sessionKey")); return s ? s : ""; }
long acct_cd(ClaudeAcct *a) { return jnum(jget(a->j, "cd"), 0); }
void acct_set_cd(ClaudeAcct *a, long ms) { pthread_mutex_lock(&a->mu); jobj_set(a->j, "cd", jnum_new((double)ms)); pthread_mutex_unlock(&a->mu); }
const char *acct_status(ClaudeAcct *a) { const char *s = jstr(jget(a->j, "status")); return s ? s : ""; }
void acct_set_status(ClaudeAcct *a, const char *s) { pthread_mutex_lock(&a->mu); jobj_set(a->j, "status", jstr_new(s)); pthread_mutex_unlock(&a->mu); }

long est_tokens(const char *s) { return s ? (long)(strlen(s) + 3) / 4 : 0; }
