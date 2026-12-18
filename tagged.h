// Tagged tool-call protocol: claude.ai web only emits text, so tools are
// negotiated through a strict XML-like tag DSL parsed server-side.
//
// Model contract:
//   <think>...</think>
//   <tool_call>Read file_path="foo.c"</tool_call>
//   <final_answer>...</final_answer>
#ifndef TAGGED_H
#define TAGGED_H
#include "json.h"

// Build the upstream prompt for a request that includes tools.
// normMsgs: JVal array of {"role","content","tool_calls":[{id,name,arguments}],"tool_call_id"}
// tools: raw Anthropic/OpenAI tools array (may be OpenAI {type:function,function:{...}} or direct)
// toolChoice: raw JSON (string or object) or NULL
// Returns malloc'd prompt text.
char *tagged_build_prompt(const JVal *normMsgs, const JVal *tools, const JVal *toolChoice, int allowThink);

// 1 when the toolset triggers dump mode (<file>/<run> blocks instead of the
// <tool_call> DSL) — snake_case tool names like Antigravity's run_command.
int tagged_dump_mode(const JVal *tools);

// Build the plain (no-tools) prompt: concatenated sanitized contents.
char *plain_build_prompt(const JVal *normMsgs);

// Sanitize client boilerplate out of a system prompt (Claude Code / Codex preamble).
char *sanitize_system(const char *s);

typedef enum { TE_MSG_START, TE_BLOCK_START, TE_BLOCK_DELTA, TE_BLOCK_END, TE_TOOL_CALL, TE_TOOL_FAIL } TEType;
typedef struct {
    TEType type;
    int block;          // TE_BLOCK_*: 0=text 1=thinking
    char *text;         // delta text / TE_TOOL_FAIL reason (owned by event; freed after callback)
    char *name;         // TE_TOOL_CALL
    char *argsJson;     // TE_TOOL_CALL: compact JSON arguments object
} TaggedEvent;

typedef struct TaggedParser TaggedParser;
TaggedParser *tp_new(void);
void tp_free(TaggedParser *p);
// Feed a chunk of upstream display text. cb invoked per event; cb returns nonzero to abort.
// Event fields are valid only during the callback.
int tp_feed(TaggedParser *p, const char *chunk, size_t n,
            int (*cb)(const TaggedEvent *, void *), void *ctx);
int tp_finish(TaggedParser *p, int (*cb)(const TaggedEvent *, void *), void *ctx);
// 1 once a terminal block (</final_answer> or complete tool JSON) was seen
int tp_terminal_closed(const TaggedParser *p);

// Non-streaming tolerant parse of a complete model response.
// Returns JVal object: {"thinking","tool_calls":[{name,arguments}...],"final_answer","has_final"}
// "tool_fail" (string) is set when the text contained a <tool_call(s)> block
// that could not be parsed into valid calls.
JVal *tp_parse_tolerant(const char *text);

#endif
