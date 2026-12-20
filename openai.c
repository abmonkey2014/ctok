// Generic OpenAI-compatible provider: /models discovery and streamed
// /chat/completions, translated into the shared ClaudeCB event pipeline.
#include "openai.h"
#include "json.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <curl-impersonate/curl/curl.h>

static long now_ms(void) {
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000;
}

// ---------- provider catalog ----------
static const OpenProvider kProviders[] = {
    { "kilo_gateway",        "https://api.kilo.ai/api/gateway",                     NULL, "kilo-auto/free", 1, 1 },
    { "groq",                "https://api.groq.com/openai/v1",                      "GROQ_API_KEY", NULL, 1, 2 },
    { "google_ai_studio",    "https://generativelanguage.googleapis.com/v1beta/openai/", "GEMINI_API_KEY", NULL, 1, 3 },
    { "requesty_free",       "https://router.requesty.ai/v1",                       "REQUESTY_API_KEY", NULL, 1, 4 },
    { "nvidia_nim",          "https://integrate.api.nvidia.com/v1",                 "NVIDIA_API_KEY", NULL, 1, 5 },
    { "openrouter_free",     "https://openrouter.ai/api/v1",                        "OPENROUTER_API_KEY", "openrouter/free", 1, 6 },
    { "sambanova",           "https://api.sambanova.ai/v1",                         "SAMBANOVA_API_KEY", NULL, 1, 7 },
    { "zhipu_zai",           "https://open.bigmodel.cn/api/paas/v4",                "ZHIPU_API_KEY", NULL, 1, 8 },
    { "siliconflow",         "https://api.siliconflow.cn/v1",                       "SILICONFLOW_API_KEY", NULL, 1, 9 },
    { "modelscope",          "https://api-inference.modelscope.cn/v1",              "MODELSCOPE_API_KEY", NULL, 1, 10 },
    { "mistral_experiment",  "https://api.mistral.ai/v1",                           "MISTRAL_API_KEY", NULL, 1, 11 },
    { "cloudflare_workers_ai","https://api.cloudflare.com/client/v4/accounts/${CF_ACCOUNT_ID}/ai/v1", "CLOUDFLARE_API_TOKEN", NULL, 1, 12 },
    { "ovhcloud_ai",         "https://oai.endpoints.kepler.ai.cloud.ovh.net/v1",    "OVH_AI_TOKEN", NULL, 0, 13 },
    { "gonka_broker",        "https://proxy.gonkabroker.com/v1",                   "GONKA_API_KEY", NULL, 1, 14 },
    { "inpherio",            "https://inpherio.co.uk/v1",                          "INPHERIO_API_KEY", NULL, 1, 15 },
    { "axforge",             "https://api.axforge.ai/v1",                           "AXFORGE_API_KEY", NULL, 1, 16 },
    { "cohere_trial",        "https://api.cohere.ai/compatibility/v1",              "COHERE_API_KEY", NULL, 1, 17 },
    { "chutes_ai",           "https://llm.chutes.ai/v1",                           "CHUTES_API_KEY", NULL, 1, 18 },
    { "glhf_chat",           "https://glhf.chat/api/openai/v1",                    "GLHF_API_KEY", NULL, 1, 19 },
    { "llm7_anon",           "https://api.llm7.io/v1",                             NULL, NULL, 1, 20 },
    { "pollinations_anon",   "https://text.pollinations.ai/openai",                NULL, NULL, 0, 21 },
    { "ai_horde",            "https://aihorde.net/api/v2/openai",                  "AI_HORDE_KEY", NULL, 0, 90 },
    { "ollama_local",        "http://localhost:11434/v1",                          NULL, NULL, 1, 99 },
    { "freebuff",            "http://127.0.0.1:8319/v1",                            NULL, "freebuff-solar-pro", 1, 100 },
};

int openai_provider_count(void) { return (int)(sizeof kProviders / sizeof kProviders[0]); }
const OpenProvider *openai_provider_at(int i) {
    return (i >= 0 && i < openai_provider_count()) ? &kProviders[i] : NULL;
}
const OpenProvider *openai_provider(const char *id) {
    if (!id) return NULL;
    for (int i = 0; i < openai_provider_count(); i++)
        if (!strcmp(kProviders[i].id, id)) return &kProviders[i];
    return NULL;
}

char *openai_base_url(const JVal *acctJson) {
    const char *pid = acctJson ? jstr(jget(acctJson, "providerId")) : NULL;
    const OpenProvider *p = openai_provider(pid);
    const char *src = (acctJson && jstr(jget(acctJson, "baseUrl"))) ? jstr(jget(acctJson, "baseUrl"))
                      : (p ? p->baseUrl : NULL);
    if (!src) return NULL;
    const char *acc = acctJson ? jstr(jget(acctJson, "accountId")) : NULL;
    if (!acc || !*acc) acc = getenv("CF_ACCOUNT_ID");
    if (!src || !strstr(src, "${CF_ACCOUNT_ID}")) return strdup(src);
    const char *val = acc && *acc ? acc : "ACCOUNT_ID";
    size_t vl = strlen(val), nm = 0;
    for (const char *p = src; (p = strstr(p, "${CF_ACCOUNT_ID}")); p += strlen("${CF_ACCOUNT_ID}")) nm++;
    size_t cap = strlen(src) + 1 + nm * vl;
    char *out = malloc(cap);
    if (!out) return NULL;
    char *dst = out;
    const char *cur = src;
    const char *mark = strstr(cur, "${CF_ACCOUNT_ID}");
    while (mark) {
        size_t l = (size_t)(mark - cur);
        memcpy(dst, cur, l); dst += l;
        memcpy(dst, val, vl); dst += vl;
        cur = mark + strlen("${CF_ACCOUNT_ID}");
        mark = strstr(cur, "${CF_ACCOUNT_ID}");
    }
    strcpy(dst, cur);
    return out;
}

// ---------- small string buffer ----------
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
static void sb_free(SB *s) { free(s->b); s->b = NULL; s->n = s->cap = 0; }

// ---------- HTTP ----------
typedef struct {
    SB body;
    SB pend;
    int sse;
    int aborted;
    long status;
    long retryMs;
    ClaudeCB *cb;
    int sawData;
} Ctx;

static int emit_text(ClaudeCB *cb, const char *txt) {
    if (!cb || !cb->on_event || !txt || !*txt) return 0;
    JVal *ev = jobj_new();
    jobj_set(ev, "type", jstr_new("content_block_delta"));
    JVal *d = jobj_new();
    jobj_set(d, "type", jstr_new("text_delta"));
    jobj_set(d, "text", jstr_new(txt));
    jobj_set(ev, "delta", d);
    int ab = cb->on_event(cb->ctx, ev);
    jfree(ev);
    return ab;
}

static void handle_data(Ctx *r, const char *p, size_t n) {
    if (!n || (n == 6 && !memcmp(p, "[DONE]", 6))) return;
    JVal *ev = jparse(p, n);
    if (!ev) return;
    r->sawData = 1;
    const JVal *ch = jget(ev, "choices");
    if (ch && ch->t == J_ARR && ch->len) {
        const JVal *dv = jget(ch->items[0], "delta");
        if (!dv) dv = jget(ch->items[0], "message");
        const char *txt = jstr(jget(dv, "content"));
        if (!txt) txt = jstr(jget(dv, "reasoning_content"));
        if (txt && *txt && r->cb) {
            if (emit_text(r->cb, txt)) r->aborted = 1;
        }
    }
    jfree(ev);
}

static size_t wr(void *ptr, size_t size, size_t nmemb, void *ud) {
    Ctx *r = ud;
    if (r->aborted) return 0;
    size_t n = size * nmemb;
    if (!r->sse) { sb_putn(&r->body, (const char *)ptr, n); return n; }
    if (r->body.n < 262144) {
        size_t take = n;
        if (r->body.n + take > 262144) take = 262144 - r->body.n;
        sb_putn(&r->body, (const char *)ptr, take);
    }
    sb_putn(&r->pend, (const char *)ptr, n);
    char *start = r->pend.b;
    char *nl;
    while (start && (nl = memchr(start, '\n', r->pend.n - (size_t)(start - r->pend.b)))) {
        size_t ll = (size_t)(nl - start);
        if (ll > 5 && !memcmp(start, "data:", 5)) {
            const char *p = start + 5;
            size_t dl = ll - 5;
            while (dl && (*p == ' ' || *p == '\r')) { p++; dl--; }
            while (dl && (p[dl - 1] == ' ' || p[dl - 1] == '\r')) dl--;
            handle_data(r, p, dl);
        }
        start = nl + 1;
    }
    if (start && r->pend.b) {
        size_t rem = r->pend.n - (size_t)(start - r->pend.b);
        memmove(r->pend.b, start, rem);
        r->pend.n = rem; r->pend.b[rem] = 0;
    }
    return n;
}

static size_t hdrfn(void *ptr, size_t size, size_t nmemb, void *ud) {
    Ctx *r = ud;
    size_t n = size * nmemb;
    if (!r->status && n > 12 && !memcmp(ptr, "HTTP/", 5)) r->status = atol((const char *)ptr + 9);
    if (n > 13 && !strncasecmp((const char *)ptr, "retry-after:", 12)) {
        long sec = atol((const char *)ptr + 12);
        if (sec > 0) r->retryMs = sec * 1000;
    }
    return n;
}

static const char *acct_key(const JVal *aj) {
    const char *k = aj ? jstr(jget(aj, "apiKey")) : NULL;
    if (k && *k) return k;
    const char *pid = aj ? jstr(jget(aj, "providerId")) : NULL;
    const OpenProvider *p = openai_provider(pid);
    return (p && p->authEnv) ? getenv(p->authEnv) : NULL;
}

// returns http status, -1 transport error, -3 client abort
static long oc_call(const JVal *aj, const char *method, const char *url,
                    const char *body, size_t bodylen, int sse, ClaudeCB *cb,
                    char **outBody, size_t *outLen, long *retryMs, int *sawData,
                    char *err, size_t errlen) {
    CURL *h = curl_easy_init();
    if (!h) { snprintf(err, errlen, "curl init failed"); return -1; }
    curl_easy_setopt(h, CURLOPT_URL, url);
    curl_easy_setopt(h, CURLOPT_CUSTOMREQUEST, method);
    curl_easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(h, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(h, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(h, CURLOPT_CONNECTTIMEOUT, 30L);
    curl_easy_setopt(h, CURLOPT_TIMEOUT, sse ? 300L : 60L);
    if (getenv("CTOK_FAST")) {
        curl_easy_setopt(h, CURLOPT_LOW_SPEED_LIMIT, 200L);
        curl_easy_setopt(h, CURLOPT_LOW_SPEED_TIME, 30L);
    }
    const char *key = acct_key(aj);
    struct curl_slist *hd = NULL;
    if (key && *key) {
        char ab[2400];
        snprintf(ab, sizeof ab, "authorization: Bearer %s", key);
        hd = curl_slist_append(hd, ab);
    }
    hd = curl_slist_append(hd, "content-type: application/json");
    hd = curl_slist_append(hd, sse ? "accept: text/event-stream" : "accept: application/json");
    curl_easy_setopt(h, CURLOPT_HTTPHEADER, hd);
    Ctx r; memset(&r, 0, sizeof r);
    r.sse = sse; r.cb = cb;
    sb_init(&r.body); sb_init(&r.pend);
    curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, wr);
    curl_easy_setopt(h, CURLOPT_WRITEDATA, &r);
    curl_easy_setopt(h, CURLOPT_HEADERFUNCTION, hdrfn);
    curl_easy_setopt(h, CURLOPT_HEADERDATA, &r);
    if (body) {
        curl_easy_setopt(h, CURLOPT_POSTFIELDSIZE, (long)bodylen);
        curl_easy_setopt(h, CURLOPT_POSTFIELDS, body);
    }
    CURLcode cc = curl_easy_perform(h);
    long realcode = 0;
    curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &realcode);
    if (realcode) r.status = realcode;
    curl_slist_free_all(hd);
    curl_easy_cleanup(h);
    if (retryMs) *retryMs = r.retryMs;
    if (sawData) *sawData = r.sawData;
    if (r.aborted) { sb_free(&r.body); sb_free(&r.pend); return -3; }
    if (cc != CURLE_OK) {
        snprintf(err, errlen, "request failed: %s", curl_easy_strerror(cc));
        sb_free(&r.body); sb_free(&r.pend); return -1;
    }
    long st = r.status;
    const char *ebody = r.body.b ? r.body.b : "";
    size_t elen = r.body.n;
    if (st >= 400 && elen) {
        JVal *ej = jparse(ebody, elen);
        const char *m = ej ? jstr(jget(ej, "error")) : NULL;
        if (!m && ej) {
            const JVal *eo = jget(ej, "error");
            m = jstr(jget(eo, "message"));
        }
        if (m) snprintf(err, errlen, "upstream HTTP %ld: %.240s", st, m);
        else snprintf(err, errlen, "upstream HTTP %ld", st);
        if (ej) jfree(ej);
    }
    if (outBody) {
        *outBody = r.body.b ? r.body.b : strdup("");
        if (outLen) *outLen = r.body.n;
        r.body.b = NULL; r.body.n = r.body.cap = 0;
    }
    sb_free(&r.body); sb_free(&r.pend);
    return st;
}

// ---------- model discovery ----------
int openai_refresh_models(JVal *acctJson, char *err, size_t errlen) {
    char *base = openai_base_url(acctJson);
    if (!base) { snprintf(err, errlen, "missing baseUrl"); return -1; }
    char url[1200];
    snprintf(url, sizeof url, "%s/models", base);
    free(base);
    char *body = NULL; size_t blen = 0; long retry = 0;
    long st = oc_call(acctJson, "GET", url, NULL, 0, 0, NULL, &body, &blen, &retry, NULL, err, errlen);
    JVal *out = jarr_new();
    if (st == 200 && body) {
        JVal *j = jparse(body, blen);
        const JVal *data = j ? jget(j, "data") : NULL;
        if (data && data->t == J_ARR) {
            for (size_t i = 0; i < data->len; i++) {
                const char *id = jstr(jget(data->items[i], "id"));
                if (!id || !*id) continue;
                JVal *mo = jobj_new();
                jobj_set(mo, "id", jstr_new(id));
                jobj_set(mo, "name", jstr_new(id));
                jobj_set(mo, "thinking", jbool_new(0));
                jarr_push(out, mo);
            }
        }
        if (j) jfree(j);
    }
    free(body);
    // Providers without /models still get a usable default entry.
    if (!out->len) {
        const char *def = jstr(jget(acctJson, "defaultModel"));
        const OpenProvider *p = openai_provider(jstr(jget(acctJson, "providerId")));
        if (!def || !*def) def = p && p->defaultModel ? p->defaultModel : "auto";
        JVal *mo = jobj_new();
        jobj_set(mo, "id", jstr_new(def));
        jobj_set(mo, "name", jstr_new(def));
        jobj_set(mo, "thinking", jbool_new(0));
        jarr_push(out, mo);
    }
    jobj_set(acctJson, "models", out);
    jobj_set(acctJson, "modelsAt", jnum_new((double)now_ms()));
    jobj_set(acctJson, "status", jstr_new("active"));
    return 0;
}

char *openai_pick_model(const JVal *acctJson, const char *clientModel) {
    char base[256] = {0};
    const char *m = clientModel && *clientModel ? clientModel : "auto";
    const char *pid = acctJson ? jstr(jget(acctJson, "providerId")) : NULL;
    if (pid) {
        char pre[280];
        snprintf(pre, sizeof pre, "%s:", pid);
        size_t pl = strlen(pre);
        if (!strncmp(m, pre, pl)) m += pl;
    }
    snprintf(base, sizeof base, "%s", m);
    if (!strcmp(base, "auto") || !strcmp(base, "pool") || !strcmp(base, "free") || !*base) {
        const char *def = acctJson ? jstr(jget(acctJson, "defaultModel")) : NULL;
        const OpenProvider *p = openai_provider(pid);
        if (!def || !*def) def = p && p->defaultModel ? p->defaultModel : NULL;
        if (def && *def) return strdup(def);
    }
    const JVal *models = acctJson ? jget(acctJson, "models") : NULL;
    if (models && models->t == J_ARR) {
        for (size_t i = 0; i < models->len; i++) {
            const char *id = jstr(jget(models->items[i], "id"));
            if (id && !strcmp(id, base)) return strdup(id);
        }
        for (size_t i = 0; i < models->len; i++) {
            const char *id = jstr(jget(models->items[i], "id"));
            if (id && !strncmp(id, base, strlen(base))) return strdup(id);
        }
    }
    return strdup(base);
}

// ---------- completion ----------
int openai_complete(const JVal *acctJson, const char *model, const char *promptText,
                    JVal *opts, ClaudeCB *cb, char *err, size_t errlen,
                    long *http_status, long *retryAfterMs, int *invalid_key) {
    if (invalid_key) *invalid_key = 0;
    if (retryAfterMs) *retryAfterMs = 0;
    char *base = openai_base_url(acctJson);
    if (!base) { snprintf(err, errlen, "missing baseUrl"); return -1; }
    char url[1200];
    snprintf(url, sizeof url, "%s/chat/completions", base);
    free(base);

    JVal *body = jobj_new();
    jobj_set(body, "model", jstr_new(model && *model ? model : "auto"));
    long maxTok = 2048;
    if (opts) {
        const JVal *mt = jget(opts, "max_tokens");
        if (mt && mt->t == J_NUM && mt->num > 0) maxTok = (long)mt->num;
        const JVal *tv = jget(opts, "temperature");
        if (tv) { char *s = jdump(tv); JVal *cp = s ? jparse(s, strlen(s)) : NULL; free(s); if (cp) jobj_set(body, "temperature", cp); }
    }
    jobj_set(body, "max_tokens", jnum_new((double)maxTok));
    jobj_set(body, "stream", jbool_new(1));
    JVal *msgs = jarr_new();
    JVal *m = jobj_new();
    jobj_set(m, "role", jstr_new("user"));
    jobj_set(m, "content", jstr_new(promptText ? promptText : ""));
    jarr_push(msgs, m);
    jobj_set(body, "messages", msgs);
    char *js = jdump(body);
    jfree(body);

    long retry = 0;
    int saw = 0;
    char *raw = NULL; size_t rawlen = 0;
    long st = oc_call(acctJson, "POST", url, js, strlen(js), 1, cb, &raw, &rawlen,
                      &retry, &saw, err, errlen);
    free(js);
    if (retryAfterMs) *retryAfterMs = retry;
    if (http_status) *http_status = st;
    if (st == -3) { free(raw); return -3; }
    if (st == -1) { free(raw); return -1; }
    if (st == 401 || st == 403) {
        free(raw);
        if (invalid_key) *invalid_key = 1;
        snprintf(err, errlen, "provider rejected API key (HTTP %ld)", st);
        return -1;
    }
    if (st == 429) { free(raw); snprintf(err, errlen, "rate limited"); return -2; }
    if (st != 200) {
        char d[420]; snprintf(d, sizeof d, "%s", err[0] ? err : "");
        snprintf(err, errlen, "completion HTTP %ld%s%s", st, d[0] ? ": " : "", d);
        free(raw); return -1;
    }
    // Providers that ignore stream=true and return a single JSON object.
    if (!saw && raw && rawlen) {
        JVal *j = jparse(raw, rawlen);
        const JVal *ch = j ? jget(j, "choices") : NULL;
        if (ch && ch->t == J_ARR && ch->len) {
            const JVal *msg = jget(ch->items[0], "message");
            const char *txt = msg ? jstr(jget(msg, "content")) : NULL;
            if (!txt) txt = jstr(jget(ch->items[0], "text"));
            if (txt && *txt) emit_text(cb, txt);
        }
        if (j) jfree(j);
    }
    free(raw);
    return 0;
}
