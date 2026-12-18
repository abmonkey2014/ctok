#ifndef GUARD_H
#define GUARD_H
#include <stddef.h>

// process hardening: anti-debug, anti-injection scanner, self-integrity.
// call once at the very top of main().
void guard_init(void);

// re-bind g_pid after fork() so the process scanner tracks the child
void guard_reset_pid(void);

// stable per-machine id string (kern.uuid / machine-id / product_uuid)
int guard_machine_id(char *out, size_t cap);

#endif
