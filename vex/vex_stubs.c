// vex_stubs — provider stubs for the offline VEX build.
// Every upstream translator (curl/OpenSSL based) is compiled out. Calls
// fail cleanly with "no network access on VEX IQ brain" so the rest of
// the engine keeps its normal flow (accounts stay listed, routes resolve,
// model refresh/add commands surface the network error).
#include "gemini.h"
#include "acp.h"
#include "oauth.h"
#include "chatgpt.h"
#include "openai.h"
#include "aimode.h"
#include "prov.h"
#include "vex_platform.h"
#include <stdio.h>

#define VEX_NO_NET "no network access on VEX IQ brain"

static int no_net(char *err, size_t errlen) {
    if (err && errlen) snprintf(err, errlen, "%s", VEX_NO_NET);
    return -1;
}

int ctok_vex_net_available(void) { return 0; }
int ctok_prov_available(const char *type) { (void)type; return 0; }

int gemini_refresh_models(JVal *acctJson, int *invalid_key, char *err, size_t errlen) {
    (void)acctJson;
    if (invalid_key) *invalid_key = 0;
    return no_net(err, errlen);
}

int acp_refresh_models(JVal *acctJson, char *err, size_t errlen) {
    (void)acctJson;
    return no_net(err, errlen);
}

int oauth_refresh_models(JVal *acctJson, char *err, size_t errlen) {
    (void)acctJson;
    return no_net(err, errlen);
}

int chatgpt_refresh_models(JVal *acctJson, char *err, size_t errlen) {
    (void)acctJson;
    return no_net(err, errlen);
}

int aimode_refresh_models(JVal *acctJson, char *err, size_t errlen) {
    (void)acctJson;
    return no_net(err, errlen);
}

int openai_refresh_models(JVal *acctJson, char *err, size_t errlen) {
    (void)acctJson;
    return no_net(err, errlen);
}

// Placeholder provider entry: lets pool_upsert_openai run its normal path
// until openai_refresh_models fails with the no-network error above.
static const OpenProvider g_offline_provider = { "", "", NULL, NULL, 0, 0 };

const OpenProvider *openai_provider(const char *id) {
    (void)id;
    return &g_offline_provider;
}
int openai_provider_count(void) { return 0; }
const OpenProvider *openai_provider_at(int i) { (void)i; return NULL; }

void gemini_key_meta(const char *apiKey, char *idOut, size_t idCap,
                     char *labelOut, size_t lblCap) {
    unsigned long long h = 1469598103934665603ULL;
    for (const unsigned char *s = (const unsigned char *)(apiKey ? apiKey : ""); *s; s++) {
        h ^= *s; h *= 1099511628211ULL;
    }
    if (idOut && idCap)
        snprintf(idOut, idCap, "gemini-%08llx", (unsigned long long)(h & 0xffffffffULL));
    if (labelOut && lblCap)
        snprintf(labelOut, lblCap, "gemini:offline");
}
