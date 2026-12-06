// Gemini web-session upstream (gemini.google.com) — BardChatUi batchexecute /
// StreamGenerate protocol, cookie-session auth (SAPISID cookies + SNlM0e `at`
// token scraped from /app). Used for "gemini" accounts that have cookies but
// no apiKey. Reverse-engineered; Google changes this without notice.
#ifndef GEMINIWEB_H
#define GEMINIWEB_H
#include "json.h"
#include "gemini.h"
#include <stddef.h>

// True when the account should use the web-session path (cookies, no apiKey).
int geminiweb_is_web(const JVal *acctJson);

// Bootstrap + otAQ7b model catalog -> acctJson["models"] (same shape as the
// API-key path plus "hash"/"mode"/"levels" per entry).
int geminiweb_refresh_models(JVal *acctJson, char *err, size_t errlen);

// StreamGenerate completion. Emits thinking/text through GeminiCB.
// Returns 0 ok, -2 quota/429, -3 abort, -1 error ("account_session_invalid"
// in err when the Google session is dead).
int geminiweb_complete(JVal *acctJson, const char *modelId, int wantThink,
                       const char *thinkLevel, const JVal *anthReq,
                       const char *promptText,
                       GeminiCB *cb, char *err, size_t errlen,
                       long *http_status, long *retryAfterMs);

#endif
