#include <stdlib.h>
#include <stdint.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <assert.h>
#include <string.h>

#include <pthread.h>
#include <stdatomic.h>
#include <unistd.h>

#if __has_include ("tracy/TracyC.h")
#include "tracy/TracyC.h"
#endif

#include "common.h"
#include "trie.h"
#include "epoch.h"
#include "sysmon.h"
#include "db.h"
#include "worker.h"

#include "vendor/stb_ds.h"

typedef struct ListOfEdgeTo {
    size_t capacityEdges;
    size_t nEdges; // This is an upper bound.
    uint64_t edges[];
} ListOfEdgeTo;
#define SIZEOF_LIST_OF_EDGE_TO(CAPACITY_EDGES) (sizeof(ListOfEdgeTo) + (CAPACITY_EDGES)*sizeof(uint64_t))
typedef bool (*ListEdgeCheckerFn)(void* arg, uint64_t edge);


typedef struct GenRc {
    // How many acquired raw pointers to this object exist? The object
    // cannot be freed/invalidated as long as rc > 0. You must
    // increment rc before accessing any other field in the object.
    int16_t rc;

    int gen: 15;

    // The object also cannot be freed/invalidated as long as alive is
    // true; alive indicates that the object is alive in the database
    // (has supporting parent).
    bool alive: 1;
} GenRc;

bool genRcAcquire(_Atomic GenRc* genRcPtr, int32_t gen) {
    GenRc oldGenRc;
    GenRc newGenRc;
    do {
        oldGenRc = *genRcPtr;
        if (oldGenRc.gen < 0 || oldGenRc.gen != gen) {
            return false;
        }

        newGenRc = oldGenRc;
        newGenRc.rc++;

    } while (!atomic_compare_exchange_weak(genRcPtr, &oldGenRc, newGenRc));

    return true;
}
bool genRcRelease(_Atomic GenRc* genRcPtr) {
    GenRc oldGenRc;
    GenRc newGenRc;
    bool callerIsLastReleaser = false;
    do {
        oldGenRc = *genRcPtr;
        newGenRc = oldGenRc;

        --newGenRc.rc;
        callerIsLastReleaser = !oldGenRc.alive && (newGenRc.rc == 0);
        if (callerIsLastReleaser) {
            newGenRc.gen++;
        }

    } while (!atomic_compare_exchange_weak(genRcPtr, &oldGenRc, newGenRc));
    return callerIsLastReleaser;
}
void genRcMarkAsDead(_Atomic GenRc* genRcPtr) {
    // ASSUMES that rc > 0 (because the caller must have acquired the
    // rc before calling us), which means gen cannot change. We do the
    // loop here in case the rc changes.
    GenRc oldGenRc;
    GenRc newGenRc;
    do {
        oldGenRc = *genRcPtr;
        newGenRc = oldGenRc;

        newGenRc.alive = false;

        // TODO: Check that gen hasn't changed and that rc > 0.
    } while (!atomic_compare_exchange_weak(genRcPtr, &oldGenRc, newGenRc));
}

// Destructor datatype:

typedef struct Destructor {
    _Atomic int rc;

    void (*fn)(void*);
    void* arg;
} Destructor;

Destructor* destructorNew(void (*fn)(void*), void* arg) {
    Destructor* ret = malloc(sizeof(Destructor));
    ret->rc = 0;
    ret->fn = fn;
    ret->arg = arg;
    return ret;
}

void destructorRun(Destructor* d) {
    assert(d->fn != NULL);
    d->fn(d->arg);
    d->fn = NULL;
}

void destructorRetain(Destructor* d) {
    d->rc++;
}
void destructorRelease(Destructor* d) {
    if (--d->rc == 0) {
        destructorRun(d);
        free(d);
    }
}

typedef struct DestructorSet {
    Destructor** destructors;
    int destructorsCapacity;
    int destructorsCount;

    pthread_mutex_t destructorsMutex;
} DestructorSet;

void destructorSetInit(DestructorSet* set) {
    set->destructors = malloc(8 * sizeof(Destructor*));
    set->destructorsCapacity = 8;
    set->destructorsCount = 0;
}

static void releaseBundledDestructors(void* arg);

static void destructorSetAddImpl(DestructorSet* set, Destructor* d) {
    assert(set->destructors != NULL);

    // Snapshots carry resource ownership across publication, but are flattened
    // into the destination so derived metadata cannot retain a history chain.
    if (d->fn == releaseBundledDestructors) {
        DestructorSet* snapshot = d->arg;
        for (int i = 0; i < snapshot->destructorsCount; i++) {
            destructorSetAddImpl(set, snapshot->destructors[i]);
        }
        return;
    }

    // (This is O(n) every time you add a destructor, but the total
    // number of destructors in play should be small most of the time
    // -- 3-4ish distinct destructors per inheritance subgraph -- so
    // this scan is not so expensive, it's simple, and much cheaper
    // than letting duplicates build up over time and over the
    // subgraph, where they can balloon to millions and cause leaks
    // and crashes.)
    for (int i = 0; i < set->destructorsCount; i++) {
        if (set->destructors[i] == d) { return; }
    }

    if (set->destructorsCount == set->destructorsCapacity) {
        set->destructorsCapacity *= 2;
        set->destructors = realloc(set->destructors, set->destructorsCapacity * sizeof(*set->destructors));
    }

    destructorRetain(d);
    set->destructors[set->destructorsCount++] = d;
}
void destructorSetAdd(DestructorSet* set, Destructor* d) {
    destructorSetAddImpl(set, d);
}

void destructorSetInherit(DestructorSet* to, DestructorSet* from) {
    for (int i = 0; i < from->destructorsCount; i++) {
        destructorSetAddImpl(to, from->destructors[i]);
    }
}

void destructorSetReleaseAll(DestructorSet* set) {
    for (int i = 0; i < set->destructorsCount; i++) {
        if (set->destructors[i] != NULL) {
            destructorRelease(set->destructors[i]);
        }
        set->destructors[i] = NULL;
    }
    free(set->destructors);
    set->destructors = NULL;
}

// Statement datatype:

typedef struct Statement {
    _Atomic GenRc genRc;

    // Immutable statement properties:
    // -----

    // Owned by the DB. clause cannot be mutated or invalidated while
    // rc > 0.
    Clause* _Atomic clause;

    // If the statement loses its last parent, we wait keepMs
    // milliseconds before removing its child matches. Immutable after
    // statement creation.
    long keepMs;

    // Immutable set, empty outside an Atomically convergence-tracking subgraph.
    AtomicallyVersion** atomicallyVersions;
    int atomicallyVersionsCount;

    // Note that statement destructors are not mutable after statement
    // creation, so they can be safely looked up and inherited, unlike
    // match destructors.
    DestructorSet destructorSet;
    pthread_mutex_t destructorSetMutex;

    // Used for debugging (and stack traces for When bodies).
    char sourceFileName[100];
    int sourceLineNumber;

    // Mutable statement properties:
    // -----

    // How many living Matches (or Holds or Asserts) are supporting
    // this statement? A kept statement may have parentCount == 0 while
    // keepRemovalPending is true.
    _Atomic int parentCount;

    // How many RUN_WHEN work items triggered by this statement are
    // currently waiting in work queues (incremented on enqueue,
    // decremented on dequeue or discard).
    _Atomic int queuedReactions;

    // These fields form one lifecycle state and must only be read or
    // written while lifecycleMutex is held. keepGeneration invalidates
    // timers that were scheduled before a statement was revived.
    bool keepRemovalPending;
    uint64_t keepGeneration;
    bool removing;
    pthread_mutex_t lifecycleMutex;

    // ListOfEdgeTo MatchRef. Used for removal.
    ListOfEdgeTo* childMatches;
    pthread_mutex_t childMatchesMutex;

    // TODO: Cache of Jim-local clause objects?

} Statement;

// Match datatype:

typedef struct Match {
    _Atomic GenRc genRc;

    // Immutable match properties:
    // -----
    int workerThreadIndex;
    AtomicallyVersion** atomicallyVersions;
    int atomicallyVersionsCount;

    // Mutable match properties:
    // -----

    // Only roots have a pin. Reaping clears it without changing their
    // immutable inherited version set.
    AtomicallyVersion* _Atomic pinnedAtomicallyVersion;
    // Set to true if ANY parent statement was removed but we kept the
    // Match alive.
    _Atomic bool parentWasRemoved;

    // isCompleted is set to true once the Tcl evaluation that builds
    // the match is completed. As long as isCompleted is false,
    // workerThread is subject to termination signal (SIGUSR1) if the
    // match is removed.
    _Atomic bool isCompleted;

    DestructorSet destructorSet;
    pthread_mutex_t destructorSetMutex;

    // ListOfEdgeTo StatementRef. Used for removal.
    // NULL means the slot is fully destroyed and ready for reuse (matchNew
    // checks this). CHILD_STATEMENTS_REMOVING means matchRemoveSelf has
    // claimed removal but matchDestroy hasn't finished yet.
    ListOfEdgeTo* _Atomic childStatements;
    pthread_mutex_t childStatementsMutex;
} Match;

// Sentinel: matchRemoveSelf sets childStatements to this to prevent new
// children from being added. matchDestroy then sets it to NULL (release)
// as its final step, which is what matchNew waits for.
#define CHILD_STATEMENTS_REMOVING ((ListOfEdgeTo*)1)

// Database datatypes:

typedef struct Hold {
    // If key == NULL, then this Hold is an empty slot that can be
    // used for a new hold key.
    const char* key; // Owned by the DB.
    double version;

    StatementRef statement;
} Hold;

typedef struct AtomicallyVersion {
    int number;

    // Used to find older version to reap.
    struct Atomically* atomically;

    // When this is >0, there are still operations in flight within
    // this AtomicallyVersion arena. When this is 0, this
    // AtomicallyVersion is 'fully converged'. This should never be
    // negative.
    int _Atomic inflightCount;
    // After it's converged once (even if it unconverges later because
    // new inflight work pops up), the version's statements remain
    // visible as long as no fresher version has converged.  
    //
    // This gate solves a weird 'visibility livelock' situation on
    // statements carrying multiple versions, where it's rare for the
    // versions to all have inflightCount 0 at the same time, so the
    // user sees a very stale older version (or blinking). (Note that
    // for a given AtomicallyVersion, `hasConverged` only ever goes
    // from false -> true, never back from true -> false.)
    bool _Atomic hasConverged;

    // When you do When -atomically, every time its body executes, it
    // produces a Match and a fresh AtomicallyVersion. That Match is
    // the rootMatch of the AtomicallyVersion. The rootMatch (and
    // therefore all descendant statements) is artificially kept alive
    // as long as the AtomicallyVersion hasn't been
    // invalidated. (matchRemoveSelf won't go through if
    // match->pinnedAtomicallyVersion is this version.)
    //
    // Invalidation: When a newer version converges (or when the
    // Atomically times out), we walk all older versions' rootMatches
    // and NULL them out.
    Match* _Atomic rootMatch;

    // When any parent of rootMatch is removed, we set
    // parentRemovedTime, which effectively starts the countdown to
    // timeout for this version.
    int64_t _Atomic parentRemovedTime; // 0 at creation.

    int _Atomic rc;
} AtomicallyVersion;

typedef struct AtomicallyVersionList {
    AtomicallyVersion* version;
    struct AtomicallyVersionList* next;
} AtomicallyVersionList;

typedef struct Atomically {
    // If key == NULL, then this Atomically is an empty slot that can
    // be used for a new key.
    const char* _Atomic key; // Owned by the DB.

    int _Atomic nextNumber;

    // This is used by a newly converged version to reap older
    // versions.
    AtomicallyVersionList* _Atomic allVersions;

    int _Atomic latestConvergedNumber;

    // An interval of nanoseconds (100,000,000 = 100ms).
    int64_t timeout;
    // Timeout: Given a converged AtomicallyVersion, when:
    // - it has `parentRemovedTime > 0`, meaning that a parent
    //   actually has been removed, and
    // - `<now> - parentRemovedTime` is greater than `timeout`, and
    //   `timeout > 0`, meaning that it has a timeout & that timeout
    //   has elapsed,
    // that AtomicallyVersion is liable to be reaped, even if it is
    // the latest converged version.
} Atomically;

static void atomicallyVersionRetain(AtomicallyVersion* v) {
    int prev = atomic_fetch_add(&v->rc, 1);
    assert(prev > 0);
}
static void atomicallyVersionRelease(AtomicallyVersion* v) {
    int prev = atomic_fetch_sub(&v->rc, 1);
    assert(prev > 0);
    if (prev == 1) {
        free(v);
    }
}

typedef struct Db {
    // Memory pool used to allocate statements.
    Statement statementPool[65536]; // slot 0 is reserved.
    _Atomic uint16_t statementPoolNextIdx;

    // Memory pool used to allocate matches.
    Match matchPool[65536]; // slot 0 is reserved.
    _Atomic uint16_t matchPoolNextIdx;

    // Primary trie (index) used for queries.
    const Trie* _Atomic clauseToStatementRef;

    DbOnInsertFn onInsert;

    // One for each Hold key, which always stores the highest-version
    // held statement for that key. We keep this map so that we can
    // overwrite out-of-date Holds for a key as soon as a newer one
    // comes in, without having to actually emit and react to the
    // statement.
    Hold* holds; // stb_ds string hash map (keyed by Hold.key)
    Mutex holdsMutex;

    // One for each `atomically` key.
    Atomically atomicallys[256];
    // This Mutex guards the list but not the individual Atomically
    // structs.
    Mutex atomicallysMutex;
} Db;

////////////////////////////////////////////////////////////
// EdgeTo and ListOfEdgeTo:
////////////////////////////////////////////////////////////

ListOfEdgeTo* listOfEdgeToNew(size_t capacityEdges) {
    ListOfEdgeTo* ret = calloc(SIZEOF_LIST_OF_EDGE_TO(capacityEdges), 1);
    ret->capacityEdges = capacityEdges;
    ret->nEdges = 0;
    return ret;
}
static void listOfEdgeToDefragment(ListEdgeCheckerFn checker, void* checkerArg,
                                   ListOfEdgeTo** listPtr);
// Takes a double pointer to list because it may move the list to grow
// it (requiring replacement of the original pointer). checker is used
// to discard any edges that have been invalidated if we defragment
// (to prevent unlimited growth of the edge list).
void listOfEdgeToAdd(ListEdgeCheckerFn checker, void* checkerArg,
                     ListOfEdgeTo** listPtr, uint64_t to) {
    if ((*listPtr)->nEdges == (*listPtr)->capacityEdges) {
        // We've run out of edge slots at the end of the
        // list. Try defragmenting the list.
        listOfEdgeToDefragment(checker, checkerArg, listPtr);
        if ((*listPtr)->nEdges == (*listPtr)->capacityEdges) {
            // Still no slots? Grow the statement to
            // accommodate.
            (*listPtr)->capacityEdges = (*listPtr)->capacityEdges * 2;
            *listPtr = realloc(*listPtr, SIZEOF_LIST_OF_EDGE_TO((*listPtr)->capacityEdges));
        }
    }

    assert((*listPtr)->nEdges < (*listPtr)->capacityEdges);
    // There's a free slot at the end of the edgelist in
    // the statement. Use it.
    (*listPtr)->edges[(*listPtr)->nEdges++] = to;
}
static size_t listOfEdgeToRemove(ListOfEdgeTo* list, uint64_t to) {
    size_t remaining = 0;
    for (size_t i = 0; i < list->nEdges; i++) {
        if (list->edges[i] != to) {
            list->edges[remaining++] = list->edges[i];
        }
    }
    size_t removed = list->nEdges - remaining;
    list->nEdges = remaining;
    return removed;
}

// Given listPtr, moves all non-EMPTY edges to the front, then updates
// nEdges accordingly. Discards any edges for which checker(edge) is
// false.
//
// Defragmentation is necessary to prevent continual growth of
// the statement edgelist if you keep adding and removing
// edges on the same statement.
static void listOfEdgeToDefragment(ListEdgeCheckerFn checker, void* checkerArg,
                                   ListOfEdgeTo** listPtr) {
    // Copy all non-EMPTY edges into a new edgelist.
    ListOfEdgeTo* list = calloc(SIZEOF_LIST_OF_EDGE_TO((*listPtr)->capacityEdges), 1);
    size_t nEdges = 0;
    for (size_t i = 0; i < (*listPtr)->nEdges; i++) {
        uint64_t edge = (*listPtr)->edges[i];
        // Also validate edge (is it a valid match / statement?)
        if (edge != 0 && checker(checkerArg, edge)) {
            list->edges[nEdges++] = edge;
        }
    }
    list->nEdges = nEdges;
    list->capacityEdges = (*listPtr)->capacityEdges;

    free(*listPtr);
    *listPtr = list;
}

////////////////////////////////////////////////////////////
// Statement:
////////////////////////////////////////////////////////////

Statement* statementAcquire(Db* db, StatementRef ref) {
    if (statementRefIsNull(ref) || ref.idx >= sizeof(db->statementPool) / sizeof(db->statementPool[0])) {
        return NULL;
    }

    Statement* s = &db->statementPool[ref.idx];
    GenRc genRc = s->genRc;
    if (!genRc.alive && genRc.rc == 0) { return NULL; }

    if (genRcAcquire(&s->genRc, ref.gen)) {
        return s;
    }
    return NULL;
}
Statement* statementUnsafeGet(Db* db, StatementRef ref) {
    if (statementRefIsNull(ref) || ref.idx >= sizeof(db->statementPool) / sizeof(db->statementPool[0])) {
        return NULL;
    }

    Statement* stmt = &db->statementPool[ref.idx];
    GenRc genRc = stmt->genRc;
    return genRc.gen == ref.gen && genRc.rc > 0 ? stmt : NULL;
}

static void statementDestroy(Statement* stmt);
void statementRelease(Db* db, Statement* stmt) {
    if (genRcRelease(&stmt->genRc)) {
        statementDestroy(stmt);
    }
}

bool statementCheck(Db* db, StatementRef ref) {
    Statement* s = &db->statementPool[ref.idx];
    GenRc genRc = s->genRc;
    return ref.gen >= 0 && ref.gen == genRc.gen;
}

bool statementIsAlive(Db* db, StatementRef ref) {
    if (statementRefIsNull(ref) || ref.idx >= sizeof(db->statementPool) / sizeof(db->statementPool[0])) {
        return false;
    }

    GenRc genRc = db->statementPool[ref.idx].genRc;
    return genRc.alive && genRc.gen == ref.gen;
}

StatementRef statementRef(Db* db, Statement* stmt) {
    GenRc genRc = stmt->genRc;
    return (StatementRef) {
        .gen = genRc.gen,
        .idx = stmt - &db->statementPool[0]
    };
}

// Creates a new statement. Internal helper for the DB, not callable
// from the outside (they need to insert into the DB as a complete
// operation). Note: clause ownership transfers to the DB, which then
// becomes responsible for freeing it. 
static StatementRef statementNew(Db* db, Clause* clause,
                                 long keepMs, AtomicallyVersion* const* atomicallyVersions,
                                 int atomicallyVersionsCount,
                                 const char* sourceFileName,
                                 int sourceLineNumber) {
    StatementRef ret;
    Statement* stmt = NULL;

    // Look for a free statement slot to use:
    while (1) {
        int32_t idx = db->statementPoolNextIdx++;
        if (idx == 0) { continue; } // skip null statement
        stmt = &db->statementPool[idx];

        GenRc oldGenRc = stmt->genRc;
        if (oldGenRc.rc == 0 && !oldGenRc.alive && stmt->clause == NULL) {
            GenRc newGenRc = oldGenRc;
            newGenRc.alive = true;

            if (atomic_compare_exchange_weak(&stmt->genRc, &oldGenRc, newGenRc)) {
                ret = (StatementRef) { .gen = newGenRc.gen, .idx = idx };
                break;
            }
        }
    }

    // We should now have exclusive access to stmt, as its rc
    // is 0 and we were the ones who made it alive.

    atomic_store(&stmt->clause, clause);
    stmt->keepMs = keepMs;

    // inflightCount must start incremented so that no inherited
    // version reports convergence (inflightCount = 0)
    // before the first reaction is dispatched.
    stmt->atomicallyVersionsCount = atomicallyVersionsCount;
    stmt->atomicallyVersions = atomicallyVersionsCount == 0 ? NULL :
        malloc(sizeof(AtomicallyVersion*) * atomicallyVersionsCount);
    for (int i = 0; i < atomicallyVersionsCount; i++) {
        stmt->atomicallyVersions[i] = atomicallyVersions[i];
        atomicallyVersionRetain(atomicallyVersions[i]);
        dbAtomicallyVersionInflightIncr(atomicallyVersions[i]);
    }
    stmt->parentCount = 1;
    atomic_store(&stmt->queuedReactions, 0);
    stmt->keepRemovalPending = false;
    stmt->keepGeneration = 0;
    stmt->removing = false;
    pthread_mutex_init(&stmt->lifecycleMutex, NULL);

    destructorSetInit(&stmt->destructorSet);
    pthread_mutex_init(&stmt->destructorSetMutex, NULL);

    stmt->childMatches = listOfEdgeToNew(8);

    pthread_mutexattr_t mta;
    pthread_mutexattr_init(&mta);
    pthread_mutexattr_settype(&mta, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&stmt->childMatchesMutex, &mta);
    pthread_mutexattr_destroy(&mta);

    snprintf(stmt->sourceFileName, sizeof(stmt->sourceFileName),
             "%s", sourceFileName);
    stmt->sourceLineNumber = sourceLineNumber;

    return ret;
}

static void statementDestroy(Statement* stmt) {
    stmt->parentCount = 0;
    // They should have removed the children first.
    assert(stmt->childMatches == NULL);

    pthread_mutex_lock(&stmt->destructorSetMutex);
    destructorSetReleaseAll(&stmt->destructorSet);
    pthread_mutex_unlock(&stmt->destructorSetMutex);

    pthread_mutex_destroy(&stmt->lifecycleMutex);
    for (int i = 0; i < stmt->atomicallyVersionsCount; i++) {
        atomicallyVersionRelease(stmt->atomicallyVersions[i]);
    }
    free(stmt->atomicallyVersions);

    Clause* stmtClause = statementClause(stmt);
    // Marks this statement slot as being fully free and ready for
    // reuse.
    stmt->clause = NULL;

    /* TracyCFreeS(stmt, 4); */
    clauseFree(stmtClause);
}

Clause* statementClause(Statement* stmt) { return stmt->clause; }

AtomicallyVersion* const* statementAtomicallyVersions(Statement* stmt, int* count) {
    *count = stmt->atomicallyVersionsCount;
    return stmt->atomicallyVersions;
}
bool statementAtomicallyHasConverged(Statement* stmt) {
    for (int i = 0; i < stmt->atomicallyVersionsCount; i++) {
        if (!dbAtomicallyVersionHasConverged(stmt->atomicallyVersions[i])) return false;
    }
    return true;
}
int statementParentCount(Statement* stmt) {
    return stmt->parentCount;
}

char* statementSourceFileName(Statement* stmt) {
    return stmt->sourceFileName;
}
int statementSourceLineNumber(Statement* stmt) {
    return stmt->sourceLineNumber;
}

int statementIncompleteChildMatchesCount(Db* db, Statement* stmt) {
    int count = 0;

    pthread_mutex_lock(&stmt->childMatchesMutex);
    if (stmt->childMatches == NULL) { goto done; }
    for (size_t i = 0; i < stmt->childMatches->nEdges; i++) {
        MatchRef childRef = { .val = stmt->childMatches->edges[i] };
        Match* child = matchAcquire(db, childRef);
        if (child != NULL) {
            if (!child->isCompleted) { count++; }
            matchRelease(db, child);
        }
    }
 done:
    pthread_mutex_unlock(&stmt->childMatchesMutex);
    return count;
}

void statementQueuedReactionsIncr(Statement* stmt) {
    atomic_fetch_add(&stmt->queuedReactions, 1);
}
void statementQueuedReactionsDecr(Statement* stmt) {
    atomic_fetch_sub(&stmt->queuedReactions, 1);
}

static bool matchChecker(void* db, uint64_t ref) {
    return matchCheck((Db*) db, (MatchRef) { .val = ref });
}
// You must call this with the childMatchesMutex held.
static void statementAddChildMatch(Db* db, Statement* stmt, MatchRef child) {
    listOfEdgeToAdd(&matchChecker, db,
                    &stmt->childMatches, child.val);
}

void statementAddDestructor(Statement* stmt, Destructor* d) {
    pthread_mutex_lock(&stmt->destructorSetMutex);
    destructorSetAdd(&stmt->destructorSet, d);
    pthread_mutex_unlock(&stmt->destructorSetMutex);
}
static void releaseBundledDestructors(void* arg) {
    DestructorSet* snapshot = arg;
    destructorSetReleaseAll(snapshot);
    free(snapshot);
}

Destructor* destructorNewFromStatementDestructors(Statement** statements, int count) {
    DestructorSet* snapshot = malloc(sizeof(*snapshot));
    destructorSetInit(snapshot);
    for (int i = 0; i < count; i++) {
        Statement* source = statements[i];
        pthread_mutex_lock(&source->destructorSetMutex);
        destructorSetInherit(snapshot, &source->destructorSet);
        pthread_mutex_unlock(&source->destructorSetMutex);
    }
    return destructorNew(releaseBundledDestructors, snapshot);
}


// Fails to increment parentCount if the statement is already being
// removed. A kept statement with no current parents can be revived;
// doing so invalidates its pending keep timer.
bool statementTryIncrParentCount(Statement* stmt) {
    pthread_mutex_lock(&stmt->lifecycleMutex);

    bool canRevive = !stmt->removing &&
        (stmt->parentCount > 0 || stmt->keepRemovalPending);
    if (canRevive) {
        stmt->parentCount++;
        if (stmt->keepRemovalPending) {
            stmt->keepRemovalPending = false;
            stmt->keepGeneration++;
        }
    }

    pthread_mutex_unlock(&stmt->lifecycleMutex);
    return canRevive;
}

void statementDecrParentCountAndMaybeRemoveSelf(Db* db, Statement* stmt) {
    bool removeNow = false;
    bool scheduleKeepRemoval = false;
    uint64_t keepGeneration = 0;

    pthread_mutex_lock(&stmt->lifecycleMutex);
    // stmt cannot be removing already, because in that case, we've
    // already been called and parentCount is already 0. (so what
    // parent would be left to call us?)
    assert(!stmt->removing);
    assert(stmt->parentCount > 0);

    stmt->parentCount--;
    if (stmt->parentCount == 0) {
        if (stmt->keepMs > 0) {
            stmt->keepRemovalPending = true;
            keepGeneration = ++stmt->keepGeneration;
            scheduleKeepRemoval = true;
        } else {
            stmt->removing = true;
            removeNow = true;
        }
    }
    pthread_mutex_unlock(&stmt->lifecycleMutex);

    if (scheduleKeepRemoval) {
        sysmonScheduleRemoveAfter(statementRef(db, stmt), stmt->keepMs,
                                  keepGeneration);
    } else if (removeNow) {
        statementRemoveSelf(db, stmt, true);
    }
}

// Carry out a keep timer only if it still belongs to the same zero-parent
// lifecycle generation. Reviving a statement makes older timers no-ops.
void statementKeepExpired(Db* db, Statement* stmt, uint64_t keepGeneration) {
    bool removeNow = false;

    pthread_mutex_lock(&stmt->lifecycleMutex);
    if (!stmt->removing &&
        stmt->keepRemovalPending &&
        stmt->keepGeneration == keepGeneration &&
        stmt->parentCount == 0) {
        stmt->keepRemovalPending = false;
        stmt->removing = true;
        removeNow = true;
    }
    pthread_mutex_unlock(&stmt->lifecycleMutex);

    if (removeNow) {
        statementRemoveSelf(db, stmt, true);
    }
}

// Call statementRemoveSelf when ALL of the statement's parents
// (matches or other) are removed (parentCount has hit 0).
void statementRemoveSelf(Db* db, Statement* stmt, bool doDeindex) {
    assert(stmt->parentCount == 0);

    if (doDeindex) {
        uint64_t results[100]; int resultsCount;
        epochBegin();

        const Trie* oldClauseToStatementRef;
        const Trie* newClauseToStatementRef;
        do {
            epochReset();
            oldClauseToStatementRef = db->clauseToStatementRef;
            newClauseToStatementRef =
                trieRemove(db->clauseToStatementRef,
                           epochAlloc, epochFree,
                           stmt->clause,
                           (uint64_t*) results, sizeof(results)/sizeof(results[0]),
                           &resultsCount);
            if (newClauseToStatementRef == oldClauseToStatementRef) {
                break;
            }
        } while (!atomic_compare_exchange_weak(&db->clauseToStatementRef,
                                               &oldClauseToStatementRef,
                                               newClauseToStatementRef));
        epochEnd();
    }

    /* printf("reactToRemovedStatement: s%d:%d (%s)\n", stmt - &db->statementPool[0], stmt->gen, */
    /*        clauseToString(stmt->clause)); */
    pthread_mutex_lock(&stmt->childMatchesMutex);
    ListOfEdgeTo* childMatches = stmt->childMatches;
    assert(childMatches != NULL);
    // Guarantees that no further matches can be added (we would be
    // unable to remove those).
    stmt->childMatches = NULL;
    genRcMarkAsDead(&stmt->genRc);
    pthread_mutex_unlock(&stmt->childMatchesMutex);

    for (size_t i = 0; i < childMatches->nEdges; i++) {
        MatchRef childRef = { .val = childMatches->edges[i] };
        Match* child = matchAcquire(db, childRef);
        if (child != NULL) {
            // The removal of _any_ of a Match's statement parents
            // means the removal of that Match.
            matchRemoveSelf(db, child);
            matchRelease(db, child);
        }
    }
    free(childMatches);
}

////////////////////////////////////////////////////////////
// Match:
////////////////////////////////////////////////////////////

Match* matchAcquire(Db* db, MatchRef ref) {
    if (ref.idx == 0) { return NULL; }

    Match* m = &db->matchPool[ref.idx];
    if (genRcAcquire(&m->genRc, ref.gen)) {
        return m;
    } else {
        return NULL;
    }
}
static void matchDestroy(Match* match);
void matchRelease(Db* db, Match* match) {
    if (genRcRelease(&match->genRc)) {
        matchDestroy(match);
    }
}

bool matchCheck(Db* db, MatchRef ref) {
    Match* m = &db->matchPool[ref.idx];
    GenRc genRc = m->genRc;
    return ref.gen >= 0 && ref.gen == genRc.gen;
}

MatchRef matchRef(Db* db, Match* match) {
    GenRc genRc = match->genRc;
    return (MatchRef) {
        .gen = genRc.gen,
        .idx = match - &db->matchPool[0]
    };
}

static MatchRef matchNew(Db* db, int workerThreadIndex) {
    MatchRef ret;
    Match* match = NULL;

    // Look for a free match slot to use:
    while (1) {
        int32_t idx = db->matchPoolNextIdx++;
        if (idx == 0) { continue; } // skip null match
        match = &db->matchPool[idx];

        GenRc oldGenRc = match->genRc;
        if (oldGenRc.rc == 0 && !oldGenRc.alive &&
            atomic_load_explicit(&match->childStatements, memory_order_acquire) == NULL) {
            GenRc newGenRc = oldGenRc;
            newGenRc.alive = true;

            if (atomic_compare_exchange_weak(&match->genRc, &oldGenRc, newGenRc)) {
                ret = (MatchRef) { .gen = newGenRc.gen, .idx = idx };
                break;
            }
        }
    }

    // We should have exclusive access to match right now.

    atomic_store_explicit(&match->childStatements, listOfEdgeToNew(8), memory_order_relaxed);
    match->parentWasRemoved = false;

    pthread_mutexattr_t mta;
    pthread_mutexattr_init(&mta);
    pthread_mutexattr_settype(&mta, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&match->childStatementsMutex, &mta);
    pthread_mutexattr_destroy(&mta);

    match->atomicallyVersions = NULL;
    match->atomicallyVersionsCount = 0;
    match->pinnedAtomicallyVersion = NULL;
    match->workerThreadIndex = workerThreadIndex;
    match->isCompleted = false;

    destructorSetInit(&match->destructorSet);
    pthread_mutex_init(&match->destructorSetMutex, NULL);

    return ret;
}

static void matchDestroy(Match* match) {
    assert(atomic_load_explicit(&match->childStatements, memory_order_relaxed)
           == CHILD_STATEMENTS_REMOVING);

    // Fire any destructors.
    pthread_mutex_lock(&match->destructorSetMutex);
    destructorSetReleaseAll(&match->destructorSet);
    pthread_mutex_unlock(&match->destructorSetMutex);

    for (int i = 0; i < match->atomicallyVersionsCount; i++) {
        atomicallyVersionRelease(match->atomicallyVersions[i]);
    }
    free(match->atomicallyVersions);

    // Release store: synchronizes with matchNew's acquire load so that
    // all writes above are visible before the slot is reused.
    atomic_store_explicit(&match->childStatements, NULL, memory_order_release);
}

AtomicallyVersion* const* matchAtomicallyVersions(Match* m, int* count) {
    *count = m->atomicallyVersionsCount;
    return m->atomicallyVersions;
}

static bool statementChecker(void* db, uint64_t ref) {
    return statementCheck((Db*) db, (StatementRef) { .val = ref });
}
// You must call this with the childStatementsMutex held.
static void matchAddChildStatement(Db* db, Match* match, StatementRef child) {
    ListOfEdgeTo* list = atomic_load_explicit(&match->childStatements, memory_order_relaxed);
    listOfEdgeToAdd(statementChecker, db, &list, child.val);
    atomic_store_explicit(&match->childStatements, list, memory_order_relaxed);
}

bool matchRetractStatement(Db* db, Match* match, StatementRef ref) {
    if (match == NULL) { return false; }

    // Claim the child edges before releasing them, so match teardown
    // cannot release the same ownership a second time.
    pthread_mutex_lock(&match->childStatementsMutex);
    ListOfEdgeTo* children = atomic_load_explicit(&match->childStatements, memory_order_relaxed);
    size_t removed = children == NULL || children == CHILD_STATEMENTS_REMOVING
        ? 0 : listOfEdgeToRemove(children, ref.val);
    pthread_mutex_unlock(&match->childStatementsMutex);

    if (removed == 0) { return false; }

    Statement* stmt = statementAcquire(db, ref);
    if (stmt != NULL) {
        for (size_t i = 0; i < removed; i++) {
            statementDecrParentCountAndMaybeRemoveSelf(db, stmt);
        }
        statementRelease(db, stmt);
    }
    return true;
}
void matchAddDestructor(Match* m, Destructor* d) {
    pthread_mutex_lock(&m->destructorSetMutex);
    destructorSetAdd(&m->destructorSet, d);
    pthread_mutex_unlock(&m->destructorSetMutex);
}
void matchInheritStatementDestructors(Match* match, Statement* stmt) {
    pthread_mutex_lock(&stmt->destructorSetMutex);
    pthread_mutex_lock(&match->destructorSetMutex);
    destructorSetInherit(&match->destructorSet, &stmt->destructorSet);
    pthread_mutex_unlock(&match->destructorSetMutex);
    pthread_mutex_unlock(&stmt->destructorSetMutex);
}

bool matchIsAlive(Match* match) {
    GenRc state = match->genRc;
    return state.alive;
}

void matchCompleted(Match* match) {
    match->isCompleted = true;
}
// Call matchRemoveSelf when ANY of the match's parent statements is
// removed.
//
void matchRemoveSelf(Db* db, Match* match) {
    /* assert(match > &db->matchPool[0] && match < &db->matchPool[65536]); */
    AtomicallyVersion* version = atomic_load(&match->pinnedAtomicallyVersion);
    if (version != NULL) {
        // Version objects outlive their roots. Record the first removal,
        // without extending the grace period when another parent is removed.
        int64_t expected = 0;
        atomic_compare_exchange_strong(&version->parentRemovedTime, &expected,
                                        timestamp_get(CLOCK_MONOTONIC));
        match->parentWasRemoved = true;
        if (atomic_load(&match->pinnedAtomicallyVersion) != NULL) {
            return;
        }
        // The reaper cleared the pin between our two loads. Exactly one of
        // us must claim removal.
        if (!atomic_exchange(&match->parentWasRemoved, false)) {
            return;
        }
    }

    // Walk through each child statement and remove this match as a
    // parent of that statement.
    pthread_mutex_lock(&match->childStatementsMutex);
    ListOfEdgeTo* childStatements = atomic_load_explicit(&match->childStatements, memory_order_relaxed);
    if (childStatements == NULL || childStatements == CHILD_STATEMENTS_REMOVING) {
        // Someone else has done / is doing removal. Abort.
        pthread_mutex_unlock(&match->childStatementsMutex);
        return;
    }
    // This blocks further child statements from being added to this
    // match (if they were added, then we wouldn't be able to remove
    // them).
    atomic_store_explicit(&match->childStatements, CHILD_STATEMENTS_REMOVING, memory_order_relaxed);
    genRcMarkAsDead(&match->genRc);
    pthread_mutex_unlock(&match->childStatementsMutex);

    for (size_t i = 0; i < childStatements->nEdges; i++) {
        StatementRef childRef = { .val = childStatements->edges[i] };
        Statement* child = statementAcquire(db, childRef);
        if (child != NULL) {
            statementDecrParentCountAndMaybeRemoveSelf(db, child);
            statementRelease(db, child);
        }
    }
    free(childStatements);

    if (!match->isCompleted) {
        workerRequestCancellation(match->workerThreadIndex, matchRef(db, match));
    }
}

////////////////////////////////////////////////////////////
// Database:
////////////////////////////////////////////////////////////

Db* dbNew() {
    Db* ret = calloc(sizeof(Db), 1);

    ret->statementPool[0].genRc = (GenRc) { .gen = -1, .rc = 0 };
    ret->statementPoolNextIdx = 1;

    ret->matchPool[0].genRc = (GenRc) { .gen = -1, .rc = 0 };
    ret->matchPoolNextIdx = 1;

    ret->clauseToStatementRef = trieNew();

    sh_new_arena(ret->holds);
    mutexInit(&ret->holdsMutex);

    mutexInit(&ret->atomicallysMutex);

    return ret;
}

// Used by trie-graph.folk. Avoid if you can.
void dbLockClauseToStatementRef(Db* db) {
    epochBegin();
}
const Trie* dbGetClauseToStatementRef(Db* db) {
    return db->clauseToStatementRef;
}
void dbUnlockClauseToStatementRef(Db* db) {
    epochEnd();
}

void dbSetOnInsertCallback(Db* db, DbOnInsertFn onInsert) {
    db->onInsert = onInsert;
}

// Query
ResultSet* dbQueryTrie(const Trie* trie, Clause* pattern) {
    ResultSet *resultSet;
    size_t maxResults = 500;
    do {
        resultSet = malloc(SIZEOF_RESULTSET(maxResults));

        resultSet->nResults =
            trieLookup(trie, pattern,
                       (uint64_t*) resultSet->results, maxResults);

        if (resultSet->nResults < maxResults) {
            break;
        }

        maxResults *= 2;
        if (maxResults > 10 * 1000) {
            fprintf(stderr, "dbQuery: Too many results for query (%s)\n",
                    clauseToString(pattern));
            exit(1);
        }
        free(resultSet);
    } while (true);

    return resultSet;
}

ResultSet* dbQuery(Db* db, Clause* pattern) {
    epochBegin();
    ResultSet* resultSet = dbQueryTrie(db->clauseToStatementRef, pattern);
    epochEnd();
    return resultSet;
}

Atomically* dbGetOrCreateAtomically(Db* db, const char* key, int64_t timeout) {
    mutexLock(&db->atomicallysMutex);

    Atomically* atomically = NULL;
    for (unsigned long i = 0; i < sizeof(db->atomicallys)/sizeof(db->atomicallys[0]); i++) {
        if (db->atomicallys[i].key != NULL &&
            strcmp(db->atomicallys[i].key, key) == 0) {

            atomically = &db->atomicallys[i];
            break;
        }
    }
    if (atomically == NULL) {
        for (unsigned long i = 0; i < sizeof(db->atomicallys)/sizeof(db->atomicallys[0]); i++) {
            if (db->atomicallys[i].key == NULL) {
                atomically = &db->atomicallys[i];
                atomically->key = strdup(key);
                atomically->nextNumber = 0;
                atomically->allVersions = NULL;
                atomically->latestConvergedNumber = -1;
                break;
            }
        }
    }
    if (atomically == NULL) {
        fprintf(stderr, "dbGetOrCreateAtomicallyByKey: Ran out of Atomically slots\n");
        exit(1);
    }
    atomically->timeout = timeout;
    mutexUnlock(&db->atomicallysMutex);
    return atomically;
}

// Called with the root's parent locks held, before linking the root to them.
static AtomicallyVersion* dbFreshAtomicallyVersion(Db* db, Atomically* atomically,
                                                  MatchRef rootMatchRef) {
    AtomicallyVersion* atomicallyVersion = malloc(sizeof(AtomicallyVersion));
    atomicallyVersion->atomically = atomically;

    // 1 ref for atomically->allVersions, 1 ref returned for rootMatch->atomicallyVersions.
    atomic_init(&atomicallyVersion->rc, 2);

    atomicallyVersion->number = atomically->nextNumber++;
    // An AtomicallyVersion starts unconverged (inflightCount > 0).
    // The caller owns this inflightCount = 1; it must decr when
    // finished. Downstream queued reactions and matches will in turn
    // do their own matching incr and decr on inflightCount.
    atomicallyVersion->inflightCount = 1;
    atomicallyVersion->hasConverged = false;
    atomicallyVersion->parentRemovedTime = 0;
    atomicallyVersion->rootMatch = matchAcquire(db, rootMatchRef);
    assert(atomicallyVersion->rootMatch != NULL);
    atomicallyVersion->rootMatch->pinnedAtomicallyVersion = atomicallyVersion;

    // Add this version to atomically->allVersions list
    AtomicallyVersionList* newNode = malloc(sizeof(AtomicallyVersionList));
    newNode->version = atomicallyVersion;

    AtomicallyVersionList* oldList;
    do {
        oldList = atomically->allVersions;
        newNode->next = oldList;
    } while (!atomic_compare_exchange_weak(&atomically->allVersions,
                                           &oldList,
                                           newNode));

    return atomicallyVersion;
}
static void dbAtomicallyReapAllVersions(Db* db, Atomically* atomically,
                                        AtomicallyVersion* newlyConvergedVersion,
                                        int64_t now) {
    // Swap out the entire list atomically, then process it after the
    // CAS loop.
    AtomicallyVersionList* allVersions;
    do {
        allVersions = atomically->allVersions;
    } while (!atomic_compare_exchange_weak(&atomically->allVersions,
                                           &allVersions,
                                           NULL));

    // Now we have exclusive ownership of allVersions. Process it to
    // separate old versions.
    AtomicallyVersionList* newList = NULL;
    AtomicallyVersionList* x = allVersions;
    while (x != NULL) {
        AtomicallyVersionList* next = x->next;
        int64_t removedAt = x->version == NULL ? 0 : x->version->parentRemovedTime;
        if (x->version != NULL &&
            (newlyConvergedVersion == NULL ||
             x->version->number < newlyConvergedVersion->number) &&
            (now == 0 || (x->version->inflightCount == 0 &&
                          removedAt != 0 && now - removedAt > atomically->timeout))) {
            // Old version - clear and free it
            AtomicallyVersion* version = x->version;
            Match* rootMatch = version->rootMatch;
            version->rootMatch = NULL;
            if (rootMatch != NULL) {
                atomic_store(&rootMatch->pinnedAtomicallyVersion, NULL);
                if (atomic_exchange(&rootMatch->parentWasRemoved, false)) {
                    matchRemoveSelf(db, rootMatch);
                }
                matchRelease(db, rootMatch);
            }
            free(x);
            atomicallyVersionRelease(version);
        } else {
            // Keep this version - add to new list
            x->next = newList;
            newList = x;
        }
        x = next;
    }

    // Write back the filtered list. We need to handle
    // concurrently-added versions. Find the tail of newList once,
    // then use CAS loop to atomically append.
    if (newList != NULL) {
        // Find the end of newList (which was built in reverse order)
        AtomicallyVersionList* tail = newList;
        while (tail->next != NULL) {
            tail = tail->next;
        }

        // CAS loop to atomically set tail->next and update allVersions
        AtomicallyVersionList* expected;
        do {
            expected = atomically->allVersions;
            tail->next = expected;  // Point tail to current head
        } while (!atomic_compare_exchange_weak(&atomically->allVersions,
                                               &expected,
                                               newList));
    }
    // Note: If newList is NULL (all versions were reaped), we
    // don't write anything back.  Concurrently-added versions
    // remain in allVersions and will be handled on next
    // convergence.
}
void dbGarbageCollectAtomicallys(Db* db, int64_t now) {
    mutexLock(&db->atomicallysMutex);
    for (int i = 0; i < sizeof(db->atomicallys)/sizeof(db->atomicallys[0]); i++) {
        if (db->atomicallys[i].key != NULL &&
            db->atomicallys[i].timeout > 0) {

            dbAtomicallyReapAllVersions(db, &db->atomicallys[i], NULL, now);
        }
    }
    mutexUnlock(&db->atomicallysMutex);
}

bool dbAtomicallyVersionHasConverged(AtomicallyVersion* atomicallyVersion) {
    return atomicallyVersion->hasConverged;
}
int dbAtomicallyVersionInflightCount(AtomicallyVersion* atomicallyVersion) {
    /* printf("%p -- inflight count %d\n", atomicallyVersion, atomicallyVersion->inflightCount); */
    return atomicallyVersion->inflightCount;
}
int dbAtomicallyVersionNumber(AtomicallyVersion* atomicallyVersion) {
    return atomicallyVersion->number;
}
const char* dbAtomicallyVersionKey(AtomicallyVersion* atomicallyVersion) {
    return atomicallyVersion->atomically->key;
}
void dbInflightIncr(Statement* stmt) {
    if (stmt == NULL) return;
    for (int i = 0; i < stmt->atomicallyVersionsCount; i++) {
        dbAtomicallyVersionInflightIncr(stmt->atomicallyVersions[i]);
    }
}
void dbInflightDecr(Db* db, Statement* stmt) {
    if (stmt == NULL) return;
    for (int i = 0; i < stmt->atomicallyVersionsCount; i++) {
        dbAtomicallyVersionInflightDecr(db, stmt->atomicallyVersions[i]);
    }
}
void dbAtomicallyVersionInflightIncr(AtomicallyVersion* atomicallyVersion) {
    atomicallyVersion->inflightCount++;
    /* printf("dbAtomicallyVersionInflightIncr %p -> %d\n", */
    /*        atomicallyVersion, */
    /*        atomicallyVersion->inflightCount); */
}
void dbAtomicallyVersionInflightDecr(Db* db, AtomicallyVersion* atomicallyVersion) {
    if (--atomicallyVersion->inflightCount == 0 && !atomic_exchange(&atomicallyVersion->hasConverged, true)) {
        Atomically* atomically = atomicallyVersion->atomically;
        atomic_store(&atomically->latestConvergedNumber, atomicallyVersion->number);
        dbAtomicallyReapAllVersions(db, atomically, atomicallyVersion, 0);
    }
    /* printf("dbAtomicallyVersionInflightDecr %p -> %d\n", */
    /*        atomicallyVersion, */
    /*        atomicallyVersion->inflightCount); */
}

// parentMatch is allowed to be NULL (meaning that no parent match is
// specified; the statement impulse comes directly from Assert! or
// Hold!). If parentMatch is not NULL, then you need to have
// (obviously) acquired the match _and_ to be holding its
// childStatementsMutex when you call this function.
static bool tryReuseStatement(Db* db, Statement* stmt, Match* parentMatch) {
    if (parentMatch != NULL) {
        // TODO: Update the sourceFileName and sourceLineNumber of the
        // stmt to reflect this new parent? (this isn't quite correct
        // either but better than nothing)

        if (!statementTryIncrParentCount(stmt)) {
            // We still want to insert/reuse the statement, but this
            // one is on the way out, so tell the caller to retry.
            return false;
        }

        matchAddChildStatement(db, parentMatch, statementRef(db, stmt));
        return true;
    }

    if (!statementTryIncrParentCount(stmt)) {
        return false;
    } else {
        return true;
    }
}

// Inserts a new statement with clause `clause` & returns an acquired
// pointer to that newly created statement & sets
// outReusedStatementRef to a null ref, UNLESS:
// 
//   - a statement is already present with that clause, in which case
//     we increment that statement's parent count & return a null ref
//     & set outReusedStatementRef to the already-present statement
//
//   - parentMatchRef has been invalidated, or its parentMatch has
//     childStatements invalidated, in which case we do nothing &
//     return a null ref & set outReusedStatementRef to a null ref
//     (because the whole situation has been invalidated)
// 
// (both of these mean that the caller shouldn't trigger a reaction,
// since no new statement is being created).
//
// Takes ownership of `clause` (i.e., you can't touch clause at the
// caller after calling this!).
Statement* dbInsertOrReuseStatement(Db* db, Clause* clause,
                                    long keepMs, AtomicallyVersion* const* atomicallyVersions,
                                    int atomicallyVersionsCount,
                                    const char* sourceFileName, int sourceLineNumber,
                                    MatchRef parentMatchRef, Destructor* destructor, Match* inheritDestructorsFromMatch,
                                    StatementRef* outReusedStatementRef) {
#define setReusedStatementRef(_ref) \
    if (outReusedStatementRef != NULL) { \
        *outReusedStatementRef = (_ref); \
    }

    Match* parentMatch = NULL;
    if (!matchRefIsNull(parentMatchRef)) {
        // Need to set up parent match.
        parentMatch = matchAcquire(db, parentMatchRef);
        if (parentMatch == NULL) {
            setReusedStatementRef(STATEMENT_REF_NULL);

            /* fprintf(stderr, "parentMatch == NULL; aborted Say (%s)\n", clauseToString(clause)); */
            clauseFree(clause);
            return NULL; // Abort!
        }

        pthread_mutex_lock(&parentMatch->childStatementsMutex);
        ListOfEdgeTo* cs = atomic_load_explicit(&parentMatch->childStatements, memory_order_relaxed);
        if (cs == NULL || cs == CHILD_STATEMENTS_REMOVING) {
            pthread_mutex_unlock(&parentMatch->childStatementsMutex);
            matchRelease(db, parentMatch);

            setReusedStatementRef(STATEMENT_REF_NULL);

            /* fprintf(stderr, "parentMatch->childStatements == NULL (%p); aborted Say (%s)\n", */
            /*         parentMatch, */
            /*         clauseToString(clause)); */
            clauseFree(clause);
            return NULL; // Abort!
        }

        // Given that we have a parent match, if we've reached this
        // point, we now have a guarantee that the parentMatch is
        // acquired and we hold its childStatementsMutex and can add
        // to its childStatements list.
    }

    // We'll provisionally create a new statement to add.
    // 
    // Also transfers ownership of `clause` to the DB.
    StatementRef ref = statementNew(db, clause,
                                    keepMs, atomicallyVersions, atomicallyVersionsCount,
                                    sourceFileName, sourceLineNumber);

    // Inherit destructors BEFORE publishing the statement in the
    // trie. If you inherit the destructors too late, there's a
    // possibility that the statement triggers a match immediately
    // while its destructor set is still empty. Then that whole
    // descendant subgraph might operate on the data (from the
    // statement) unsafely without destructor refcounting/protection,
    // leading to use-after-free risk.
    Statement* provisional = statementAcquire(db, ref);
    if (destructor != NULL) {
        statementAddDestructor(provisional, destructor);
    }
    if (parentMatch != NULL) {
        pthread_mutex_lock(&parentMatch->destructorSetMutex);
        destructorSetInherit(&provisional->destructorSet,
                             &parentMatch->destructorSet);
        pthread_mutex_unlock(&parentMatch->destructorSetMutex);
    }
    if (inheritDestructorsFromMatch != NULL && inheritDestructorsFromMatch != parentMatch) {
        // Holds outlive their producing match, so the producing match
        // isn't a proper `parentMatch` and gets this separate
        // `inheritDestructorsFromMatch` parameter, because captured
        // pointers must retain the same resource ownership as
        // ordinary child statements, so we still want destructor
        // inheritance here.
        pthread_mutex_lock(&inheritDestructorsFromMatch->destructorSetMutex);
        destructorSetInherit(&provisional->destructorSet,
                             &inheritDestructorsFromMatch->destructorSet);
        pthread_mutex_unlock(&inheritDestructorsFromMatch->destructorSetMutex);
    }
    statementRelease(db, provisional);

    // Now try to add to the trie: the trieAdd operation will
    // atomically detect if the clause is already present.
    epochBegin();
    const Trie* oldClauseToStatementRef;
    const Trie* newClauseToStatementRef;
    do {
        epochReset();
        oldClauseToStatementRef = db->clauseToStatementRef;
        newClauseToStatementRef = trieAdd(oldClauseToStatementRef,
                                          epochAlloc, epochFree,
                                          clause, ref.val);

        if (newClauseToStatementRef == oldClauseToStatementRef) {
            // The statement is possibly already present in the db --
            // trieAdd reported that it did not add anything -- so we
            // should try to reuse the existing statement.
            StatementRef existingRefs[10];
            int existingRefsCount = 
                trieLookupLiteral(oldClauseToStatementRef, clause,
                                  (uint64_t*)existingRefs,
                                  sizeof(existingRefs)/sizeof(existingRefs[0]));
            Statement* stmt;
            if (existingRefsCount == 1 && (stmt = statementAcquire(db, existingRefs[0]))) {
                // This is sort of the expected case. The statement is
                // indeed already present in the db, and we've been
                // able to acquire it.
                //
                // TODO: Warn if keepMs differs between existing and
                // newly-proposed statement?
                if (tryReuseStatement(db, stmt, parentMatch)) {
                    // TODO: Add the new destructor passed in?
                    if (parentMatch != NULL) {
                        pthread_mutex_lock(&parentMatch->destructorSetMutex);
                        pthread_mutex_lock(&stmt->destructorSetMutex);
                        destructorSetInherit(&stmt->destructorSet,
                                             &parentMatch->destructorSet);
                        pthread_mutex_unlock(&stmt->destructorSetMutex);
                        pthread_mutex_unlock(&parentMatch->destructorSetMutex);
                    }

                    statementRelease(db, stmt);

                    epochReset();
                    epochEnd();

                    // Free the new statement `ref` that we created,
                    // since we won't be using it.
                    Statement* newStmt = statementAcquire(db, ref);
                    pthread_mutex_lock(&newStmt->lifecycleMutex);
                    newStmt->parentCount = 0;
                    newStmt->removing = true;
                    pthread_mutex_unlock(&newStmt->lifecycleMutex);
                    // statementNew() charged this provisional statement to
                    // every inherited version. Since reuse means it will never be
                    // returned to Say(), discharge that inflight obligation
                    // here before destroying it.
                    dbInflightDecr(db, newStmt);
                    statementRemoveSelf(db, newStmt, false);
                    statementRelease(db, newStmt);

                    if (parentMatch != NULL) { 
                        pthread_mutex_unlock(&parentMatch->childStatementsMutex);

                        matchRelease(db, parentMatch);
                    }

                    setReusedStatementRef(existingRefs[0]);
                    return NULL;
                } else {
                    // Reuse failed, but not for operation-aborting
                    // reasons -- we just need to actually make the
                    // new statement, probably.
                    statementRelease(db, stmt);
                    continue; // Retry.
                }

            } else if (existingRefsCount > 1) {
                // The database invariant has been violated.
                fprintf(stderr, "dbInsertOrReuseStatement: FATAL: "
                        "More than 1 statement with same clause.\n");
                exit(1);
            } else {
                // Something changed and now that duplicate statement
                // is gone (existingRefsCount == 0 or acquire
                // failed). Let's start over and try to add again.
                continue;
            }
        }

        // Note: continue statements from reuse logic above jump here
    } while (newClauseToStatementRef == oldClauseToStatementRef ||
             !atomic_compare_exchange_weak(&db->clauseToStatementRef,
                                           &oldClauseToStatementRef,
                                           newClauseToStatementRef));

    Statement* newStmt = statementAcquire(db, ref);
    assert(newStmt != NULL);

    // OK, we've made a new statement. trieAdd added the statement to
    // the db and we committed the new db.
    if (parentMatch != NULL) {
        matchAddChildStatement(db, parentMatch, ref);

        pthread_mutex_unlock(&parentMatch->childStatementsMutex);
        matchRelease(db, parentMatch);
    }

    // Still inside the epoch, so oldClauseToStatementRef remains valid
    // and immutable for reaction discovery.
    if (db->onInsert != NULL) {
        db->onInsert(ref, oldClauseToStatementRef);
    }
    epochEnd();

    setReusedStatementRef(STATEMENT_REF_NULL);
    return newStmt;

#undef setReusedStatementRef
}

Match* dbInsertMatch(Db* db, int nParents, StatementRef parents[],
                     Atomically* freshAtomically,
                     int workerThreadIndex) {
    MatchRef ref = matchNew(db, workerThreadIndex);
    Match* match = matchAcquire(db, ref);
    assert(match != NULL);

    // All parents need to be valid and need to have locked
    // childMatches before we insert the match. Otherwise, abort.
    bool failed = false;

    Statement* parentStatements[nParents];
    memset(parentStatements, 0, sizeof(parentStatements));
    for (int i = 0; i < nParents; i++) {
        parentStatements[i] = statementAcquire(db, parents[i]);
        if (parentStatements[i] == NULL) {
            failed = true; goto done;
        }

        pthread_mutex_lock(&parentStatements[i]->childMatchesMutex);
        if (parentStatements[i]->childMatches == NULL) {
            failed = true; goto done;
        }
    }

    // We have now acquired all parent statements and are holding
    // their childMatchesMutexes, and none have childMatches == NULL.

    // Establish ownership before a parent can remove this match. The
    // caller resolved the Atomically already, so we don't take
    // atomicallysMutex here -- we need to keep lock ordering
    // consistent, and the timeout reaper takes atomicallysMutex
    // before taking childMatchesMutexes.
    int capacity = freshAtomically != NULL ? 1 : 0;
    if (freshAtomically == NULL) {
        for (int i = 0; i < nParents; i++) {
            capacity += parentStatements[i]->atomicallyVersionsCount;
        }
    }
    AtomicallyVersion** versions = capacity == 0 ? NULL :
        malloc(sizeof(AtomicallyVersion*) * capacity);
    int count = 0;
    if (freshAtomically == NULL) {
        for (int i = 0; i < nParents; i++) {
            Statement* parent = parentStatements[i];
            for (int j = 0; j < parent->atomicallyVersionsCount; j++) {
                AtomicallyVersion* version = parent->atomicallyVersions[j];
                bool present = false;
                for (int k = 0; k < count; k++) {
                    if (versions[k] == version) { present = true; break; }
                }
                if (!present) {
                    versions[count++] = version;
                    atomicallyVersionRetain(version);
                    dbAtomicallyVersionInflightIncr(version);
                }
            }
        }
    }
    if (freshAtomically != NULL) {
        versions[count++] = dbFreshAtomicallyVersion(db, freshAtomically, ref);
    }
    match->atomicallyVersionsCount = count;
    match->atomicallyVersions = count == capacity ? versions :
        realloc(versions, sizeof(AtomicallyVersion*) * count);

    // Now we can do the actual insertion.
    for (int i = 0; i < nParents; i++) {
        statementAddChildMatch(db, parentStatements[i], ref);

        // We should also inherit all destructors from each parent
        // statement.
        pthread_mutex_lock(&parentStatements[i]->destructorSetMutex);
        pthread_mutex_lock(&match->destructorSetMutex);
        destructorSetInherit(&match->destructorSet,
                             &parentStatements[i]->destructorSet);
        pthread_mutex_unlock(&match->destructorSetMutex);
        pthread_mutex_unlock(&parentStatements[i]->destructorSetMutex);
    }

done:
    for (int i = nParents - 1; i >= 0; i--) {
        if (parentStatements[i] == NULL) {
            continue;
        }
        pthread_mutex_unlock(&parentStatements[i]->childMatchesMutex);
        statementRelease(db, parentStatements[i]);
    }

    if (failed) {
        matchRemoveSelf(db, match);
        matchRelease(db, match);
        return NULL;
    } else {
        return match;
    }
}

void dbRetractStatements(Db* db, Clause* pattern) {
    StatementRef results[500];
    size_t maxResults = sizeof(results)/sizeof(results[0]);

    // TODO: Should we accept a StatementRef and enforce that is what
    // gets removed?
    epochBegin();
    size_t nResults = trieLookup(db->clauseToStatementRef, pattern,
                                 (uint64_t*) results, maxResults);
    epochEnd();

    if (nResults == maxResults) {
        // TODO: Try again with a larger maxResults?
        fprintf(stderr, "dbQuery: Hit max results\n"); exit(1);
    }

    for (size_t i = 0; i < nResults; i++) {
        Statement* stmt = statementAcquire(db, results[i]);

        statementDecrParentCountAndMaybeRemoveSelf(db, stmt);
        statementRelease(db, stmt);
    }
}

// Takes ownership of `clause`.
Statement* dbHoldStatement(Db* db,
                           const char* key, double version,
                           Clause* clause, long keepMs,
                           const char* sourceFileName, int sourceLineNumber,
                           Destructor* destructor, Match* inheritDestructorsFromMatch,
                           StatementRef* outOldStatement) {
    if (outOldStatement) { *outOldStatement = STATEMENT_REF_NULL; }

    mutexLock(&db->holdsMutex);

    Hold* hold = shgetp_null(db->holds, key);
    if (hold == NULL) {
        Hold newHold = { .key = (char*)key, .version = -1, .statement = STATEMENT_REF_NULL };
        shputs(db->holds, newHold);
        hold = shgetp_null(db->holds, key);
    }

    if (version < 0) {
        version = hold->version + 1;
    }
    if (version > hold->version) {
        StatementRef oldStmt = hold->statement;
        // TODO: Should we accept a StatementRef and enforce that
        // is what gets removed?
        Statement* oldStmtPtr = statementAcquire(db, oldStmt);
        if (oldStmtPtr && clauseIsEqual(clause, statementClause(oldStmtPtr))) {
            // A newer snapshot confirming the same value still supersedes
            // older snapshots that may be waiting to publish a different value.
            hold->version = version;
            statementRelease(db, oldStmtPtr);
            mutexUnlock(&db->holdsMutex);
            clauseFree(clause);
            return NULL;
        }

        Statement* newStmt = NULL;
        if (clause->nTerms > 0) {
            hold->version = version;

            StatementRef reusedStatementRef;
            newStmt = dbInsertOrReuseStatement(db, clause, keepMs, NULL, 0,
                                               sourceFileName, sourceLineNumber,
                                               MATCH_REF_NULL, destructor, inheritDestructorsFromMatch,
                                               &reusedStatementRef);
            if (newStmt != NULL) {
                hold->statement = statementRef(db, newStmt);
            } else if (!statementRefIsNull(reusedStatementRef)) {
                hold->statement = reusedStatementRef;
            } else {
                fprintf(stderr, "dbHoldStatement: ERROR: Ref neither reused nor created\n");
                exit(1);
            }
        } else {
            clauseFree(clause);
            shdel(db->holds, key);
            hold = NULL;
        }


        if (oldStmtPtr) {
            // We deindex (trieRemove) the old statement immediately,
            // but we leave it to the caller to actually destroy the
            // statement itself (and therefore remove all its
            // children).
            epochBegin();

            uint64_t results[10]; int resultsCount;

            const Trie* oldClauseToStatementRef;
            const Trie* newClauseToStatementRef;
            do {
                epochReset();
                oldClauseToStatementRef = db->clauseToStatementRef;
                newClauseToStatementRef =
                    trieRemove(db->clauseToStatementRef,
                               epochAlloc, epochFree,
                               statementClause(oldStmtPtr),
                               (uint64_t*) results, sizeof(results)/sizeof(results[0]),
                               &resultsCount);
                if (newClauseToStatementRef == oldClauseToStatementRef) {
                    break;
                }
            } while (!atomic_compare_exchange_weak(&db->clauseToStatementRef,
                                                   &oldClauseToStatementRef,
                                                   newClauseToStatementRef));
            epochEnd();

            statementRelease(db, oldStmtPtr);
        } else if (oldStmt.idx != 0) {
            fprintf(stderr, "Somehow old statement from Hold (%d:%d) was already removed?\n",
                    oldStmt.idx, oldStmt.gen);
        }

        /* assert(nRemoved == 1); */
        /* assert(results[0] == oldStmt.val); */

        if (outOldStatement) { *outOldStatement = oldStmt; }

        mutexUnlock(&db->holdsMutex);
        return newStmt;
    } else {
        // The new version is older than the version already in the
        // hold, so we just shouldn't do anything / we shouldn't
        // install the new statement.
        mutexUnlock(&db->holdsMutex);
        clauseFree(clause);
        return NULL;
    }
}

size_t dbClearHolds(Db* db, const char* owner) {
    size_t len = strlen(owner);
    StatementRef* removed = NULL;

    // Hold! serializes [list $on {*}$key]. Match the whole first word,
    // including the case where there is no key. shdel swaps in the last
    // entry, so visit the table backwards.
    mutexLock(&db->holdsMutex);
    for (ptrdiff_t i = shlen(db->holds); i > 0; i--) {
        Hold* hold = &db->holds[i - 1];
        const char* key = hold->key;
        if (strncmp(key, owner, len) == 0 && (key[len] == '\0' || key[len] == ' ')) {
            arrput(removed, hold->statement);
            shdel(db->holds, key);
        }
    }
    mutexUnlock(&db->holdsMutex);

    // Drop one parent per key. Other holds may share the same statement,
    // and removing its last parent can run cleanup that takes more holds.
    size_t count = arrlenu(removed);
    for (size_t i = 0; i < count; i++) {
        Statement* stmt = statementAcquire(db, removed[i]);
        if (stmt) {
            statementDecrParentCountAndMaybeRemoveSelf(db, stmt);
            statementRelease(db, stmt);
        }
    }
    arrfree(removed);
    return count;
}

bool dbHoldHasQueuedReactions(Db* db, const char* key) {
    mutexLock(&db->holdsMutex);
    Hold* hold = shgetp_null(db->holds, key);
    StatementRef ref = hold != NULL ? hold->statement : STATEMENT_REF_NULL;
    mutexUnlock(&db->holdsMutex);

    Statement* stmt = statementAcquire(db, ref);
    if (stmt == NULL) { return false; }
    bool hasQueued = atomic_load(&stmt->queuedReactions) > 0;
    statementRelease(db, stmt);
    return hasQueued;
}
