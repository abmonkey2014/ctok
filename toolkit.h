// ctok toolkit plugin loader — dlopens *.dylib/*.so from the toolkit dirs
// and registers the tools they export. See toolkit_abi.h for the plugin ABI.
#ifndef CTOK_TOOLKIT_H
#define CTOK_TOOLKIT_H

#include "json.h"

// idempotent, thread-safe; safe to call on every request
void toolkit_ensure(void);

int toolkit_count(void);                    // total registered tools
const char *toolkit_name(int i);            // tool name
const char *toolkit_desc(int i);            // tool description (may be "")
const JVal *toolkit_schema(int i);          // parsed input_schema (never NULL)
int toolkit_is_tool(const char *name);      // exact then case-insensitive
int toolkit_call(const char *name, const char *argsJson,
                 char *out, size_t outcap); // 0 ok / nonzero fail

#endif // CTOK_TOOLKIT_H
