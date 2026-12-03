#ifndef COMMON_H
#define COMMON_H

#include <stdio.h>
#include <semaphore.h>
#include <errno.h>

#if __has_include ("tracy/TracyC.h")
#include "tracy/TracyC.h"
#endif

#include "workqueue.h"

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

typedef enum WorkerCancellationState {
    // There's no cancellation pending for this worker. The worker
    // might be running a Match normally or might just be doing
    // something else.
    MATCH_CANCEL_NONE,
    // This worker's currentMatch was invalidated (one of its parents
    // went away), so we want to cancel the work.
    //
    // sysmon waits here for the Match('s work item) to have been
    // running for some minimal grace period before actually
    // signalling to terminate the worker. (in the hope that body
    // execution will finish fast and save us the signal & expensive
    // worker churn)
    MATCH_CANCEL_REQUESTED,
    // After the grace period, sysmon sets this, then sends
    // SIGUSR1. If sending SIGUSR1 fails, then the state is set
    // back to MATCH_CANCEL_REQUESTED.
    MATCH_CANCEL_ALLOW_SIGNAL,
} WorkerCancellationState;

typedef struct ThreadControlBlock {
    int index;
    pid_t _Atomic tid;
    pthread_t pthread;

    WorkQueue* workQueue;

    // Used for -serially and for profiling & diagnostics.
    WorkQueueItem currentItem;
    Mutex currentItemMutex;

    // The worker keeps the Match acquired while it's running. Other
    // threads can read currentMatch under currentItemMutex, which
    // also guards all writes.
    Match* currentMatch;
    // Hold currentItemMutex while changing this. The signal handler
    // reads it atomically.
    _Atomic WorkerCancellationState cancellationState;

    // Used for managing the threadpool.
    clockid_t clockid;
    int64_t _Atomic currentItemStartTimestamp;
    bool _Atomic wasObservedAsBlocked;
    // We may deactivate (block on semaphore indefinitely) threads if
    // they got caught on some I/O-bound task and there are enough
    // non-benched threads to utilize the CPUs.
    bool _Atomic isDeactivated;
    sem_t reactivate;

    // If running in subscription
    int inSubscription;

    // FOR DEBUGGING:
    int _Atomic _allocs;
    int _Atomic _frees;
} ThreadControlBlock;

#define THREADS_MAX 100
extern ThreadControlBlock threads[THREADS_MAX];
extern int _Atomic threadCount;
extern __thread ThreadControlBlock* self;

void workerBeginMatch(Match* match);
void workerRequestCancellation(int index, MatchRef match);
void workerCompleteMatch(void);
void workerCancelPending(void);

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
