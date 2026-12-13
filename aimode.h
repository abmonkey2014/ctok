// Google AI Mode (google.com/search?udm=50) web-session upstream — one per
// pooled "aimode" account. Cookie session -> /search?udm=50 page scrape for
// per-load tokens (ei/srtst/elrc/xsrf) -> /async/folif GET -> answer HTML.
// No tool API upstream: tools ride the tagged DSL prompt like chatgpt.c.
#ifndef AIMODE_H
#define AIMODE_H
#include "claude.h"
#include "json.h"
#include <stddef.h>

// Scrape the AI Mode shell page, cache request tokens on acctJson
// (aimEi/aimSrtst/aimElrc/aimXsrf/aimTokAt, ~10 min TTL).
// Returns 0 ok; err filled on failure ("account_session_invalid" when dead).
int aimode_refresh_models(JVal *acctJson, char *err, size_t errlen);

// Pick upstream model for clientModel. Returns malloc'd id or NULL.
char *aimode_pick_model(const JVal *acctJson, const char *clientModel, int *thinkOut);

// Run one completion. Emits synthetic Anthropic events into cb (same
// contract as chatgpt_complete). Returns 0 ok, -2 on 429, -3 on abort,
// -1 on error.
int aimode_complete(JVal *acctJson, const char *model, const char *promptText,
                    JVal *opts, ClaudeCB *cb, char *err, size_t errlen,
                    long *http_status, long *retryAfterMs);

#endif
