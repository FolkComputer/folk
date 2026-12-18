#ifndef COMMON_H
#define COMMON_H

#include <stdio.h>
#include <pthread.h>
#include <stdint.h>
#include <time.h>

#if __has_include ("tracy/TracyC.h")
#include "tracy/TracyC.h"
#endif

#ifdef TRACY_ENABLE
#define TracyCMessageFmt(fmt, ...) do { \
        char *msg; \
        int len = asprintf(&msg, fmt, ##__VA_ARGS__); \
        TracyCMessage(msg, len); free(msg); \
    } while (0)
#else
#define TracyCMessageFmt(fmt, ...)
#endif

#ifdef TRACY_ENABLE
typedef struct Mutex {
    TracyCLockCtx tracyCtx;
    pthread_mutex_t mutex;
} Mutex;
#else
typedef pthread_mutex_t Mutex;
#endif

static inline int64_t timestamp_get(clockid_t clk_id) {
    // Returns timestamp in nanoseconds.
    struct timespec ts;
    if (clock_gettime(clk_id, &ts)) {
        perror("can't even get the time :'-(");
    }
    return (int64_t)ts.tv_sec * 1000000000 + (int64_t)ts.tv_nsec;
}

#ifdef TRACY_ENABLE
#define mutexInit(m) do {                               \
        pthread_mutex_init(&((m)->mutex), NULL);        \
        TracyCLockAnnounce((m)->tracyCtx);              \
    } while (0)

#define mutexLock(m) do {            \
        TracyCLockBeforeLock((m)->tracyCtx);    \
        pthread_mutex_lock(&((m)->mutex));      \
        TracyCLockAfterLock((m)->tracyCtx);     \
    } while (0)

#define mutexUnlock(m) do {                     \
        pthread_mutex_unlock(&((m)->mutex));    \
        TracyCLockAfterUnlock((m)->tracyCtx);   \
    } while (0)
#else
#define mutexInit(m) pthread_mutex_init(m, NULL)
#define mutexLock pthread_mutex_lock
#define mutexUnlock pthread_mutex_unlock
#endif

#endif
