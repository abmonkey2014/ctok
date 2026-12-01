// Local Anthropic-compatible proxy: /v1/messages -> claude.ai web sessions,
// rotating across the encrypted account pool on quota exhaustion.
#ifndef PROXY_H
#define PROXY_H
#include "json.h"
#include <stddef.h>

// g_pool must be loaded (pool_load_cached/dk) before serve.
// Runs forever. port = POOL_PORT default.
int proxy_serve(int port, char *err, size_t errlen);

// Set the pool the proxy uses (takes ownership reference; do not free until exit).
void proxy_set_pool(JVal *pool);
// Persist pool state (cooldowns etc).
void proxy_save_pool(void);

#endif
