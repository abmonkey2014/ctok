// Generic OpenAI-compatible providers (api.kilo.ai, groq, openrouter, ...).
// Accounts are type:"openai" with providerId/baseUrl/apiKey/accountId fields.
#ifndef OPENAI_H
#define OPENAI_H
#include "claude.h"
#include "json.h"
#include <stddef.h>

typedef struct {
    const char *id;
    const char *baseUrl;
    const char *authEnv;       // NULL when no key is needed
    const char *defaultModel;  // NULL = discover via /models
    int tools;
    int priority;
} OpenProvider;

int openai_provider_count(void);
const OpenProvider *openai_provider_at(int i);
const OpenProvider *openai_provider(const char *id);

// Expand ${CF_ACCOUNT_ID} etc. from the account JSON or the environment.
char *openai_base_url(const JVal *acctJson);

int openai_refresh_models(JVal *acctJson, char *err, size_t errlen);
char *openai_pick_model(const JVal *acctJson, const char *clientModel);
int openai_complete(const JVal *acctJson, const char *model, const char *promptText,
                    JVal *opts, ClaudeCB *cb, char *err, size_t errlen,
                    long *http_status, long *retryAfterMs, int *invalid_key);

#endif
