// internal: shared ClaudeAcct layout (core wrapper + provider implementations)
#ifndef ACCT_INT_H
#define ACCT_INT_H
#include "json.h"
#include <pthread.h>

struct ClaudeAcct {
    JVal *j;              // borrowed pool account node
    char *jar;            // cookie jar path
    int warmed;
    int paprika_set;      // 0 unknown, 1 off, 2 on
    char anonId[40];      // per-account anthropic-anonymous-id
    char deviceId[40];    // per-account anthropic-device-id
    pthread_mutex_t mu;   // guards j, paprika_set, warmed
};

#endif
