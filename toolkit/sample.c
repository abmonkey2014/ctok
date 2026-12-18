// sample ctok toolkit: exposes host_info + echo_text tools
#include "../toolkit_abi.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <sys/utsname.h>
#include <time.h>

static int host_info_call(const char *args, char *out, size_t cap) {
    (void)args;
    struct utsname u;
    uname(&u);
    snprintf(out, cap, "host=%s sys=%s release=%s machine=%s",
             u.nodename, u.sysname, u.release, u.machine);
    return 0;
}

static int echo_call(const char *args, char *out, size_t cap) {
    // args_json is a JSON object like {"text":"hello"} — pull "text" naively
    const char *t = strstr(args, "\"text\"");
    if (!t) { snprintf(out, cap, "(no text arg)"); return 0; }
    t = strchr(t, ':');
    if (!t) { snprintf(out, cap, "(bad args)"); return 0; }
    t++;
    while (*t == ' ' || *t == '\t') t++;
    if (*t != '"') { snprintf(out, cap, "(text must be a string)"); return 0; }
    t++;
    size_t n = strcspn(t, "\"");
    if (n >= cap) n = cap - 1;
    memcpy(out, t, n); out[n] = 0;
    return 0;
}

static int time_call(const char *args, char *out, size_t cap) {
    (void)args;
    time_t now = time(NULL);
    struct tm *tm = localtime(&now);
    strftime(out, cap, "%Y-%m-%d %H:%M:%S %Z", tm);
    return 0;
}

static const CtToolDef tools[] = {
    { "host_info",
      "Get hostname, OS and machine info of the machine running ctok",
      "{\"type\":\"object\",\"properties\":{},\"required\":[]}",
      host_info_call },
    { "echo_text",
      "Echo back the 'text' argument verbatim",
      "{\"type\":\"object\",\"properties\":{\"text\":{\"type\":\"string\"}},\"required\":[\"text\"]}",
      echo_call },
    { "current_time",
      "Get the current local date and time on the host",
      NULL, time_call },
};

static const CtToolkitDesc desc = {
    .name = "sample",
    .tools = tools,
    .ntools = sizeof tools / sizeof tools[0],
    .init = NULL,
    .shutdown = NULL,
};

const CtToolkitDesc *ctok_toolkit(void) { return &desc; }
