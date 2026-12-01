// claude.ai web-session upstream client (one per pooled account).
#ifndef CLAUDE_H
#define CLAUDE_H
#include "json.h"

typedef struct ClaudeAcct ClaudeAcct;

// Wraps a pool account JSON node (borrowed; pool must outlive acct).
ClaudeAcct *acct_new(JVal *acctJson);
void acct_free(ClaudeAcct *a);
// per-account lock: required around direct acct_json()/jget reads and writes
void acct_lock(ClaudeAcct *a);
void acct_unlock(ClaudeAcct *a);
JVal *acct_json(ClaudeAcct *a);
const char *acct_email(ClaudeAcct *a);
const char *acct_name(ClaudeAcct *a);
const char *acct_id(ClaudeAcct *a);
const char *acct_session_key(ClaudeAcct *a);
long acct_cd(ClaudeAcct *a);
void acct_set_cd(ClaudeAcct *a, long ms);
const char *acct_status(ClaudeAcct *a);
void acct_set_status(ClaudeAcct *a, const char *s);

// Ensure warm session + orgUUID + models+plan fetched. Returns 0 ok.
int acct_ready_upstream(ClaudeAcct *a, char *err, size_t errlen);

// Available models: JVal* array borrowed from acct json ("models" field).
// Each: {"id","name","thinking","ctx"}. Empty until ready_upstream succeeds.

// Pick upstream model for a client-requested model string.
// clientModel may carry "-thinking" suffix and/or -YYYYMMDD date.
// Returns malloc'd upstream model id, sets *think. NULL if account has no usable model.
char *acct_pick_model(ClaudeAcct *a, const char *clientModel, int *think);

// Completion callback interface.
typedef struct {
    void *ctx;
    // upstream SSE event (parsed JSON object). Return nonzero to abort stream.
    int (*on_event)(void *ctx, JVal *ev);
    // called once when HTTP status known: status>=400 -> error path (body may be NULL)
    void (*on_http)(void *ctx, long status);
} ClaudeCB;

// Run one completion. model = upstream model id, think = extended mode.
// promptText = full prompt. opts may be NULL or {"temperature","top_p","stop_sequences"}.
// Returns 0 on completed stream, -2 on 429, -3 on abort, <0 other failure.
int acct_complete(ClaudeAcct *a, const char *model, int think, const char *promptText,
                  JVal *opts, ClaudeCB *cb, char *err, size_t errlen, long *http_status);

// Best-effort delete of a conversation (fire and forget).
void acct_delete_conv(ClaudeAcct *a, const char *convId);

// Estimate tokens (~4 chars/token), matching reference behaviour.
long est_tokens(const char *s);

#endif
