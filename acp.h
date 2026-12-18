// ACP (Agent Client Protocol) JSON-RPC stdio client for `agy` and `devin` CLIs.
#ifndef ACP_H
#define ACP_H
#include "claude.h"
#include "json.h"
#include <stddef.h>

// Discover available models for an "agy" or "devin" account and store in acctJson["models"].
// Returns 0 on success, -1 on failure.
int acp_refresh_models(JVal *acctJson, char *err, size_t errlen);

// Pick upstream model for clientModel on an "agy" or "devin" account.
// Returns malloc'd model id or NULL if this account should not handle clientModel.
char *acp_pick_model(const JVal *acctJson, const char *clientModel, int *thinkOut);

// Run one completion over ACP stdio. Feeds Anthropic-compatible SSE events into cb
// (identical to acct_complete so proxy.c's ev_display_text / tagged parser works unchanged).
// Returns 0 on completed turn, -2 on rate-limit/quota, -3 on abort, -1 on other error.
int acp_complete(const JVal *acctJson, const char *model, int think, const char *promptText,
                 const JVal *tools, ClaudeCB *cb, char *err, size_t errlen, long *retryAfterMs);

// Delegate mode: no bridged tools — the agent's own built-in tools are
// auto-allowed and the session cwd is $HOME. Used to hand DSL tool calls to a
// real agent backend.
int acp_delegate(const JVal *acctJson, const char *model, int think, const char *promptText,
                 ClaudeCB *cb, char *err, size_t errlen, long *retryAfterMs);

// Resolve binary path for "agy" or "devin" (checks acctJson["bin"], PATH, and known locations).
char *acp_resolve_bin(const JVal *acctJson);

#endif
