#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <assert.h>
#include <errno.h>
#include <inttypes.h>
#include <sched.h>
#include <signal.h>
#include <string.h>
#include <unistd.h>

#include <jim.h>

#include "epoch.h"
#include "output-redirection.h"
#include "vendor/c11-queues/mpmc_queue.h"
#include "worker.h"

#define FATAL(...) do { dprintf(realStderr, __VA_ARGS__); exit(1); } while (0)

extern Db* db;
extern __thread Jim_Interp* interp;

ThreadControlBlock threads[THREADS_MAX];
int _Atomic threadCount;
__thread ThreadControlBlock* self;
// helper function to get self from LLDB:
ThreadControlBlock* getSelf() { return self; }

struct mpmc_queue globalWorkQueue;
_Atomic int globalWorkQueueSize;
void workerInitQueues(void) {
    workQueueInit();
    mpmc_queue_init(&globalWorkQueue, 16384, &memtype_heap);
    globalWorkQueueSize = 0;
}
void globalWorkQueuePush(WorkQueueItem item) {
    WorkQueueItem* pushee = malloc(sizeof(item));
    *pushee = item;
    if (!mpmc_queue_push(&globalWorkQueue, pushee)) {
        while (mpmc_queue_available(&globalWorkQueue)) {
            WorkQueueItem* x;
            mpmc_queue_pull(&globalWorkQueue, (void **)&x);
            char s[1000]; traceItem(s, 1000, *x);
            dprintf(realStderr, "(%.200s)\n", s);
        }
        FATAL("globalWorkQueuePush: failed\n");
    }
    globalWorkQueueSize++;
}
static WorkQueueItem globalWorkQueueTake(void) {
    while (globalWorkQueueSize > 0) {
        WorkQueueItem* pullee;
        if (!mpmc_queue_pull(&globalWorkQueue, (void **)&pullee)) {
            break;
        }
        globalWorkQueueSize--;
        WorkQueueItem ret = *pullee;
        free(pullee);
        if (discardIfDeadRunWhen(ret)) {
            continue;
        }
        return ret;
    }
    return (WorkQueueItem) { .op = NONE };
}

void appropriateWorkQueuePush(WorkQueueItem item) {
    if (self) {
        workQueuePush(self->workQueue, item);
        return;
    }
    globalWorkQueuePush(item);
}

// Folk owns the process-wide SIGUSR1 handler. Jim restores saved
// handlers when an interpreter is freed, which used to let one worker
// restore SIG_DFL and make the next cancellation kill the process.
//
// Forward SIGUSR1 to Jim only when sysmon has armed cancellation for
// this worker's current match, since a signal can arrive after the
// work changes.
static void workerCancellationHandler(int signalNumber) {
    if (interp != NULL && self != NULL &&
        self->cancellationState == MATCH_CANCEL_ALLOW_SIGNAL) {
        // Note that this handler is running in interrupt context in
        // the worker -- the worker is suspended right now -- so
        // its match is guaranteed not to complete while we're here.

        // Mark this signal pending for Jim to handle during
        // interpreter execution when it resumes.
        interp->sigmask |= ((jim_wide)1 << signalNumber);
    }
}

void workerInstallCancellationHandler(void) {
    struct sigaction cancellationAction = {0};
    cancellationAction.sa_handler = workerCancellationHandler;
    sigemptyset(&cancellationAction.sa_mask);
    if (sigaction(SIGUSR1, &cancellationAction, NULL) == -1) {
        FATAL("Could not install worker cancellation handler: %s\n", strerror(errno));
    }
}

static void workerRun(WorkQueueItem item) {
#ifdef TRACY_ENABLE
    TracyCZoneCtx zone;
    if (item.op == ASSERT) {
        TracyCZoneN(ctx, "ASSERT", 1); zone = ctx;
    } else if (item.op == RETRACT) {
        TracyCZoneN(ctx, "RETRACT", 1); zone = ctx;
    } else if (item.op == RUN_WHEN) {
        TracyCZoneN(ctx, "RUN_WHEN", 1); zone = ctx;
    } else if (item.op == RUN_SUBSCRIBE) {
        TracyCZoneN(ctx, "RUN_SUBSCRIBE", 1); zone = ctx;
    } else if (item.op == EVAL) {
        TracyCZoneN(ctx, "EVAL", 1); zone = ctx;
    } else {
        FATAL("workerRun: Unknown item type\n");
    }
#endif

    mutexLock(&self->currentItemMutex);
    self->currentItemStartTimestamp = timestamp_get(self->clockid);
    self->currentItem = item;
    mutexUnlock(&self->currentItemMutex);

    runWorkItem(item);

    mutexLock(&self->currentItemMutex);
    self->currentItemStartTimestamp = 0;
    self->currentItem = (WorkQueueItem) { .op = NONE };
    mutexUnlock(&self->currentItemMutex);

#ifdef TRACY_ENABLE
    TracyCZoneEnd(zone);
#endif

    // Was this work item marked as I/O-blocked by sysmon? If so, then
    // we'll deactivate this worker thread, because we assume
    // that sysmon spawned a new thread that's more responsive & we
    // don't want to overcrowd the CPUs with threads (they'd start
    // preempting each other and introduce latency).
    if (self->wasObservedAsBlocked) {
        self->wasObservedAsBlocked = false;
        // Donate our entire workqueue before we deactivate.
        while (true) {
            WorkQueueItem item = workQueueTake(self->workQueue);
            if (item.op == NONE) { break; }
            if (discardIfDeadRunWhen(item)) { continue; }
            globalWorkQueuePush(item);
        }

        self->isDeactivated = true;
        sem_wait(&self->reactivate);
        self->isDeactivated = false;
    }
}

void traceItem(char* buf, size_t bufsz, WorkQueueItem item) {
    if (item.op == ASSERT) {
        snprintf(buf, bufsz, "Assert (%.100s)",
                 clauseToString(item.assert.clause));
    } else if (item.op == RETRACT) {
        snprintf(buf, bufsz, "Retract (%.100s)",
                 clauseToString(item.retract.pattern));
    } else if (item.op == RUN_WHEN) {
        Statement* when = statementAcquire(db, item.runWhen.when);
        Statement* stmt = statementAcquire(db, item.runWhen.stmt);
        snprintf(buf, bufsz, "Run when(%.100s) pattern(%.100s) stmt(%.100s)",
                 when != NULL ? clauseToString(statementClause(when)) : "NULL",
                 clauseToString(item.runWhen.whenPattern),
                 stmt != NULL ? clauseToString(statementClause(stmt)) : "NULL");
        if (when) statementRelease(db, when);
        if (stmt) statementRelease(db, stmt);
    } else if (item.op == RUN_SUBSCRIBE) {
        Statement* subscribe = statementAcquire(db, item.runSubscribe.subscribeRef);
        snprintf(buf, bufsz, "Run subscribe(%.100s) pattern(%.100s) stmt(%.100s)",
                 subscribe != NULL ? clauseToString(statementClause(subscribe)) : "NULL",
                 clauseToString(item.runSubscribe.subscribePattern),
                 clauseToString(item.runSubscribe.notifyClause));
        if (subscribe) statementRelease(db, subscribe);
    } else if (item.op == EVAL) {
        snprintf(buf, bufsz, "Eval");
    } else if (item.op == NONE) {
        snprintf(buf, bufsz, "NONE");
    } else {
        snprintf(buf, bufsz, "???");
    }
}

void workerBeginMatch(Match* match) {
    mutexLock(&self->currentItemMutex);
    assert(self->currentMatch == NULL);
    self->currentMatch = match;
    // A cancellation request can miss this match if it arrives before
    // currentMatch is set. Check for removal while holding the same mutex
    // that workerRequestCancellation uses to read currentMatch.
    self->cancellationState = matchIsAlive(match) ? MATCH_CANCEL_NONE : MATCH_CANCEL_REQUESTED;
    mutexUnlock(&self->currentItemMutex);
}

void workerRequestCancellation(int index, MatchRef match) {
    ThreadControlBlock* thread = &threads[index];
    mutexLock(&thread->currentItemMutex);
    if (thread->currentMatch != NULL &&
        matchRef(db, thread->currentMatch).val == match.val &&
        thread->cancellationState == MATCH_CANCEL_NONE) {
        thread->cancellationState = MATCH_CANCEL_REQUESTED;
    }
    mutexUnlock(&thread->currentItemMutex);
}

void workerCompleteMatch(void) {
    mutexLock(&self->currentItemMutex);
    self->cancellationState = MATCH_CANCEL_NONE;
    self->currentMatch = NULL;
    mutexUnlock(&self->currentItemMutex);
    // Signals already handled belong to the completed match; later
    // deliveries are ignored unless a later match is itself armed for
    // cancellation.
    if (interp != NULL) {
        interp->sigmask &= ~((jim_wide)1 << SIGUSR1);
    }
}

void workerCancelPending(void) {
    for (int i = 0; i < THREADS_MAX; i++) {
        ThreadControlBlock* thread = &threads[i];
        // Skip workers without a pending cancellation request.
        if (thread->cancellationState != MATCH_CANCEL_REQUESTED) { continue; }
        mutexLock(&thread->currentItemMutex);
        if (thread->cancellationState == MATCH_CANCEL_REQUESTED &&
            timestamp_get(CLOCK_MONOTONIC) - thread->currentItemStartTimestamp >= 100000000) {
            thread->cancellationState = MATCH_CANCEL_ALLOW_SIGNAL;
            int error = pthread_kill(thread->pthread, SIGUSR1);
            if (error != 0) {
                thread->cancellationState = MATCH_CANCEL_REQUESTED;
            }
        }
        mutexUnlock(&thread->currentItemMutex);
    }
}

static __thread unsigned int seedp;
static WorkQueueItem workerSteal(void) {
    int stealee;
    do {
        stealee = rand_r(&seedp) % threadCount;
        if (stealee == self->index) {
            sched_yield();
        }
    } while (stealee == self->index);

    if (threads[stealee].tid == 0 || threads[stealee].workQueue == NULL) {
        return (WorkQueueItem) { .op = NONE };
    }

    return workQueueSteal(threads[stealee].workQueue);
}
void workerLoop(void) {
    int64_t schedtick = 0;
    for (;;) {
        schedtick++;
        if (interp->sigmask & (1 << SIGUSR1)) {
            // FIXME: I think this signal handler doesn't actually
            // run.
            workerExit();
        }

        WorkQueueItem item = { .op = NONE };
        int globalQueueInterval = globalWorkQueueSize >= 64 ? 2 : 8;
        if (schedtick % globalQueueInterval == 0) {
            item = globalWorkQueueTake();
        }
        if (item.op == NONE) {
            item = workQueueTake(self->workQueue);
        }
        if (item.op == NONE) {
            item = workerSteal();
        }
        if (item.op == NONE) {
            item = globalWorkQueueTake();
        }
        if (item.op == NONE) {
            continue;
        }
        if (discardIfDeadRunWhen(item)) {
            continue;
        }

        workerRun(item);
    }
 die:
    // Note that our workqueue should be empty at this point.
    fprintf(stderr, "%d: Die\n", self->index);
    workerExit();
}
static void workerInit(int index) {
    seedp = time(NULL) + index;

    pthread_setcanceltype(PTHREAD_CANCEL_ASYNCHRONOUS, NULL);

    self = &threads[index];
    if (self->workQueue == NULL) {
        self->workQueue = workQueueNew();
        self->currentItem = (WorkQueueItem) { .op = NONE };
        mutexInit(&self->currentItemMutex);

        self->isDeactivated = false;
        sem_init(&self->reactivate, 0, 0);
    }

    epochThreadInit();

/* #ifdef __linux__ */
/*     if (pthread_getcpuclockid(pthread_self(), &self->clockid)) { */
/*         perror("workerInit: pthread_getcpuclockid failed"); */
/*     } */
/* #else */
    self->clockid = CLOCK_MONOTONIC;
/* #endif */
    self->currentItemStartTimestamp = 0;
    self->index = index;
    self->pthread = pthread_self();

    self->_allocs = 0;
    self->_frees = 0;

#ifdef TRACY_ENABLE
    char threadName[100]; snprintf(threadName, 100, "folk-worker-%d", index);
    TracyCSetThreadName(threadName);
#endif

    interpBoot();
}
void workerExit(void) {
    // Need this so that this worker doesn't count as still being
    // alive and count toward the worker cap.

    // Donate any remaining items in our local workQueue to the global
    // queue. Otherwise they'd be stranded: workerSteal skips workers
    // whose tid == 0. This matters for self-kill scenarios like a
    // When body whose Hold!/Say replaces its own match's parent —
    // reactToNewStatement pushes the follow-up RUN_WHEN onto the
    // local queue right before SIGUSR1 tears the worker down.
    if (self->workQueue != NULL) {
        while (true) {
            WorkQueueItem item = workQueueTake(self->workQueue);
            if (item.op == NONE) { break; }
            if (discardIfDeadRunWhen(item)) { continue; }
            globalWorkQueuePush(item);
        }
    }

    // No more cancellation can be handled by this exiting interpreter. Its
    // assoc-data and channel destructors release Python sockets and other fds.
    sigset_t cancelSignals;
    sigemptyset(&cancelSignals);
    sigaddset(&cancelSignals, SIGUSR1);
    pthread_sigmask(SIG_BLOCK, &cancelSignals, NULL);
    if (interp != NULL) {
        Jim_FreeInterp(interp);
        interp = NULL;
    }

    self->tid = 0;
    epochThreadDestroy();

    pthread_exit(NULL);
}
static void* workerMain(void* arg) {
#ifdef __APPLE__
    pid_t tid = pthread_mach_thread_np(pthread_self());
#else
    pid_t tid = gettid();
#endif

    int threadIndex = -1;
    int i;
    for (i = 0; i < THREADS_MAX; i++) {
        pid_t zero = 0;
        if (atomic_compare_exchange_weak(&threads[i].tid, &zero, tid)) {
            threadIndex = i;
            break;
        }
    }
    if (threadIndex == -1) {
        FATAL("folk: workerMain: exceeded THREADS_MAX\n");
    }
    if (i >= threadCount) {
        threadCount = i + 1;
    }
    /* fprintf(stderr, "thread boot %d (thread count %d)\n", threadIndex, threadCount); */
    workerInit(threadIndex);
    workerLoop();
    return NULL;
}
static void workerSpawn(void) {
    pthread_t th;
    pthread_create(&th, NULL, workerMain, NULL);
}
static void workerInfo(int threadIndex) {
    if (threadIndex >= threadCount || threads[threadIndex].tid == 0) {
        /* printf("No thread at index %d\n", threadIndex); */
        return;
    }
    ThreadControlBlock *thread = &threads[threadIndex];

    // Print current operation
    char opBuf[10000];
    traceItem(opBuf, sizeof(opBuf), thread->currentItem);
    printf("Current operation: %s\n", opBuf);

    // Print work queue items
    WorkQueueItem items[100];
    int nitems = unsafe_workQueueCopy(items, 100, thread->workQueue);
    printf("Work queue (%d items):\n", nitems);
    for (int i = 0; i < nitems; i++) {
        char itemBuf[10000];
        traceItem(itemBuf, sizeof(itemBuf), items[i]);
        printf("  %d: %s\n", i, itemBuf);
    }

    // Print timing info
    printf("Current item start timestamp: %" PRId64 "\n", thread->currentItemStartTimestamp);

    int64_t now = timestamp_get(thread->clockid);
    double elapsed = (double)(now - thread->currentItemStartTimestamp) / 1000.0;
    printf("Elapsed time: %.3f us\n", elapsed);
}

void workerReactivateOrSpawn(void) {
    int nLivingThreads = 0;
    for (int i = 0; i < THREADS_MAX; i++) {
        if (threads[i].tid != 0) {
            nLivingThreads++;
            if (threads[i].isDeactivated) {
                sem_post(&threads[i].reactivate);
                return;
            }
        }
    }
    if (nLivingThreads >= THREADS_MAX) { return; }
    fprintf(stderr, "folk: workerReactivateOrSpawn: Worker spawn\n");
    workerSpawn();
}

void workerStartPool(int workerCount) {
    threadCount = 1; // i.e., this current thread.
    // Set up this thread's slot (slot 0) with tid to exclude other
    // threads from using the slot:
#ifdef __APPLE__
    threads[0].tid = pthread_mach_thread_np(pthread_self());
#else
    threads[0].tid = gettid();
#endif

    // Now spawn workerCount-1 additional workers.
    for (int i = 0; i < workerCount - 1; i++) { workerSpawn(); }

    // Now we set up worker 0, which is this main thread itself, which
    // needs to be an active worker, in case we need to do things like
    // GLFW that the OS forces to be on the main thread.

    workerInit(0);
}
