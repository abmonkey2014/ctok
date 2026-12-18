// ctok toolkit plugin ABI v1 — include this from your .dylib/.so.
//
// A toolkit is a shared library that exports exactly one symbol:
//
//     const CtToolkitDesc *ctok_toolkit(void);
//
// ctok dlopens every *.dylib / *.so found in its toolkit search path
// (CTOK_TOOLKIT_DIR, ./toolkit, <exe>/../toolkit, ~/.claude-pool/toolkit)
// at proxy start and registers the tools each library describes. When the
// model emits a <tool_call> for a toolkit tool, ctok runs call() locally,
// feeds the result text back upstream, and keeps streaming — the client
// never sees the tool_use block, so apps get tools they don't natively have.
//
// args_json is always a compact JSON object ("{}" when the model passed no
// args). Parse it however you like; the result is opaque text shown to the
// model as the tool result. Keep call() fast and non-blocking-ish: it runs
// on the request's upstream thread.
#ifndef CTOK_TOOLKIT_ABI_H
#define CTOK_TOOLKIT_ABI_H

#include <stddef.h>

typedef struct {
    const char *name;          // tool name, [A-Za-z0-9_-], shown to the model
    const char *description;   // one-line-ish description for the prompt
    const char *params_json;   // input_schema JSON text, e.g.
                               // {"type":"object","properties":{"path":{"type":"string"}},"required":["path"]}
                               // NULL/"" = {"type":"object"} (any args accepted)
    // write a NUL-terminated result into out (cap bytes incl NUL).
    // return 0 on success; nonzero = failure (out should hold the error text
    // the model will see). Never return without writing something to out.
    int (*call)(const char *args_json, char *out, size_t outcap);
} CtToolDef;

typedef struct {
    const char *name;          // toolkit name, for logs
    const CtToolDef *tools;    // static array, must outlive the process
    size_t ntools;
    int (*init)(void);         // optional, called once right after load
    void (*shutdown)(void);    // optional, called on process exit
} CtToolkitDesc;

#endif // CTOK_TOOLKIT_ABI_H
