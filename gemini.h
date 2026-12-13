// Google Gemini Developer API (generativelanguage.googleapis.com) upstream client.
#ifndef GEMINI_H
#define GEMINI_H
#include "json.h"
#include <stddef.h>

typedef struct {
    void *ctx;
    int (*on_thinking)(void *ctx, const char *text);
    int (*on_text)(void *ctx, const char *text);
    int (*on_tool_call)(void *ctx, const char *id, const char *name, const char *argsJson);
    void (*on_usage)(void *ctx, long inTok, long outTok);
    void (*on_stop)(void *ctx, const char *stopReason);
} GeminiCB;

// Fetch available generateContent models for an account's apiKey and store in acctJson["models"].
// Returns 0 on success, -1 on error (sets err). Sets *invalid_key=1 on 400/403 API key invalid.
int gemini_refresh_models(JVal *acctJson, int *invalid_key, char *err, size_t errlen);

// Pick upstream Gemini model for clientModel. Returns malloc'd model id or NULL if unsupported.
// Sets *wantThink and optional thinkLevel ("low"/"medium"/"high"/"xhigh").
char *gemini_pick_model(const JVal *acctJson, const char *clientModel, int *wantThink,
                        char *thinkLevel, size_t tlCap);

// Probe the top-ranked candidate models with a minimal generateContent request.
// Read-only: safe to call on a snapshot of an account (background prewarm).
// Returns malloc'd model id, or NULL (err set). Web sessions always get NULL.
char *gemini_best_probe(const JVal *acctJson, char *err, size_t errlen);

// Best-model selection for apiKey accounts: returns cached "bestModel" or probes
// via gemini_best_probe and caches the winner in acctJson["bestModel"].
// Caller should fall back to gemini_pick_model on NULL.
char *gemini_best_model(JVal *acctJson, char *err, size_t errlen);

// Run streaming completion against Gemini v1beta :streamGenerateContent?alt=sse.
// Returns 0 on completed stream, -2 on 429/quota (fills *retryAfterMs), -3 on abort, -1 on error.
int gemini_complete(const JVal *acctJson, const char *model, int wantThink, const char *thinkLevel,
                    const JVal *anthReq, const char *promptText, GeminiCB *cb, char *err, size_t errlen,
                    long *http_status, long *retryAfterMs, int *invalid_key);

// Deterministic 12-char id suffix from an API key, plus masked display string "AIzaSy...xxxxxx".
void gemini_key_meta(const char *apiKey, char *idOut, size_t idCap, char *labelOut, size_t lblCap);

#endif
