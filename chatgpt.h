// ChatGPT web-session upstream (chatgpt.com/backend-api) — one per pooled
// "chatgpt" account. Cookies -> /api/auth/session accessToken -> conversation SSE.
#ifndef CHATGPT_H
#define CHATGPT_H
#include "claude.h"
#include "json.h"
#include <stddef.h>

// Ensure a fresh accessToken (GET /api/auth/session) is stored on acctJson.
// Returns 0 ok; err filled on failure. Best-effort: cached token reused.
int chatgpt_ensure_token(JVal *acctJson, char *err, size_t errlen);

// Fetch available models (GET /backend-api/models) into acctJson["models"].
int chatgpt_refresh_models(JVal *acctJson, char *err, size_t errlen);

// Pick upstream model for clientModel. Returns malloc'd slug or NULL.
char *chatgpt_pick_model(const JVal *acctJson, const char *clientModel, int *thinkOut);

// Run one completion against /backend-api/conversation. Emits synthetic
// Anthropic-format events into cb (same contract as acct_complete/acp_complete).
// Returns 0 ok, -2 on 429, -3 on abort, -1 on error. err contains
// "account_session_invalid" when the session is dead (marks account expired).
int chatgpt_complete(JVal *acctJson, const char *model, const char *promptText,
                     JVal *opts, ClaudeCB *cb, char *err, size_t errlen,
                     long *http_status, long *retryAfterMs);

#endif
