// Claude consumer OAuth token upstream: api.anthropic.com/v1/messages.
// Last-resort provider used when every pooled web-session account is gone.
#ifndef OAUTH_H
#define OAUTH_H
#include "claude.h"
#include "json.h"
#include <stddef.h>

// Fetch /v1/models with the account's OAuth token; store in acctJson["models"].
int oauth_refresh_models(JVal *acctJson, char *err, size_t errlen);

// Map a client-facing model string to a valid API model id (malloc'd).
// Non-claude requests fall back to claude-sonnet-4-5.
char *oauth_pick_model(const char *clientModel);

// Run one streaming completion. Same contract as acct_complete:
// emits Anthropic-format SSE events into cb (upstream already speaks that
// dialect, so events pass straight through).
// Returns 0 ok, -2 on 429, -3 on abort, -1 on error; *invalid_key=1 on 401/403.
int oauth_complete(JVal *acctJson, const char *model, const char *promptText,
                   JVal *opts, ClaudeCB *cb, char *err, size_t errlen,
                   long *http_status, long *retryAfterMs, int *invalid_key);

#endif
