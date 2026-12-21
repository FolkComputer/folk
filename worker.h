#ifndef WORKER_H
#define WORKER_H

#include <semaphore.h>

#include "common.h"
#include "workqueue.h"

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

// Each worker corresponds to 1 OS thread and 1 Tcl interpreter (and
// has state in thread-local variables, etc). A worker thread is never
// used for anything other than running that one worker (if the worker
// is terminated, the thread also dies / is killed).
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

// Worker threads.
#define THREADS_MAX 100
extern ThreadControlBlock threads[THREADS_MAX];
extern int _Atomic threadCount;
extern __thread ThreadControlBlock* self;

// Called from folk.c to report developments in the Match lifecycle
// from within the worker.
void workerBeginMatch(Match* match);
void workerCompleteMatch(void);
// Called from db.c to report that the Match has been invalidated from
// the outside and we should try to cancel work on it.
void workerRequestCancellation(int index, MatchRef match);
// Called from sysmon to try to carry out any pending cancellations.
void workerCancelPending(void);

void workerInstallCancellationHandler(void);
void workerInitQueues(void);
void workerStartPool(int workerCount);
void workerReactivateOrSpawn(void);
void workerLoop(void);
void workerExit(void);

void globalWorkQueuePush(WorkQueueItem item);
void appropriateWorkQueuePush(WorkQueueItem item);

// Exposed for worker diagnostics.
struct mpmc_queue;
extern struct mpmc_queue globalWorkQueue;
extern _Atomic int globalWorkQueueSize;
void traceItem(char* buf, size_t bufsz, WorkQueueItem item);

// Implemented in folk.c -- Tcl/Folk-specific code that runs inside
// each worker.
void interpBoot(void);
void runWorkItem(WorkQueueItem item);
bool discardIfDeadRunWhen(WorkQueueItem item);

#endif
