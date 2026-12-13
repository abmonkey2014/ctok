// toolbridge.h - local execution of client tool calls for the ctok MCP bridge.
#ifndef TOOLBRIDGE_H
#define TOOLBRIDGE_H
#include "json.h"

typedef struct { char *b; size_t n, cap; } TB;

// Dispatch one tool call. Returns 0 on success (o has result text),
// -1 on failure (o has "error: ..." text) -> caller marks isError.
int tb_call(const char *name, JVal *args, TB *o);

#endif
